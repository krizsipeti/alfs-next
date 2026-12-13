/*
 * Rootless ownership recorder for alfs-next (LD_PRELOAD).
 *
 * Staged builds run as "root" inside a user namespace, where chown() to
 * system accounts cannot take effect. This library intercepts chown(),
 * fchown(), lchown(), and fchownat() in chroot build steps, records the
 * requested owner and group per path in $ALFS_OWNERSHIP_LOG, and lets the
 * build continue. The recorded owners are applied when the rootfs archive,
 * binary packages, or disk images are written. It is built together with
 * alfs-builder (no compiler is needed at run time) and bound read-only into
 * the sandbox.
 *
 * The library is loaded into programs linked against the *target* glibc, so
 * it must not require newer glibc symbol versions than necessary: it avoids
 * pthread and strtoul (which glibc 2.38+ redirects to __isoc23_strtoul).
 *
 * Path arguments follow the glibc contract (declared nonnull): callers must
 * not pass NULL, so the shim does not test for it.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/types.h>
#include <unistd.h>

/// @brief Marks the interposed libc entry points; everything else is hidden.
#define ALFS_EXPORT __attribute__((visibility("default")))

typedef int (*chown_function)(const char *, uid_t, gid_t);
typedef int (*fchown_function)(int, uid_t, gid_t);
typedef int (*lchown_function)(const char *, uid_t, gid_t);
typedef int (*fchownat_function)(int, const char *, uid_t, gid_t, int);

/// @brief Lazily resolved addresses of the real libc functions.
///
/// Racing threads may both resolve a symbol; dlsym() returns the same
/// address, so the duplicate store is harmless.
static _Atomic(void *) real_chown_symbol;
static _Atomic(void *) real_fchown_symbol;
static _Atomic(void *) real_lchown_symbol;
static _Atomic(void *) real_fchownat_symbol;

/// @brief Returns the next definition of a libc symbol, resolving it once.
/// @param cache Atomic cache slot for the symbol.
/// @param name Symbol name passed to dlsym(RTLD_NEXT, ...).
/// @return Symbol address, or NULL when libc does not provide it.
static void *real_symbol(_Atomic(void *) *cache, const char *name)
{
    void *symbol = atomic_load_explicit(cache, memory_order_acquire);
    if (symbol == NULL)
    {
        symbol = dlsym(RTLD_NEXT, name);
        atomic_store_explicit(cache, symbol, memory_order_release);
    }
    return symbol;
}

/// @brief Writes a whole buffer, retrying short writes and EINTR.
/// @param descriptor Destination file descriptor.
/// @param buffer Bytes to write.
/// @param length Number of bytes to write.
/// @return Zero on success, otherwise -1.
static int write_all(int descriptor, const char *buffer, size_t length)
{
    size_t written = 0;
    while (written < length)
    {
        const ssize_t count = write(descriptor, buffer + written, length - written);
        if (count < 0 && errno == EINTR)
        {
            continue;
        }
        if (count <= 0)
        {
            return -1;
        }
        written += (size_t)count;
    }
    return 0;
}

/// @brief Parses an unsigned decimal ID that ends at one of the given characters.
/// @param text Digits to parse.
/// @param terminators Characters (including '\0') allowed after the digits.
/// @param value Destination for the parsed ID.
/// @return Zero on success, otherwise -1 (no digits, overflow, or bad terminator).
static int parse_id(const char *text, const char *terminators, unsigned long *value)
{
    unsigned long result = 0;
    const char *position = text;
    while (*position >= '0' && *position <= '9')
    {
        const unsigned long digit = (unsigned long)(*position - '0');
        if (result > (ULONG_MAX - digit) / 10)
        {
            return -1;
        }
        result = result * 10 + digit;
        ++position;
    }
    if (position == text || strchr(terminators, *position) == NULL)
    {
        return -1;
    }
    *value = result;
    return 0;
}

/// @brief Resolves a descriptor to its in-chroot absolute path using procfs.
/// @param descriptor Open file descriptor.
/// @param path Destination buffer.
/// @param capacity Destination buffer size.
/// @return Zero on success, otherwise -1.
static int descriptor_path(int descriptor, char *path, size_t capacity)
{
    char proc_path[64];
    const int length = snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", descriptor);
    if (length < 0 || (size_t)length >= sizeof(proc_path) || capacity < 2)
    {
        return -1;
    }
    const ssize_t count = readlink(proc_path, path, capacity - 1);
    if (count < 0 || (size_t)count >= capacity - 1)
    {
        return -1;
    }
    path[count] = '\0';
    return path[0] == '/' ? 0 : -1;
}

/// @brief Collapses dot components in an absolute in-chroot path.
/// @param input Absolute path to normalize.
/// @param output Destination buffer.
/// @param capacity Destination buffer size.
/// @return Zero on success, otherwise -1.
static int normalize_absolute_path(const char *input, char *output, size_t capacity)
{
    char copy[PATH_MAX * 2];
    const int length = snprintf(copy, sizeof(copy), "%s", input);
    if (length < 0 || (size_t)length >= sizeof(copy) || input[0] != '/' || capacity < 2)
    {
        return -1;
    }

    output[0] = '/';
    output[1] = '\0';
    size_t output_length = 1;
    size_t component_starts[PATH_MAX / 2];
    size_t component_count = 0;
    char *save = NULL;
    for (char *component = strtok_r(copy, "/", &save); component != NULL;
         component = strtok_r(NULL, "/", &save))
    {
        if (strcmp(component, ".") == 0 || component[0] == '\0')
        {
            continue;
        }
        if (strcmp(component, "..") == 0)
        {
            if (component_count != 0)
            {
                output_length = component_starts[--component_count];
                output[output_length] = '\0';
            }
            continue;
        }

        const size_t component_length = strlen(component);
        const size_t separator = output_length > 1 ? 1 : 0;
        if (output_length + separator + component_length >= capacity ||
            component_count >= sizeof(component_starts) / sizeof(component_starts[0]))
        {
            return -1;
        }
        component_starts[component_count++] = output_length;
        if (separator != 0)
        {
            output[output_length++] = '/';
        }
        memcpy(output + output_length, component, component_length);
        output_length += component_length;
        output[output_length] = '\0';
    }
    return 0;
}

/// @brief Resolves a path relative to the current directory or a directory descriptor.
/// @param path Requested path; NULL fails.
/// @param directory Directory descriptor, or AT_FDCWD.
/// @param output Destination buffer.
/// @param capacity Destination buffer size.
/// @return Zero on success, otherwise -1.
static int resolve_at_path(const char *path, int directory, char *output, size_t capacity)
{
    if (path == NULL || capacity < 2)
    {
        return -1;
    }
    char joined[PATH_MAX * 2];
    if (path[0] == '/')
    {
        const int length = snprintf(joined, sizeof(joined), "%s", path);
        if (length < 0 || (size_t)length >= sizeof(joined))
        {
            return -1;
        }
    }
    else
    {
        char base[PATH_MAX];
        if (directory == AT_FDCWD)
        {
            if (getcwd(base, sizeof(base)) == NULL)
            {
                return -1;
            }
        }
        else if (descriptor_path(directory, base, sizeof(base)) != 0)
        {
            return -1;
        }
        const int length = snprintf(joined, sizeof(joined), "%s/%s", base, path);
        if (length < 0 || (size_t)length >= sizeof(joined))
        {
            return -1;
        }
    }
    return normalize_absolute_path(joined, output, capacity);
}

/// @brief Merges unchanged ownership components with the latest map entry.
/// @param descriptor Locked ownership-map descriptor.
/// @param path Normalized in-chroot path.
/// @param owner UID requested by the intercepted call ((uid_t)-1 keeps the old one).
/// @param group GID requested by the intercepted call ((gid_t)-1 keeps the old one).
/// @param resolved_owner Destination for the complete UID.
/// @param resolved_group Destination for the complete GID.
/// @return Zero when the previous map was read successfully, otherwise -1.
static int merge_previous_ownership(int descriptor, const char *path, uid_t owner, gid_t group,
                                    uid_t *resolved_owner, gid_t *resolved_group)
{
    *resolved_owner = owner == (uid_t)-1 ? 0 : owner;
    *resolved_group = group == (gid_t)-1 ? 0 : group;
    if (owner != (uid_t)-1 && group != (gid_t)-1)
    {
        return 0;
    }

    const int duplicate = dup(descriptor);
    if (duplicate < 0)
    {
        return -1;
    }
    FILE *input = fdopen(duplicate, "r");
    if (input == NULL)
    {
        close(duplicate);
        return -1;
    }

    char line[PATH_MAX + 128];
    while (fgets(line, sizeof(line), input) != NULL)
    {
        char *uid_text = strchr(line, '\t');
        if (uid_text == NULL)
        {
            continue;
        }
        *uid_text++ = '\0';
        char *gid_text = strchr(uid_text, '\t');
        if (gid_text == NULL)
        {
            continue;
        }
        *gid_text++ = '\0';
        if (strcmp(line, path) != 0)
        {
            continue;
        }

        unsigned long parsed_uid = 0;
        unsigned long parsed_gid = 0;
        if (parse_id(uid_text, "", &parsed_uid) != 0 || parse_id(gid_text, "\n", &parsed_gid) != 0)
        {
            continue;
        }
        if (owner == (uid_t)-1)
        {
            *resolved_owner = (uid_t)parsed_uid;
        }
        if (group == (gid_t)-1)
        {
            *resolved_group = (gid_t)parsed_gid;
        }
    }
    const int read_error = ferror(input);
    fclose(input);
    return read_error ? -1 : 0;
}

/// @brief Appends a complete ownership update to the configured host-bound map.
/// @param path Normalized in-chroot path.
/// @param owner UID requested by the intercepted call.
/// @param group GID requested by the intercepted call.
/// @return Zero on success or when recording is disabled, otherwise -1.
static int record_ownership(const char *path, uid_t owner, gid_t group)
{
    const char *log_path = getenv("ALFS_OWNERSHIP_LOG");
    if (log_path == NULL || log_path[0] == '\0' || (owner == (uid_t)-1 && group == (gid_t)-1))
    {
        return 0;
    }
    if (path == NULL || path[0] != '/' || strchr(path, '\t') != NULL || strchr(path, '\n') != NULL)
    {
        return -1;
    }

    const int descriptor = open(log_path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (descriptor < 0)
    {
        return -1;
    }
    int status = -1;
    if (flock(descriptor, LOCK_EX) != 0)
    {
        goto cleanup;
    }

    uid_t resolved_owner = 0;
    gid_t resolved_group = 0;
    char record[PATH_MAX + 128];
    if (merge_previous_ownership(descriptor, path, owner, group, &resolved_owner,
                                 &resolved_group) == 0)
    {
        const int length = snprintf(record, sizeof(record), "%s\t%lu\t%lu\n", path,
                                    (unsigned long)resolved_owner, (unsigned long)resolved_group);
        if (length >= 0 && (size_t)length < sizeof(record))
        {
            status = write_all(descriptor, record, (size_t)length);
        }
    }
    flock(descriptor, LOCK_UN);

cleanup:
    close(descriptor);
    return status;
}

/// @brief Records an ownership update, warning once on stderr when that fails.
/// @param path In-chroot path affected by the operation.
/// @param owner Requested UID.
/// @param group Requested GID.
static void record_resolved_path(const char *path, uid_t owner, gid_t group)
{
    if (record_ownership(path, owner, group) != 0)
    {
        static const char warning[] = "[ALFS] failed to append an ownership-map entry\n";
        (void)write_all(STDERR_FILENO, warning, sizeof(warning) - 1);
    }
}

/// @brief Applies the rootless emulation to a libc result and records successful updates.
/// @param result Result returned by libc.
/// @param call_errno errno right after the libc call.
/// @param entry_errno errno on entry to the interposed function.
/// @param path In-chroot path affected by the operation.
/// @param owner Requested UID.
/// @param group Requested GID.
/// @return Zero on success or emulated unmapped ownership; otherwise the libc result,
///         with errno set to the libc error. Success leaves errno as it was on entry.
static int finish_ownership_call(int result, int call_errno, int entry_errno, const char *path,
                                 uid_t owner, gid_t group)
{
    if (result == 0 || call_errno == EINVAL || call_errno == EPERM)
    {
        record_resolved_path(path, owner, group);
        errno = entry_errno;
        return 0;
    }
    errno = call_errno;
    return result;
}

/// @brief Intercepts path-based ownership changes while retaining libc behavior.
/// @param path Path passed to chown.
/// @param owner Requested UID.
/// @param group Requested GID.
/// @return Result from libc or the rootless compatibility shim.
ALFS_EXPORT int chown(const char *path, uid_t owner, gid_t group)
{
    const int entry_errno = errno;
    union
    {
        void *object;
        chown_function function;
    } symbol;
    symbol.object = real_symbol(&real_chown_symbol, "chown");
    if (symbol.object == NULL)
    {
        errno = ENOSYS;
        return -1;
    }
    const int result = symbol.function(path, owner, group);
    const int call_errno = errno;

    char normalized[PATH_MAX];
    char resolved[PATH_MAX];
    const char *record_path = path;
    if (realpath(path, resolved) != NULL)
    {
        record_path = resolved;
    }
    if (resolve_at_path(record_path, AT_FDCWD, normalized, sizeof(normalized)) != 0)
    {
        normalized[0] = '\0';
    }
    return finish_ownership_call(result, call_errno, entry_errno, normalized, owner, group);
}

/// @brief Intercepts descriptor-based ownership changes and resolves the descriptor path.
/// @param descriptor File descriptor passed to fchown.
/// @param owner Requested UID.
/// @param group Requested GID.
/// @return Result from libc or the rootless compatibility shim.
ALFS_EXPORT int fchown(int descriptor, uid_t owner, gid_t group)
{
    const int entry_errno = errno;
    union
    {
        void *object;
        fchown_function function;
    } symbol;
    symbol.object = real_symbol(&real_fchown_symbol, "fchown");
    if (symbol.object == NULL)
    {
        errno = ENOSYS;
        return -1;
    }
    const int result = symbol.function(descriptor, owner, group);
    const int call_errno = errno;

    char path[PATH_MAX];
    if (descriptor_path(descriptor, path, sizeof(path)) != 0)
    {
        path[0] = '\0';
    }
    return finish_ownership_call(result, call_errno, entry_errno, path, owner, group);
}

/// @brief Intercepts no-follow path ownership changes.
/// @param path Path passed to lchown.
/// @param owner Requested UID.
/// @param group Requested GID.
/// @return Result from libc or the rootless compatibility shim.
ALFS_EXPORT int lchown(const char *path, uid_t owner, gid_t group)
{
    const int entry_errno = errno;
    union
    {
        void *object;
        lchown_function function;
    } symbol;
    symbol.object = real_symbol(&real_lchown_symbol, "lchown");
    if (symbol.object == NULL)
    {
        errno = ENOSYS;
        return -1;
    }
    const int result = symbol.function(path, owner, group);
    const int call_errno = errno;

    char path_buffer[PATH_MAX];
    if (resolve_at_path(path, AT_FDCWD, path_buffer, sizeof(path_buffer)) != 0)
    {
        path_buffer[0] = '\0';
    }
    return finish_ownership_call(result, call_errno, entry_errno, path_buffer, owner, group);
}

/// @brief Intercepts directory-relative ownership changes and resolves target paths.
/// @param directory Directory descriptor passed to fchownat.
/// @param path Relative or absolute path passed to fchownat (non-NULL, as glibc declares it).
/// @param owner Requested UID.
/// @param group Requested GID.
/// @param flags fchownat flags controlling symlink behavior.
/// @return Result from libc or the rootless compatibility shim.
ALFS_EXPORT int fchownat(int directory, const char *path, uid_t owner, gid_t group, int flags)
{
    const int entry_errno = errno;
    union
    {
        void *object;
        fchownat_function function;
    } symbol;
    symbol.object = real_symbol(&real_fchownat_symbol, "fchownat");
    if (symbol.object == NULL)
    {
        errno = ENOSYS;
        return -1;
    }
    const int result = symbol.function(directory, path, owner, group, flags);
    const int call_errno = errno;

    char path_buffer[PATH_MAX];
    const int empty_path = path[0] == '\0' && (flags & AT_EMPTY_PATH) != 0;
    if (empty_path)
    {
        if (descriptor_path(directory, path_buffer, sizeof(path_buffer)) != 0)
        {
            path_buffer[0] = '\0';
        }
    }
    else if (resolve_at_path(path, directory, path_buffer, sizeof(path_buffer)) != 0)
    {
        path_buffer[0] = '\0';
    }
    else if ((flags & AT_SYMLINK_NOFOLLOW) == 0)
    {
        char real_path[PATH_MAX];
        if (realpath(path_buffer, real_path) != NULL &&
            normalize_absolute_path(real_path, path_buffer, sizeof(path_buffer)) != 0)
        {
            path_buffer[0] = '\0';
        }
    }
    return finish_ownership_call(result, call_errno, entry_errno, path_buffer, owner, group);
}
