#pragma once

#include <filesystem>
#include <string_view>

#include <sys/types.h>

namespace alfs::runner
{
/// @brief Owns a uniquely created temporary sibling until it is committed or destroyed.
///
/// @details The file is created next to its destination with a random name and
/// `O_CREAT | O_EXCL | O_NOFOLLOW`, so creation never removes or follows an
/// existing entry. The owner records the new inode. Destruction closes the
/// descriptor and unlinks the path only while it still names that inode; a
/// replacement at the temporary path is left alone. Non-regular entries can
/// replace the initial regular file through release_path() and adopt_path().
class PendingFile
{
public:
    /// @brief Creates a temporary regular file next to @p destination.
    /// @param destination Final path the temporary file will be renamed over.
    /// @param prefix Hidden temporary-name prefix, such as `.alfs-deploy-`.
    /// @param mode Permission bits for creation, before the umask is applied.
    /// @throws std::runtime_error If a unique file cannot be created or inspected.
    PendingFile(const std::filesystem::path &destination, std::string_view prefix,
                mode_t mode = 0600);
    /// @brief Closes the descriptor and removes only the still-owned temporary entry.
    /// @throws None.
    ~PendingFile();

    PendingFile(const PendingFile &) = delete;
    PendingFile &operator=(const PendingFile &) = delete;
    PendingFile(PendingFile &&) = delete;
    PendingFile &operator=(PendingFile &&) = delete;

    /// @brief Returns the temporary path next to the destination.
    /// @return Temporary path; it remains valid after commit() for diagnostics.
    /// @throws None.
    [[nodiscard]] const std::filesystem::path &path() const noexcept { return path_; }

    /// @brief Returns the open descriptor of the initial regular file.
    /// @return Writable descriptor, or -1 after close(), release_path(), or commit().
    /// @throws None.
    [[nodiscard]] int descriptor() const noexcept { return descriptor_; }

    /// @brief Closes the initial descriptor without giving up ownership of the path.
    /// @return Zero on success, or the `errno` reported by close().
    /// @throws None.
    int close() noexcept;

    /// @brief Removes the owned regular file so another entry type can take its path.
    ///
    /// @details The caller must then create the replacement without overwriting an
    /// existing entry and call adopt_path(). A path replaced by someone else is
    /// never removed and makes this function throw.
    /// @throws std::runtime_error If closing or removal fails, or another entry replaced the path.
    void release_path();

    /// @brief Takes ownership of an entry created after release_path().
    /// @throws std::runtime_error If the path cannot be inspected.
    /// @throws std::logic_error If this object still owns its initial entry.
    void adopt_path();

    /// @brief Closes the file and renames the owned temporary entry over the destination.
    /// @throws std::runtime_error If closing or renaming fails, or another entry replaced the path.
    void commit();

private:
    /// @brief Tells whether the path still names the recorded inode.
    /// @return True only for the entry owned by this object.
    /// @throws None.
    [[nodiscard]] bool owns_path() const noexcept;

    /// @brief Relinquishes ownership and removes the path only if it is still ours.
    /// @throws None.
    void cleanup() noexcept;

    std::filesystem::path destination_;
    std::filesystem::path path_;
    int descriptor_ = -1;
    dev_t device_{};
    ino_t inode_{};
    bool owned_ = false;
};
} // namespace alfs::runner
