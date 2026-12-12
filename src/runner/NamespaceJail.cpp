#include "alfs/runner/NamespaceJail.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace alfs::runner
{
    namespace
    {
        constexpr std::string_view kChownShimSource = R"c(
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
)c";

        /// @brief Checks whether the chroot has a shell and dynamic loader for LD_PRELOAD.
        ///
        /// @param rootfs Target root filesystem bound as the chroot.
        /// @return True when a supported shell and a recognizable loader are present.
        /// @throws None.
        bool supports_dynamic_preload(const std::filesystem::path &rootfs)
        {
            const std::array<std::filesystem::path, 4> shells = {
                rootfs / "bin" / "sh", rootfs / "bin" / "bash",
                rootfs / "usr" / "bin" / "sh",
                rootfs / "usr" / "bin" / "bash"};
            const bool shell_present = std::any_of(
                shells.begin(), shells.end(),
                [](const std::filesystem::path &shell)
                {
                    std::error_code error;
                    return std::filesystem::is_regular_file(shell, error) ||
                           std::filesystem::is_symlink(shell, error);
                });
            if (!shell_present)
                return false;

            const std::array<std::filesystem::path, 4> library_directories = {
                rootfs / "lib", rootfs / "lib64",
                rootfs / "usr" / "lib", rootfs / "usr" / "lib64"};
            for (const std::filesystem::path &directory : library_directories)
            {
                std::error_code error;
                std::filesystem::directory_iterator current(
                    directory,
                    std::filesystem::directory_options::skip_permission_denied,
                    error);
                if (error)
                    continue;

                const std::filesystem::directory_iterator end;
                while (current != end)
                {
                    const std::string filename =
                        current->path().filename().string();
                    const bool loader_name =
                        filename.starts_with("ld-linux") ||
                        filename.starts_with("ld-musl") ||
                        filename.starts_with("ld-") ||
                        filename == "ld.so" ||
                        filename.starts_with("ld64.so");
                    if (loader_name)
                    {
                        std::error_code exists_error;
                        if (std::filesystem::exists(
                                current->path(), exists_error) &&
                            !exists_error)
                            return true;
                    }

                    current.increment(error);
                    if (error)
                        break;
                }
            }
            return false;
        }

        /// @brief Waits for the host C compiler process to finish.
        ///
        /// @param child Process identifier returned by fork.
        /// @return True when the compiler exits successfully.
        /// @throws std::runtime_error If waiting for the compiler fails.
        bool compiler_succeeded(pid_t child)
        {
            int status = 0;
            while (waitpid(child, &status, 0) < 0)
            {
                if (errno != EINTR)
                    throw std::runtime_error(
                        "Unable to wait for ownership shim compiler.");
            }
            return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        }

        /// @brief Compiles and caches the ownership shim in a private host temporary directory.
        ///
        /// @return The compiled shared-library path, or no value when unavailable.
        /// @throws None; compiler and filesystem failures intentionally fall back without preload.
        std::optional<std::filesystem::path> compile_chown_shim()
        {
            const auto warn_unavailable = [](const std::string &reason)
            {
                std::cerr << "[WARN] Rootless ownership shim unavailable (" << reason
                          << "); continuing without LD_PRELOAD.\n";
            };

            try
            {
                const std::filesystem::path cache_directory =
                    std::filesystem::temp_directory_path() /
                    ("alfs-next-chown-shim-" +
                     std::to_string(static_cast<unsigned long long>(geteuid())));
                std::error_code directory_error;
                std::filesystem::create_directory(
                    cache_directory, directory_error);
                if (directory_error &&
                    directory_error != std::errc::file_exists)
                {
                    warn_unavailable(directory_error.message());
                    return std::nullopt;
                }

                struct stat directory_info
                {
                };
                if (lstat(cache_directory.c_str(), &directory_info) != 0 ||
                    !S_ISDIR(directory_info.st_mode) ||
                    directory_info.st_uid != geteuid())
                {
                    warn_unavailable(
                        "cache directory is not a private directory owned by this user");
                    return std::nullopt;
                }
                if ((directory_info.st_mode & 0777) != S_IRWXU &&
                    chmod(cache_directory.c_str(), S_IRWXU) != 0)
                {
                    warn_unavailable(
                        "unable to restrict cache directory permissions");
                    return std::nullopt;
                }

                const std::filesystem::path source_path =
                    cache_directory / "libalfs_chown_shim.c";
                const std::filesystem::path library_path =
                    cache_directory / "libalfs_chown_shim.so";
                std::error_code library_error;
                const std::filesystem::file_status library_status =
                    std::filesystem::symlink_status(library_path, library_error);
                if (!library_error &&
                    std::filesystem::is_regular_file(library_status))
                {
                    std::ifstream cached_source(source_path, std::ios::binary);
                    const std::string contents{
                        std::istreambuf_iterator<char>(cached_source),
                        std::istreambuf_iterator<char>()};
                    if (contents == kChownShimSource)
                        return library_path;
                }

                const std::string temporary_suffix =
                    ".tmp-" + std::to_string(static_cast<long long>(getpid()));
                const std::filesystem::path temporary_source =
                    source_path.string() + temporary_suffix + ".c";
                const std::filesystem::path temporary_library =
                    library_path.string() + temporary_suffix;
                {
                    std::ofstream source(temporary_source, std::ios::binary);
                    source.write(
                        kChownShimSource.data(),
                        static_cast<std::streamsize>(
                            kChownShimSource.size()));
                    source.close();
                    if (!source)
                    {
                        warn_unavailable("unable to write compiler source");
                        return std::nullopt;
                    }
                }

                const pid_t child = fork();
                if (child < 0)
                {
                    warn_unavailable("unable to start the C compiler");
                    std::error_code remove_error;
                    std::filesystem::remove(temporary_source, remove_error);
                    return std::nullopt;
                }
                if (child == 0)
                {
                    execlp(
                        "cc", "cc", "-std=c11", "-shared", "-fPIC", "-O2",
                        "-Wall", "-Wextra", "-Wpedantic", "-o",
                        temporary_library.c_str(), temporary_source.c_str(),
                        "-ldl", static_cast<char *>(nullptr));
                    _exit(127);
                }
                if (!compiler_succeeded(child))
                {
                    warn_unavailable("cc failed to compile the shared library");
                    std::error_code remove_error;
                    std::filesystem::remove(temporary_source, remove_error);
                    std::filesystem::remove(temporary_library, remove_error);
                    return std::nullopt;
                }

                std::error_code rename_error;
                std::filesystem::rename(
                    temporary_source, source_path, rename_error);
                if (rename_error)
                {
                    warn_unavailable(
                        "unable to cache compiler source: " +
                        rename_error.message());
                    std::error_code remove_error;
                    std::filesystem::remove(temporary_source, remove_error);
                    std::filesystem::remove(temporary_library, remove_error);
                    return std::nullopt;
                }
                std::filesystem::rename(
                    temporary_library, library_path, rename_error);
                if (rename_error)
                {
                    warn_unavailable(
                        "unable to cache compiled library: " +
                        rename_error.message());
                    std::error_code remove_error;
                    std::filesystem::remove(temporary_library, remove_error);
                    return std::nullopt;
                }
                return library_path;
            }
            catch (const std::exception &error)
            {
                warn_unavailable(error.what());
                return std::nullopt;
            }
        }

        /// @brief Returns the per-process cached result of compiling the ownership shim.
        ///
        /// @return The cached library path, or no value after a graceful fallback.
        /// @throws None.
        const std::optional<std::filesystem::path> &cached_chown_shim()
        {
            static const std::optional<std::filesystem::path> library =
                compile_chown_shim();
            return library;
        }

        /// @brief Writes a complete buffer to a file descriptor.
        ///
        /// @param descriptor Open file descriptor receiving the bytes.
        /// @param buffer Data to write.
        /// @param size Number of bytes to write.
        /// @throws std::runtime_error If writing fails.
        void write_all(int descriptor, const char *buffer, size_t size)
        {
            size_t written = 0;
            while (written < size)
            {
                const ssize_t count = ::write(descriptor, buffer + written, size - written);
                if (count < 0)
                {
                    if (errno == EINTR)
                        continue;
                    throw std::runtime_error("Unable to write captured build output.");
                }
                written += static_cast<size_t>(count);
            }
        }

        /// @brief Prepares a private regular file for chroot ownership records.
        ///
        /// @param path Host-side path used by the build's ownership map.
        /// @return Absolute normalized path to the prepared file.
        /// @throws std::runtime_error If the file cannot be safely opened and restricted.
        std::filesystem::path prepare_ownership_log(
            const std::filesystem::path &path)
        {
            const std::filesystem::path absolute_path =
                std::filesystem::absolute(path).lexically_normal();
            std::filesystem::create_directories(absolute_path.parent_path());
            const int descriptor = ::open(
                absolute_path.c_str(),
                O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW,
                S_IRUSR | S_IWUSR);
            if (descriptor < 0)
                throw std::runtime_error(
                    "Unable to open ownership log " + absolute_path.string() +
                    ": " + std::strerror(errno));

            struct stat status
            {
            };
            const int stat_result = fstat(descriptor, &status);
            const int permission_result =
                fchmod(descriptor, S_IRUSR | S_IWUSR);
            const int close_result = ::close(descriptor);
            if (stat_result != 0 || !S_ISREG(status.st_mode) ||
                permission_result != 0 || close_result != 0)
            {
                throw std::runtime_error(
                    "Ownership log must be a writable regular file: " +
                    absolute_path.string());
            }
            return absolute_path;
        }
    } // namespace

    /// @brief Stores the target root filesystem path used by the sandbox.
    ///
    /// @param rootfs_dir Target filesystem writable by the build.
    /// @param ownership_log_path Host file receiving in-chroot ownership updates.
    NamespaceJail::NamespaceJail(
        std::filesystem::path rootfs_dir,
        std::filesystem::path ownership_log_path,
        std::filesystem::path sources_dir,
        bool live_system)
        : rootfs_dir_(std::move(rootfs_dir)),
          ownership_log_path_(std::move(ownership_log_path)),
          sources_dir_(std::move(sources_dir)),
          live_system_(live_system)
    {
    }

    void NamespaceJail::set_overlay_mounts(std::vector<OverlayMount> mounts)
    {
        overlay_mounts_ = std::move(mounts);
    }

    std::vector<std::string> NamespaceJail::root_mount_arguments(
        const std::filesystem::path &rootfs) const
    {
        if (overlay_mounts_.empty())
            return {"--bind", rootfs.string(), "/"};
        std::vector<std::string> args;
        for (const OverlayMount &mount : overlay_mounts_)
            args.insert(args.end(), {"--overlay-src", mount.lower.string(),
                                     "--overlay", mount.upper.string(),
                                     mount.work.string(), mount.destination});
        return args;
    }

    std::vector<std::string> NamespaceJail::namespace_arguments(
        core::ExecContext context) const
    {
        if (!live_system_)
            return {"bwrap", "--unshare-all", "--unshare-user", "--disable-userns",
                    "--die-with-parent", "--new-session"};
        if (context == core::ExecContext::HostCrossUser)
            throw std::runtime_error(
                "Cross-toolchain (host) steps cannot run in live mode.");
        // The running system is changed by the real root user: no user
        // namespace, so chown/chgrp to any system account really happens.
        return {"bwrap", "--unshare-ipc", "--unshare-pid", "--unshare-net",
                "--unshare-uts", "--unshare-cgroup-try", "--die-with-parent",
                "--new-session"};
    }

    /// @brief Executes commands inside a Bubblewrap namespace and captures their output.
    ///
    /// HostCrossUser mode provides writable temporary filesystems at /tmp and
    /// /dev/shm while preserving writable rootfs and external work directories.
    /// ChrootRoot mode optionally preloads a cached ownership shim for rootless
    /// user namespaces. The exported LFS path is normalized without a trailing separator.
    ///
    /// @param context Host-cross-user or chroot execution context.
    /// @param script Commands to execute with bash.
    /// @param env Environment variables for the commands.
    /// @param workdir Working directory inside the sandbox.
    /// @param env_preamble Optional host-cross environment setup.
    /// @param log_file Optional file receiving combined command output.
    /// @param verbose Whether command output is also streamed to the terminal.
    /// @return Process exit status, or -1 if the process did not exit normally.
    /// @throws std::runtime_error If process creation, output capture, or waiting fails.
    int NamespaceJail::run_in_context(
        core::ExecContext context,
        const std::string &script,
        const std::map<std::string, std::string> &env,
        const std::filesystem::path &workdir,
        const std::string &env_preamble,
        const std::filesystem::path &log_file,
        bool verbose) const
    {
        std::filesystem::path rootfs =
            std::filesystem::absolute(rootfs_dir_).lexically_normal();
        while (rootfs != rootfs.root_path() && rootfs.filename().empty())
        {
            rootfs = rootfs.parent_path();
        }
        std::optional<std::filesystem::path> ownership_shim;
        std::optional<std::filesystem::path> ownership_log;
        if (context == core::ExecContext::ChrootRoot &&
            !live_system_ && !ownership_log_path_.empty())
        {
            ownership_log = prepare_ownership_log(ownership_log_path_);
            if (supports_dynamic_preload(rootfs))
                ownership_shim = cached_chown_shim();
        }
        std::vector<std::string> args = namespace_arguments(context);
        std::filesystem::path host_workdir;

        if (context == core::ExecContext::HostCrossUser)
        {
            args.insert(args.end(), {"--ro-bind", "/", "/"});
            args.insert(args.end(), {
                "--proc", "/proc",
                "--dev", "/dev",
                "--tmpfs", "/tmp",
                "--tmpfs", "/dev/shm"});
            if (!workdir.empty())
            {
                host_workdir =
                    std::filesystem::absolute(workdir).lexically_normal();
                const std::filesystem::path relative_workdir =
                    host_workdir.lexically_relative(rootfs);
                const bool workdir_inside_rootfs =
                    !relative_workdir.empty() &&
                    *relative_workdir.begin() != "..";
                if (!workdir_inside_rootfs)
                    args.insert(args.end(), {
                        "--bind", host_workdir.string(), host_workdir.string()});
            }
            args.insert(args.end(), {"--bind", rootfs.string(), rootfs.string()});
        }
        else
        {
            std::filesystem::create_directories(rootfs / "proc");
            std::filesystem::create_directories(rootfs / "dev" / "shm");
            std::filesystem::create_directories(rootfs / "tmp");
            std::filesystem::create_directories(rootfs / "run");
            if (std::filesystem::exists("/sys"))
                std::filesystem::create_directories(rootfs / "sys");

            const std::vector<std::string> root_mount = root_mount_arguments(rootfs);
            args.insert(args.end(), root_mount.begin(), root_mount.end());
            if (std::filesystem::exists("/sys"))
                args.insert(args.end(), {"--ro-bind", "/sys", "/sys"});
            // Build steps always see their sources at /sources; with overlays
            // the build trees must bypass the capture, so bind them directly.
            if (!sources_dir_.empty())
            {
                const std::filesystem::path sources =
                    std::filesystem::absolute(sources_dir_).lexically_normal();
                if (!overlay_mounts_.empty() ||
                    sources != (rootfs / "sources").lexically_normal())
                {
                    std::filesystem::create_directories(sources);
                    args.insert(args.end(), {"--bind", sources.string(), "/sources"});
                }
            }
        }

        if (context != core::ExecContext::HostCrossUser)
        {
            args.insert(args.end(), {"--proc", "/proc", "--dev", "/dev",
                                     "--tmpfs", "/tmp", "--tmpfs", "/run",
                                     "--tmpfs", "/dev/shm"});
            if (ownership_shim)
            {
                args.insert(args.end(), {
                    "--ro-bind", ownership_shim->string(),
                    "/tmp/.alfs-chown-shim.so"});
            }
            if (ownership_log)
            {
                args.insert(args.end(), {
                    "--bind", ownership_log->string(),
                    "/tmp/.alfs-ownership.tsv"});
            }
        }

        args.insert(args.end(), {"--clearenv"});
        if (context == core::ExecContext::HostCrossUser)
        {
            args.insert(args.end(), {"--setenv", "PATH", "/usr/bin:/usr/sbin:/bin:/sbin"});
            args.insert(args.end(), {"--setenv", "HOME", "/root"});
            args.insert(args.end(), {"--setenv", "LFS", rootfs.string()});
        }
        else
        {
            args.insert(args.end(), {
                "--setenv", "PATH",
                "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
                "--setenv", "HOME", "/root",
                "--setenv", "TERM", "xterm-256color",
                "--setenv", "PS1", "(lfs chroot) \\u:\\w\\$ "});
        }
        std::map<std::string, std::string> sandbox_env = env;
        if (ownership_shim)
        {
            const auto preload = sandbox_env.find("LD_PRELOAD");
            if (preload == sandbox_env.end() || preload->second.empty())
                sandbox_env["LD_PRELOAD"] = "/tmp/.alfs-chown-shim.so";
            else
                preload->second =
                    "/tmp/.alfs-chown-shim.so:" + preload->second;
        }
        if (ownership_log)
            sandbox_env["ALFS_OWNERSHIP_LOG"] =
                "/tmp/.alfs-ownership.tsv";
        for (const auto &[key, value] : sandbox_env)
        {
            std::string environment_value = value;
            if (key == "LFS")
            {
                while (environment_value.size() > 1 &&
                       environment_value.back() == '/')
                {
                    environment_value.pop_back();
                }
            }
            args.insert(args.end(), {"--setenv", key, environment_value});
        }
        if (!workdir.empty())
            args.insert(args.end(), {
                "--chdir",
                context == core::ExecContext::HostCrossUser
                    ? host_workdir.string()
                    : workdir.string()});
        // Live mode has no user namespace, so --uid/--gid are unavailable:
        // root steps already run as root, unprivileged ones drop privileges.
        if (!live_system_ && context == core::ExecContext::ChrootRoot)
            args.insert(args.end(), {"--uid", "0", "--gid", "0"});
        else if (!live_system_ && context == core::ExecContext::ChrootUnprivileged)
            args.insert(args.end(), {"--uid", "65534", "--gid", "65534"});
        std::string command = "set -e\n";
        if (context == core::ExecContext::ChrootRoot ||
            context == core::ExecContext::ChrootUnprivileged)
        {
            command +=
                "if [ -d /etc/profile.d ]; then\n"
                "  for _alfs_profile in /etc/profile.d/*.sh; do\n"
                "    if [ -r \"$_alfs_profile\" ]; then\n"
                "      . \"$_alfs_profile\" || true\n"
                "    fi\n"
                "  done\n"
                "  unset _alfs_profile\n"
                "fi\n"
                "set -e\n";
        }
        if (context == core::ExecContext::HostCrossUser && !env_preamble.empty())
            command += "export LFS\n" + env_preamble + "\n";
        command += script;
        args.push_back("--");
        if (live_system_ && context == core::ExecContext::ChrootUnprivileged)
            args.insert(args.end(), {"setpriv", "--reuid=65534", "--regid=65534",
                                     "--clear-groups"});
        args.insert(args.end(), {"/bin/bash", "--noprofile", "--norc", "-c",
                                 std::move(command)});

        int log_descriptor = -1;
        int output_pipe[2] = {-1, -1};
        if (!log_file.empty())
        {
            log_descriptor = ::open(log_file.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0666);
            if (log_descriptor < 0)
                throw std::runtime_error("Unable to open package log " + log_file.string() + ".");
            if (verbose && pipe(output_pipe) != 0)
            {
                ::close(log_descriptor);
                throw std::runtime_error("Unable to create build output pipe.");
            }
        }

        pid_t pid = fork();
        if (pid < 0)
        {
            if (log_descriptor >= 0)
                ::close(log_descriptor);
            if (output_pipe[0] >= 0)
            {
                ::close(output_pipe[0]);
                ::close(output_pipe[1]);
            }
            throw std::runtime_error("fork() failed in build sandbox");
        }
        if (pid == 0)
        {
            if (log_descriptor >= 0)
            {
                if (verbose)
                {
                    ::close(output_pipe[0]);
                    if (dup2(output_pipe[1], STDOUT_FILENO) < 0 ||
                        dup2(output_pipe[1], STDERR_FILENO) < 0)
                        _exit(126);
                    ::close(output_pipe[1]);
                }
                else if (dup2(log_descriptor, STDOUT_FILENO) < 0 ||
                         dup2(log_descriptor, STDERR_FILENO) < 0)
                {
                    _exit(126);
                }
                ::close(log_descriptor);
            }
            std::vector<char *> argv;
            argv.reserve(args.size() + 1);
            for (auto &arg : args)
                argv.push_back(arg.data());
            argv.push_back(nullptr);
            execvp(argv.front(), argv.data());
            std::perror("bwrap");
            _exit(127);
        }
        if (log_descriptor >= 0 && !verbose)
            ::close(log_descriptor);
        std::exception_ptr capture_failure;
        if (verbose && output_pipe[1] >= 0)
        {
            ::close(output_pipe[1]);
            std::array<char, 4096> buffer{};
            while (true)
            {
                const ssize_t count = ::read(output_pipe[0], buffer.data(), buffer.size());
                if (count == 0)
                    break;
                if (count < 0)
                {
                    if (errno == EINTR)
                        continue;
                    capture_failure = std::make_exception_ptr(
                        std::runtime_error("Unable to capture build command output."));
                    break;
                }
                const size_t byte_count = static_cast<size_t>(count);
                if (!capture_failure)
                {
                    try
                    {
                        write_all(log_descriptor, buffer.data(), byte_count);
                        write_all(STDOUT_FILENO, buffer.data(), byte_count);
                    }
                    catch (...)
                    {
                        capture_failure = std::current_exception();
                    }
                }
            }
            ::close(output_pipe[0]);
            ::close(log_descriptor);
        }
        int status = 0;
        while (waitpid(pid, &status, 0) < 0)
        {
            if (errno != EINTR)
                throw std::runtime_error("waitpid() failed for build sandbox");
        }
        if (capture_failure)
            std::rethrow_exception(capture_failure);
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
} // namespace alfs::runner
