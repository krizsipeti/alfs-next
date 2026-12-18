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
#define _GNU_SOURCE // NOLINT(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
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
/// @param maximum Largest accepted value (an ID one below (uid_t)-1 or (gid_t)-1).
/// @param value Destination for the parsed ID.
/// @return Zero on success, otherwise -1 (no digits, too large, or bad terminator).
static int parse_id(const char *text, const char *terminators, unsigned long maximum,
                    unsigned long *value)
{
    unsigned long result = 0;
    const char *position = text;
    while (*position >= '0' && *position <= '9')
    {
        const unsigned long digit = (unsigned long)(*position - '0');
        if (result > (maximum - digit) / 10)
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
/// @param buffer Destination buffer.
/// @param capacity Destination buffer size.
/// @return Zero on success, otherwise -1.
static int descriptor_path(int descriptor, char *buffer, size_t capacity)
{
    char proc_path[64];
    const int length = snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", descriptor);
    if (length < 0 || (size_t)length >= sizeof(proc_path) || capacity < 2)
    {
        return -1;
    }
    const ssize_t count = readlink(proc_path, buffer, capacity - 1);
    if (count < 0 || (size_t)count >= capacity - 1)
    {
        return -1;
    }
    buffer[count] = '\0';
    // An unlinked file has no path to record ("/old/name (deleted)").
    static const char deleted[] = " (deleted)";
    const size_t suffix = sizeof(deleted) - 1;
    if ((size_t)count >= suffix && strcmp(buffer + count - suffix, deleted) == 0)
    {
        return -1;
    }
    return buffer[0] == '/' ? 0 : -1;
}

/// @brief Collapses dot components of an absolute path lexically, in place.
///
/// Only a fallback for paths realpath() cannot resolve (a dangling link):
/// across a symbolic link, ".." is only right after resolving it.
/// @param path Absolute path, rewritten in place.
/// @return Zero on success, otherwise -1 (not absolute).
static int normalize_in_place(char *path)
{
    if (path[0] != '/')
    {
        return -1;
    }
    size_t out = 1;
    const char *in = path;
    while (*in != '\0')
    {
        while (*in == '/')
        {
            ++in;
        }
        const char *end = in;
        while (*end != '\0' && *end != '/')
        {
            ++end;
        }
        const size_t length = (size_t)(end - in);
        if (length == 0 || (length == 1 && in[0] == '.'))
        {
            in = end;
            continue;
        }
        if (length == 2 && in[0] == '.' && in[1] == '.')
        {
            while (out > 1 && path[out - 1] != '/')
            {
                --out;
            }
            if (out > 1)
            {
                --out; // the separator before the dropped component
            }
            in = end;
            continue;
        }
        if (out > 1)
        {
            path[out++] = '/';
        }
        memmove(path + out, in, length);
        out += length;
        in = end;
    }
    path[out] = '\0';
    return 0;
}

/// @brief Resolves the path an ownership call changed, as the kernel did.
///
/// A followed path is resolved completely by realpath(). A no-follow path
/// (lchown, AT_SYMLINK_NOFOLLOW) names the link itself: only its directory
/// is resolved, so "link_dir/../file" means the parent of link_dir's target.
/// Lexical cleanup is used only when realpath() fails.
/// @param path Requested path.
/// @param directory Directory descriptor, or AT_FDCWD.
/// @param follow Whether the last component is followed.
/// @param output Destination buffer of PATH_MAX bytes.
/// @return Zero on success, otherwise -1.
static int resolve_changed_path(const char *path, int directory, int follow, char *output)
{
    char joined[PATH_MAX];
    if (path[0] == '/')
    {
        if (snprintf(joined, sizeof(joined), "%s", path) >= (int)sizeof(joined))
        {
            return -1;
        }
    }
    else
    {
        // output doubles as the base directory buffer.
        if (directory == AT_FDCWD ? getcwd(output, PATH_MAX) == NULL
                                  : descriptor_path(directory, output, PATH_MAX) != 0)
        {
            return -1;
        }
        if (snprintf(joined, sizeof(joined), "%s/%s", output, path) >= (int)sizeof(joined))
        {
            return -1;
        }
    }

    char *last = strrchr(joined, '/');
    const char *name = last + 1;
    const int name_is_dots = name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
    if (follow || name_is_dots)
    {
        if (realpath(joined, output) != NULL)
        {
            return 0;
        }
    }
    else
    {
        // Resolve the directory part, then name the entry itself.
        const char saved = last[1];
        last[1] = '\0';
        const int resolved = realpath(joined, output) != NULL;
        last[1] = saved;
        if (resolved)
        {
            const size_t base = strlen(output);
            const size_t separator = base > 1 ? 1 : 0;
            const size_t name_length = strlen(name);
            if (base + separator + name_length >= PATH_MAX)
            {
                return -1;
            }
            if (separator != 0)
            {
                output[base] = '/';
            }
            memcpy(output + base + separator, name, name_length + 1);
            return 0;
        }
    }
    // The path cannot be resolved (it vanished, or a link dangles): clean it lexically.
    if (snprintf(output, PATH_MAX, "%s", joined) >= PATH_MAX)
    {
        return -1;
    }
    return normalize_in_place(output);
}

/// @brief Merges unchanged ownership components with the latest map entry.
///
/// Reads the map with pread() into fixed buffers: no stdio, no heap, which
/// an interposer loaded into arbitrary programs must not rely on.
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

    char chunk[1024];
    char line[PATH_MAX + 64];
    size_t line_length = 0;
    int overlong = 0;
    off_t offset = 0;
    for (;;)
    {
        const ssize_t count = pread(descriptor, chunk, sizeof(chunk), offset);
        if (count < 0 && errno == EINTR)
        {
            continue;
        }
        if (count < 0)
        {
            return -1;
        }
        if (count == 0)
        {
            return 0; // a last line without newline was cut by a failed write: ignore it
        }
        offset += count;
        for (ssize_t index = 0; index < count; ++index)
        {
            const char character = chunk[index];
            if (character != '\n')
            {
                if (line_length + 1 < sizeof(line))
                {
                    line[line_length++] = character;
                }
                else
                {
                    overlong = 1;
                }
                continue;
            }
            line[line_length] = '\0';
            const int usable = !overlong;
            line_length = 0;
            overlong = 0;
            char *uid_text = usable ? strchr(line, '\t') : NULL;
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
            unsigned long parsed_uid = 0;
            unsigned long parsed_gid = 0;
            if (strcmp(line, path) != 0 ||
                parse_id(uid_text, "", (unsigned long)(uid_t)-1 - 1, &parsed_uid) != 0 ||
                parse_id(gid_text, "", (unsigned long)(gid_t)-1 - 1, &parsed_gid) != 0)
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
    }
}

/// @brief Appends a complete ownership update to the configured host-bound map.
/// @param path Normalized in-chroot path.
/// @param owner UID requested by the intercepted call.
/// @param group GID requested by the intercepted call.
/// @return Zero on success or when recording is disabled, otherwise -1.
static int record_ownership(const char *path, uid_t owner, gid_t group)
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe): build tools do not change ALFS_OWNERSHIP_LOG.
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
    int locked = 0;
    do
    {
        locked = flock(descriptor, LOCK_EX);
    } while (locked != 0 && errno == EINTR);
    if (locked != 0)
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

/// @brief Tells whether an ownership call leaves something to record.
///
/// Path resolution costs syscalls and stack; it is skipped when no map is
/// configured, nothing is changed, or the call failed for a reason the shim
/// does not emulate.
/// @param result Result returned by libc.
/// @param call_errno errno right after the libc call.
/// @param owner Requested UID.
/// @param group Requested GID.
/// @return Nonzero when the path should be resolved and recorded.
static int wants_record(int result, int call_errno, uid_t owner, gid_t group)
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe): build tools do not change ALFS_OWNERSHIP_LOG.
    const char *log_path = getenv("ALFS_OWNERSHIP_LOG");
    return log_path != NULL && log_path[0] != '\0' && (owner != (uid_t)-1 || group != (gid_t)-1) &&
           (result == 0 || call_errno == EINVAL || call_errno == EPERM);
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
        if (path != NULL)
        {
            record_resolved_path(path, owner, group);
        }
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
// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name): glibc's names are reserved.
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

    if (!wants_record(result, call_errno, owner, group))
    {
        return finish_ownership_call(result, call_errno, entry_errno, NULL, owner, group);
    }
    char resolved[PATH_MAX];
    if (resolve_changed_path(path, AT_FDCWD, 1, resolved) != 0)
    {
        resolved[0] = '\0';
    }
    return finish_ownership_call(result, call_errno, entry_errno, resolved, owner, group);
}

/// @brief Intercepts descriptor-based ownership changes and resolves the descriptor path.
/// @param descriptor File descriptor passed to fchown.
/// @param owner Requested UID.
/// @param group Requested GID.
/// @return Result from libc or the rootless compatibility shim.
// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name): glibc's names are reserved.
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

    if (!wants_record(result, call_errno, owner, group))
    {
        return finish_ownership_call(result, call_errno, entry_errno, NULL, owner, group);
    }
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
// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name): glibc's names are reserved.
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

    if (!wants_record(result, call_errno, owner, group))
    {
        return finish_ownership_call(result, call_errno, entry_errno, NULL, owner, group);
    }
    char path_buffer[PATH_MAX];
    if (resolve_changed_path(path, AT_FDCWD, 0, path_buffer) != 0)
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
// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name): glibc's names are reserved.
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

    if (!wants_record(result, call_errno, owner, group))
    {
        return finish_ownership_call(result, call_errno, entry_errno, NULL, owner, group);
    }
    char path_buffer[PATH_MAX];
    const int empty_path = path[0] == '\0' && (flags & AT_EMPTY_PATH) != 0;
    if (empty_path)
    {
        if (descriptor_path(directory, path_buffer, sizeof(path_buffer)) != 0)
        {
            path_buffer[0] = '\0';
        }
    }
    else if (resolve_changed_path(path, directory, (flags & AT_SYMLINK_NOFOLLOW) == 0,
                                  path_buffer) != 0)
    {
        path_buffer[0] = '\0';
    }
    return finish_ownership_call(result, call_errno, entry_errno, path_buffer, owner, group);
}
