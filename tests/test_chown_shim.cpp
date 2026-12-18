#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "TestTempDir.hpp"

namespace fs = std::filesystem;

namespace
{
using ChownFunction = int (*)(const char *, uid_t, gid_t);
using FchownatFunction = int (*)(int, const char *, uid_t, gid_t, int);

/// @brief Throws when @p condition is false (works with NDEBUG builds).
/// @param condition Checked condition.
/// @param message Failure description.
/// @throws std::runtime_error If @p condition is false.
void require(bool condition, const std::string &message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

/// @brief Owns a unique temporary directory and removes it on destruction.
class TemporaryDirectory
{
public:
    /// @brief Creates a unique directory below the system temporary directory.
    /// @throws std::filesystem::filesystem_error If the directory cannot be created.
    TemporaryDirectory()
    {
        path_ = alfs::test::make_temp_dir("alfs-chown-shim");
        fs::create_directories(path_);
        path_ = fs::canonical(path_);
    }

    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    TemporaryDirectory(TemporaryDirectory &&) = delete;
    TemporaryDirectory &operator=(TemporaryDirectory &&) = delete;

    /// @brief Removes the directory tree without throwing.
    ~TemporaryDirectory()
    {
        std::error_code error;
        fs::remove_all(path_, error);
    }

    /// @brief Returns the canonical directory path.
    /// @return Directory path.
    [[nodiscard]] const fs::path &path() const { return path_; }

private:
    fs::path path_;
};

/// @brief Reads the ownership map written by the shim.
/// @param log Ownership map path.
/// @return One string per line; empty when the file does not exist.
/// @throws None.
std::vector<std::string> read_lines(const fs::path &log)
{
    std::vector<std::string> lines;
    std::ifstream input(log);
    for (std::string line; std::getline(input, line);)
    {
        lines.push_back(line);
    }
    return lines;
}

/// @brief Formats the ownership-map line the shim writes for a path.
/// @param path Recorded absolute path.
/// @param uid Recorded UID.
/// @param gid Recorded GID.
/// @return Tab-separated record without the trailing newline.
/// @throws std::bad_alloc If the string cannot be built.
std::string record(const fs::path &path, unsigned uid, unsigned gid)
{
    return path.string() + "\t" + std::to_string(uid) + "\t" + std::to_string(gid);
}

/// @brief Calls the shim's interposers directly through dlopen.
/// @param shim Built shim library.
/// @param root Temporary test directory.
/// @throws std::runtime_error If a check fails.
void test_direct_calls(const fs::path &shim, const fs::path &root)
{
    void *handle = dlopen(shim.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr)
    {
        throw std::runtime_error(std::string("dlopen failed: ") + dlerror());
    }
    const auto shim_chown = reinterpret_cast<ChownFunction>(dlsym(handle, "chown"));
    const auto shim_fchownat = reinterpret_cast<FchownatFunction>(dlsym(handle, "fchownat"));
    require(shim_chown != nullptr && shim_fchownat != nullptr,
            "the shim must export chown and fchownat");
    require(dlsym(handle, "record_ownership") == nullptr, "internal helpers must not be exported");

    const fs::path log = root / "direct.tsv";
    setenv("ALFS_OWNERSHIP_LOG", log.c_str(), 1);
    const fs::path file = root / "file";
    std::ofstream(file) << "x";

    // Unmapped IDs fail with EPERM for an unprivileged caller and are emulated;
    // as root they succeed. Either way the call succeeds, is recorded, and
    // leaves errno as it was on entry.
    errno = EBADF;
    require(shim_chown(file.c_str(), 1234, 5678) == 0, "chown must succeed for unmapped IDs");
    require(errno == EBADF, "a successful chown must preserve errno");
    require(read_lines(log).back() == record(file, 1234, 5678), "chown must be recorded");

    // A partial update keeps the previously recorded owner.
    require(shim_chown(file.c_str(), static_cast<uid_t>(-1), 99) == 0,
            "group-only chown must succeed");
    require(read_lines(log).back() == record(file, 1234, 99),
            "a group-only change must keep the recorded owner");

    // Real failures are passed through unchanged and not recorded.
    const std::size_t before = read_lines(log).size();
    errno = 0;
    require(shim_chown((root / "missing").c_str(), 1, 1) == -1 && errno == ENOENT,
            "chown of a missing file must fail with ENOENT");
    require(read_lines(log).size() == before, "failed calls must not be recorded");

    // Descriptor-relative call with AT_EMPTY_PATH records the descriptor's file.
    const int descriptor = open(file.c_str(), O_RDONLY | O_CLOEXEC);
    require(descriptor >= 0, "cannot open test file");
    require(shim_fchownat(descriptor, "", 42, 43, AT_EMPTY_PATH) == 0,
            "fchownat with AT_EMPTY_PATH must succeed");
    close(descriptor);
    require(read_lines(log).back() == record(file, 42, 43),
            "fchownat with AT_EMPTY_PATH must record the descriptor's path");

    // ".." after a symbolic link is resolved after the link, as the kernel does:
    // root/dirlink -> root/real/inner, so dirlink/../file is root/real/file.
    const auto shim_lchown = reinterpret_cast<ChownFunction>(dlsym(handle, "lchown"));
    require(shim_lchown != nullptr, "the shim must export lchown");
    fs::create_directories(root / "real" / "inner");
    std::ofstream(root / "real" / "file") << "y";
    fs::create_symlink(root / "real" / "inner", root / "dirlink");
    require(shim_fchownat(AT_FDCWD, (root / "dirlink" / ".." / "file").c_str(), 5, 6, 0) == 0,
            "fchownat through link/.. must succeed");
    require(read_lines(log).back() == record(root / "real" / "file", 5, 6),
            "fchownat must record the file below the link's target parent");
    require(shim_lchown((root / "dirlink" / ".." / "file").c_str(), 7, 8) == 0,
            "lchown through link/.. must succeed");
    require(read_lines(log).back() == record(root / "real" / "file", 7, 8),
            "lchown must resolve the directory part through the link");
    // No-follow on the link itself records the link, not its target.
    require(shim_fchownat(AT_FDCWD, (root / "dirlink").c_str(), 9, 10, AT_SYMLINK_NOFOLLOW) == 0,
            "fchownat AT_SYMLINK_NOFOLLOW must succeed");
    require(read_lines(log).back() == record(root / "dirlink", 9, 10),
            "AT_SYMLINK_NOFOLLOW must record the link itself");

    // A recorded ID that does not fit uid_t, or an overlong line, is ignored
    // when a partial update merges the previous entry.
    {
        std::ofstream append(log, std::ios::app);
        append << (root / "real" / "file").string() << "\t99999999999\t11\n";
        append << std::string(10000, 'x') << "\t1\t1\n";
    }
    require(shim_chown((root / "real" / "file").c_str(), static_cast<uid_t>(-1), 12) == 0,
            "group-only chown after a bad entry must succeed");
    require(read_lines(log).back() == record(root / "real" / "file", 7, 12),
            "an out-of-range UID must not replace the recorded owner");

    // Without a log path nothing is written.
    unsetenv("ALFS_OWNERSHIP_LOG");
    const std::size_t final_size = read_lines(log).size();
    require(shim_chown(file.c_str(), 7, 7) == 0, "chown without a log must still succeed");
    require(read_lines(log).size() == final_size, "no log path must disable recording");
    dlclose(handle);
}

/// @brief Runs coreutils chown with the shim preloaded, as the sandbox does.
/// @param shim Built shim library.
/// @param root Temporary test directory.
/// @throws std::runtime_error If a check fails.
void test_preloaded_chown(const fs::path &shim, const fs::path &root)
{
    const fs::path log = root / "preload.tsv";
    const fs::path target = root / "target";
    const fs::path link = root / "link";
    std::ofstream(target) << "x";
    fs::create_symlink(target, link);

    const auto run_chown = [&](const std::vector<std::string> &arguments)
    {
        const pid_t child = fork();
        require(child >= 0, "fork failed");
        if (child == 0)
        {
            setenv("LD_PRELOAD", shim.c_str(), 1);
            setenv("ALFS_OWNERSHIP_LOG", log.c_str(), 1);
            std::vector<char *> argv;
            argv.push_back(const_cast<char *>("chown"));
            for (const std::string &argument : arguments)
            {
                argv.push_back(const_cast<char *>(argument.c_str()));
            }
            argv.push_back(nullptr);
            execvp("chown", argv.data());
            _exit(127);
        }
        int status = 0;
        waitpid(child, &status, 0);
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    };

    require(run_chown({"2000:3000", link.string()}) == 0, "preloaded chown must succeed");
    require(read_lines(log).back() == record(target, 2000, 3000),
            "chown through a symlink must record the target");
    require(run_chown({"-h", "4000:5000", link.string()}) == 0, "preloaded chown -h must succeed");
    require(read_lines(log).back() == record(link, 4000, 5000),
            "chown -h must record the symlink itself");
    require(run_chown({"1:1", (root / "missing").string()}) != 0,
            "preloaded chown of a missing file must fail");
}
} // namespace

/// @brief Exercises the LD_PRELOAD ownership recorder.
/// @return Zero on success, one on failure.
int main()
{
    try
    {
        const fs::path shim = ALFS_CHOWN_SHIM_PATH;
        const TemporaryDirectory root;
        test_direct_calls(shim, root.path());
        test_preloaded_chown(shim, root.path());
    }
    catch (const std::exception &error)
    {
        std::cerr << "test_chown_shim failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "test_chown_shim passed\n";
    return 0;
}
