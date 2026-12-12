/*
 * Rootless ownership recorder for alfs-next (LD_PRELOAD).
 *
 * Staged builds run as "root" inside a user namespace, where chown() to
 * system accounts cannot take effect. This library intercepts the ownership
 * calls of chroot build steps, records the requested owner and group per path
 * in $ALFS_OWNERSHIP_LOG, and lets the build continue. The recorded owners
 * are applied when the rootfs archive, binary packages, or disk images are
 * written. It is built together with alfs-builder (no compiler is needed at
 * run time) and bound read-only into the sandbox.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/types.h>
#include <unistd.h>

typedef int (*chown_function)(const char *, uid_t, gid_t);
typedef int (*fchown_function)(int, uid_t, gid_t);
typedef int (*lchown_function)(const char *, uid_t, gid_t);
typedef int (*fchownat_function)(int, const char *, uid_t, gid_t, int);

/// @brief Resolves a descriptor to its in-chroot absolute path using procfs.
/// @param descriptor Open file descriptor.
/// @param path Destination buffer.
/// @param capacity Destination buffer size.
/// @return Zero on success, otherwise -1.
/// @throws None.
static int descriptor_path(int descriptor, char *path, size_t capacity)
{
    char proc_path[64];
    const int length = snprintf(
        proc_path, sizeof(proc_path), "/proc/self/fd/%d", descriptor);
    if (length < 0 || (size_t)length >= sizeof(proc_path) || capacity < 2)
        return -1;
    const ssize_t count = readlink(proc_path, path, capacity - 1);
    if (count < 0 || (size_t)count >= capacity - 1)
        return -1;
    path[count] = '\0';
    return path[0] == '/' ? 0 : -1;
}

/// @brief Collapses dot components in an absolute in-chroot path.
/// @param input Absolute path to normalize.
/// @param output Destination buffer.
/// @param capacity Destination buffer size.
/// @return Zero on success, otherwise -1.
/// @throws None.
static int normalize_absolute_path(
    const char *input, char *output, size_t capacity)
{
    char copy[PATH_MAX * 2];
    const int length = snprintf(copy, sizeof(copy), "%s", input);
    if (length < 0 || (size_t)length >= sizeof(copy) || input[0] != '/' ||
        capacity < 2)
        return -1;

    output[0] = '/';
    output[1] = '\0';
    size_t output_length = 1;
    size_t component_starts[PATH_MAX / 2];
    size_t component_count = 0;
    char *save = NULL;
    for (char *component = strtok_r(copy, "/", &save);
         component != NULL;
         component = strtok_r(NULL, "/", &save))
    {
        if (strcmp(component, ".") == 0 || component[0] == '\0')
            continue;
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
            return -1;
        component_starts[component_count++] = output_length;
        if (separator != 0)
            output[output_length++] = '/';
        memcpy(output + output_length, component, component_length);
        output_length += component_length;
        output[output_length] = '\0';
    }
    return 0;
}

/// @brief Resolves a path relative to the current directory or a directory descriptor.
/// @param path Requested path.
/// @param directory Directory descriptor, or AT_FDCWD.
/// @param output Destination buffer.
/// @param capacity Destination buffer size.
/// @return Zero on success, otherwise -1.
/// @throws None.
static int resolve_at_path(
    const char *path, int directory, char *output, size_t capacity)
{
    if (path == NULL || capacity < 2)
        return -1;
    char joined[PATH_MAX * 2];
    if (path[0] == '/')
    {
        const int length = snprintf(joined, sizeof(joined), "%s", path);
        if (length < 0 || (size_t)length >= sizeof(joined))
            return -1;
    }
    else
    {
        char base[PATH_MAX];
        if (directory == AT_FDCWD)
        {
            if (getcwd(base, sizeof(base)) == NULL)
                return -1;
        }
        else if (descriptor_path(directory, base, sizeof(base)) != 0)
        {
            return -1;
        }
        const int length = snprintf(joined, sizeof(joined), "%s/%s", base, path);
        if (length < 0 || (size_t)length >= sizeof(joined))
            return -1;
    }
    return normalize_absolute_path(joined, output, capacity);
}

/// @brief Merges unchanged ownership components with the latest map entry.
/// @param descriptor Locked ownership-map descriptor.
/// @param path Normalized in-chroot path.
/// @param owner UID requested by the intercepted call.
/// @param group GID requested by the intercepted call.
/// @param resolved_owner Destination for the complete UID.
/// @param resolved_group Destination for the complete GID.
/// @return Zero when the previous map was read successfully, otherwise -1.
/// @throws None.
static int merge_previous_ownership(
    int descriptor,
    const char *path,
    uid_t owner,
    gid_t group,
    uid_t *resolved_owner,
    gid_t *resolved_group)
{
    *resolved_owner = owner == (uid_t)-1 ? 0 : owner;
    *resolved_group = group == (gid_t)-1 ? 0 : group;
    if (owner != (uid_t)-1 && group != (gid_t)-1)
        return 0;

    const int duplicate = dup(descriptor);
    if (duplicate < 0)
        return -1;
    FILE *input = fdopen(duplicate, "r");
    if (input == NULL)
    {
        close(duplicate);
        return -1;
    }

    char line[PATH_MAX + 128];
    while (fgets(line, sizeof(line), input) != NULL)
    {
        char *uid_separator = strchr(line, '\t');
        if (uid_separator == NULL)
            continue;
        *uid_separator++ = '\0';
        char *gid_separator = strchr(uid_separator, '\t');
        if (gid_separator == NULL)
            continue;
        *gid_separator++ = '\0';
        if (strcmp(line, path) != 0)
            continue;

        char *end = NULL;
        const unsigned long parsed_uid = strtoul(uid_separator, &end, 10);
        if (end == uid_separator ||
            (*end != '\t' && *end != '\n' && *end != '\0'))
            continue;
        const unsigned long parsed_gid = strtoul(gid_separator, &end, 10);
        if (end == gid_separator || (*end != '\n' && *end != '\0'))
            continue;
        if (owner == (uid_t)-1)
            *resolved_owner = (uid_t)parsed_uid;
        if (group == (gid_t)-1)
            *resolved_group = (gid_t)parsed_gid;
    }
    const int read_error = ferror(input);
    fclose(input);
    return read_error ? -1 : 0;
}

/// @brief Appends a complete ownership update to the configured host-bound map.
/// @param path Normalized in-chroot path.
/// @param owner UID requested by the intercepted call.
/// @param group GID requested by the intercepted call.
/// @return Zero on success, otherwise -1.
/// @throws None.
static int record_ownership(const char *path, uid_t owner, gid_t group)
{
    const char *log_path = getenv("ALFS_OWNERSHIP_LOG");
    if (log_path == NULL || log_path[0] == '\0' ||
        (owner == (uid_t)-1 && group == (gid_t)-1))
        return 0;
    if (path == NULL || path[0] != '/' || strchr(path, '\t') != NULL ||
        strchr(path, '\n') != NULL)
        return -1;

    const int descriptor = open(
        log_path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (descriptor < 0 || flock(descriptor, LOCK_EX) != 0)
    {
        if (descriptor >= 0)
            close(descriptor);
        return -1;
    }

    uid_t resolved_owner = 0;
    gid_t resolved_group = 0;
    if (merge_previous_ownership(
            descriptor, path, owner, group,
            &resolved_owner, &resolved_group) != 0)
    {
        flock(descriptor, LOCK_UN);
        close(descriptor);
        return -1;
    }

    char record[PATH_MAX + 128];
    const int length = snprintf(
        record, sizeof(record), "%s\t%lu\t%lu\n", path,
        (unsigned long)resolved_owner, (unsigned long)resolved_group);
    if (length < 0 || (size_t)length >= sizeof(record))
    {
        flock(descriptor, LOCK_UN);
        close(descriptor);
        return -1;
    }

    size_t written = 0;
    while (written < (size_t)length)
    {
        const ssize_t count = write(
            descriptor, record + written, (size_t)length - written);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
        {
            flock(descriptor, LOCK_UN);
            close(descriptor);
            return -1;
        }
        written += (size_t)count;
    }
    flock(descriptor, LOCK_UN);
    close(descriptor);
    return 0;
}

/// @brief Logs an ownership-map failure without changing the wrapped syscall result.
/// @param path In-chroot path affected by the operation.
/// @param owner Requested UID.
/// @param group Requested GID.
/// @return None.
/// @throws None.
static void record_resolved_path(
    const char *path, uid_t owner, gid_t group)
{
    if (record_ownership(path, owner, group) != 0)
    {
        static const char warning[] =
            "[ALFS] failed to append an ownership-map entry\n";
        size_t written = 0;
        while (written < sizeof(warning) - 1)
        {
            const ssize_t count = write(
                STDERR_FILENO, warning + written,
                sizeof(warning) - 1 - written);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                break;
            written += (size_t)count;
        }
    }
}

/// @brief Preserves rootless success behavior and records successful ownership updates.
/// @param result Result returned by libc.
/// @param path In-chroot path affected by the operation.
/// @param owner Requested UID.
/// @param group Requested GID.
/// @return Zero on success or emulated unmapped ownership; otherwise the libc result.
/// @throws None.
static int finish_ownership_call(
    int result, const char *path, uid_t owner, gid_t group)
{
    const int call_errno = errno;
    if (result == 0)
    {
        record_resolved_path(path, owner, group);
        errno = call_errno;
        return 0;
    }
    if (call_errno == EINVAL || call_errno == EPERM)
    {
        record_resolved_path(path, owner, group);
        errno = 0;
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
/// @throws None.
int chown(const char *path, uid_t owner, gid_t group)
{
    union
    {
        void *object;
        chown_function function;
    } symbol;
    symbol.object = dlsym(RTLD_NEXT, "chown");
    if (symbol.function == 0)
    {
        errno = ENOSYS;
        return -1;
    }
    const int result = symbol.function(path, owner, group);
    char normalized[PATH_MAX];
    char resolved[PATH_MAX];
    const char *record_path = path;
    if (realpath(path, resolved) != NULL)
        record_path = resolved;
    if (resolve_at_path(record_path, AT_FDCWD, normalized, sizeof(normalized)) != 0)
        normalized[0] = '\0';
    return finish_ownership_call(result, normalized, owner, group);
}

/// @brief Intercepts descriptor-based ownership changes and resolves the descriptor path.
/// @param descriptor File descriptor passed to fchown.
/// @param owner Requested UID.
/// @param group Requested GID.
/// @return Result from libc or the rootless compatibility shim.
/// @throws None.
int fchown(int descriptor, uid_t owner, gid_t group)
{
    union
    {
        void *object;
        fchown_function function;
    } symbol;
    symbol.object = dlsym(RTLD_NEXT, "fchown");
    if (symbol.function == 0)
    {
        errno = ENOSYS;
        return -1;
    }
    const int result = symbol.function(descriptor, owner, group);
    char path[PATH_MAX];
    if (descriptor_path(descriptor, path, sizeof(path)) != 0)
        path[0] = '\0';
    return finish_ownership_call(result, path, owner, group);
}

/// @brief Intercepts no-follow path ownership changes.
/// @param path Path passed to lchown.
/// @param owner Requested UID.
/// @param group Requested GID.
/// @return Result from libc or the rootless compatibility shim.
/// @throws None.
int lchown(const char *path, uid_t owner, gid_t group)
{
    union
    {
        void *object;
        lchown_function function;
    } symbol;
    symbol.object = dlsym(RTLD_NEXT, "lchown");
    if (symbol.function == 0)
    {
        errno = ENOSYS;
        return -1;
    }
    const int result = symbol.function(path, owner, group);
    char path_buffer[PATH_MAX];
    if (resolve_at_path(path, AT_FDCWD, path_buffer, sizeof(path_buffer)) != 0)
        path_buffer[0] = '\0';
    return finish_ownership_call(result, path_buffer, owner, group);
}

/// @brief Intercepts directory-relative ownership changes and resolves target paths.
/// @param directory Directory descriptor passed to fchownat.
/// @param path Relative or absolute path passed to fchownat.
/// @param owner Requested UID.
/// @param group Requested GID.
/// @param flags fchownat flags controlling symlink behavior.
/// @return Result from libc or the rootless compatibility shim.
/// @throws None.
int fchownat(int directory, const char *path, uid_t owner, gid_t group, int flags)
{
    union
    {
        void *object;
        fchownat_function function;
    } symbol;
    symbol.object = dlsym(RTLD_NEXT, "fchownat");
    if (symbol.function == 0)
    {
        errno = ENOSYS;
        return -1;
    }
    const int result =
        symbol.function(directory, path, owner, group, flags);
    char path_buffer[PATH_MAX];
    if (path[0] == '\0' && (flags & AT_EMPTY_PATH) != 0)
    {
        if (descriptor_path(directory, path_buffer, sizeof(path_buffer)) != 0)
            path_buffer[0] = '\0';
    }
    else if (resolve_at_path(path, directory, path_buffer, sizeof(path_buffer)) != 0)
    {
        path_buffer[0] = '\0';
    }
    else if ((flags & AT_SYMLINK_NOFOLLOW) == 0 &&
             !(path[0] == '\0' && (flags & AT_EMPTY_PATH) != 0))
    {
        char real_path[PATH_MAX];
        if (realpath(path_buffer, real_path) != NULL &&
            normalize_absolute_path(
                real_path, path_buffer, sizeof(path_buffer)) != 0)
            path_buffer[0] = '\0';
    }
    return finish_ownership_call(result, path_buffer, owner, group);
}
