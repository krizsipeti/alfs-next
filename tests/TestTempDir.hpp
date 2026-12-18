#pragma once

/// @file TestTempDir.hpp
/// @brief Private scratch directories for the tests.

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace alfs::test
{
/// @brief A fresh, private (mode 0700) directory below the temporary directory,
/// removed with everything in it when the object goes away.
///
/// @details The name comes from mkdtemp(), so parallel and repeated runs never
/// share or collide on a directory. Removal first makes read-only directories
/// writable again, so a test that leaves a read-only tree behind still cleans
/// up. Set ALFS_KEEP_TEST_TMP=1 to keep the directories for debugging.
class TempDir
{
public:
    /// @brief Creates the directory.
    /// @param stem Name prefix, such as "alfs-next-sandbox".
    /// @throws std::runtime_error If the directory cannot be created.
    explicit TempDir(std::string_view stem);

    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;
    TempDir(TempDir &&) = delete;
    TempDir &operator=(TempDir &&) = delete;

    /// @brief Removes the directory tree without throwing.
    ~TempDir()
    {
        if (const char *keep = std::getenv("ALFS_KEEP_TEST_TMP"); keep != nullptr && *keep != '\0')
            return;
        remove_tree(path_);
    }

    /// @brief Returns the directory.
    /// @return Absolute path.
    /// @throws None.
    [[nodiscard]] const std::filesystem::path &path() const { return path_; }

    /// @brief Returns a path inside the directory.
    /// @param name Relative path.
    /// @return `path() / name`.
    /// @throws None.
    [[nodiscard]] std::filesystem::path operator/(const std::filesystem::path &name) const
    {
        return path_ / name;
    }

    /// @brief Removes a tree, making read-only directories writable first.
    /// @param root Tree to remove; symbolic links are removed, never followed.
    /// @throws None.
    static void remove_tree(const std::filesystem::path &root)
    {
        std::error_code error;
        std::filesystem::remove_all(root, error);
        if (!error)
            return;
        std::filesystem::recursive_directory_iterator walk(
            root, std::filesystem::directory_options::skip_permission_denied, error);
        ::chmod(root.c_str(), 0700);
        for (; !error && walk != std::filesystem::recursive_directory_iterator();
             walk.increment(error))
        {
            if (walk->is_directory(error) && !walk->is_symlink(error))
                ::chmod(walk->path().c_str(), 0700);
        }
        error.clear();
        std::filesystem::remove_all(root, error);
    }

private:
    std::filesystem::path path_;
};

/// @brief Creates a fresh private directory below the temporary directory; the caller removes it.
/// @param stem Name prefix.
/// @return Absolute path of the new, empty directory (mode 0700).
/// @throws std::runtime_error If it cannot be created.
inline std::filesystem::path make_temp_dir(std::string_view stem)
{
    std::string pattern =
        (std::filesystem::temp_directory_path() / (std::string(stem) + "-XXXXXX")).string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    if (::mkdtemp(buffer.data()) == nullptr)
        throw std::runtime_error("mkdtemp " + pattern + ": " + std::strerror(errno));
    return {buffer.data()};
}

/// @brief Creates a fresh empty file below the temporary directory; the caller removes it.
/// @param stem Name prefix.
/// @param suffix Name suffix, such as ".toml".
/// @return Absolute path of the new, empty file (mode 0600).
/// @throws std::runtime_error If it cannot be created.
inline std::filesystem::path make_temp_file(std::string_view stem, std::string_view suffix)
{
    std::string pattern = (std::filesystem::temp_directory_path() /
                           (std::string(stem) + "-XXXXXX" + std::string(suffix)))
                              .string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    const int descriptor = ::mkstemps(buffer.data(), static_cast<int>(suffix.size()));
    if (descriptor < 0)
        throw std::runtime_error("mkstemps " + pattern + ": " + std::strerror(errno));
    ::close(descriptor);
    return {buffer.data()};
}

inline TempDir::TempDir(std::string_view stem)
    : path_(make_temp_dir(stem))
{
}
} // namespace alfs::test
