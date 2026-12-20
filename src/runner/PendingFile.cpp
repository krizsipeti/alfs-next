#include "alfs/runner/PendingFile.hpp"

#include "alfs/core/ErrnoText.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

namespace alfs::runner
{
namespace
{
/// @brief Returns six random characters for a temporary file name.
/// @return Letters and digits; uniqueness is enforced separately with O_EXCL.
/// @throws std::bad_alloc If the suffix cannot be allocated.
std::string random_suffix()
{
    static constexpr std::string_view kAlphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    static std::atomic<std::uint64_t> sequence{0};
    std::array<unsigned char, 6> bytes{};
    if (::getrandom(bytes.data(), bytes.size(), GRND_NONBLOCK) !=
        static_cast<ssize_t>(bytes.size()))
    {
        // Uniqueness, not secrecy, matters here: O_EXCL retries on a clash.
        auto seed =
            static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        seed ^= static_cast<std::uint64_t>(::getpid()) << 32U;
        seed ^= sequence.fetch_add(1, std::memory_order_relaxed);
        for (unsigned char &byte : bytes)
        {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            byte = static_cast<unsigned char>(seed >> 56U);
        }
    }
    std::string suffix;
    suffix.reserve(bytes.size());
    for (const unsigned char byte : bytes)
        suffix += kAlphabet[byte % kAlphabet.size()];
    return suffix;
}

/// @brief Builds the part of a temporary name that precedes its random suffix.
/// @param destination Final path whose name and parent direct the temporary name.
/// @param prefix Hidden temporary-name prefix.
/// @return Prefix and as much of the destination name as fits within NAME_MAX.
/// @throws std::runtime_error If the prefix and random suffix cannot fit in NAME_MAX.
std::string temporary_stem(const std::filesystem::path &destination, std::string_view prefix)
{
    constexpr std::size_t kSuffixSize = 7; // a hyphen and six random characters
    const auto name_max = static_cast<std::size_t>(NAME_MAX);
    if (prefix.size() + kSuffixSize > name_max)
        throw std::runtime_error("Temporary file prefix is too long for " + destination.string());
    const std::string name = destination.filename().string();
    const std::size_t stem_size = std::min(name.size(), name_max - prefix.size() - kSuffixSize);
    return std::string(prefix) + name.substr(0, stem_size) + "-";
}

/// @brief Builds an error for a failed temporary-file operation.
/// @param what Operation that failed.
/// @param path Path involved in the operation.
/// @param error Saved `errno` value.
/// @return Exception describing the failure.
/// @throws std::bad_alloc If the message cannot be allocated.
std::runtime_error failure(const std::string &what, const std::filesystem::path &path, int error)
{
    return std::runtime_error(what + " " + path.string() + ": " + core::errno_text(error));
}
} // namespace

PendingFile::PendingFile(const std::filesystem::path &destination, std::string_view prefix,
                         mode_t mode)
    : destination_(destination)
{
    const std::string stem = temporary_stem(destination, prefix);
    for (int attempt = 0; attempt < 100; ++attempt)
    {
        path_ = destination.parent_path() / (stem + random_suffix());
        descriptor_ =
            ::open(path_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
        if (descriptor_ >= 0)
            break;
        if (errno != EEXIST)
            throw failure("Unable to create temporary file for", destination_, errno);
        descriptor_ = -1;
    }
    if (descriptor_ < 0)
        throw failure("Unable to create a unique temporary file for", destination_, EEXIST);

    struct stat info{};
    int status = 0;
    do
    {
        status = ::fstat(descriptor_, &info);
    } while (status != 0 && errno == EINTR);
    if (status != 0)
    {
        const int stat_error = errno;
        // fstat() on a new valid descriptor should not fail. If it does, use
        // the path status to make cleanup ownership-scoped as well.
        if (::lstat(path_.c_str(), &info) == 0)
        {
            device_ = info.st_dev;
            inode_ = info.st_ino;
            owned_ = true;
        }
        cleanup();
        (void)close();
        throw failure("Unable to inspect temporary file", path_, stat_error);
    }
    device_ = info.st_dev;
    inode_ = info.st_ino;
    owned_ = true;
}

PendingFile::~PendingFile()
{
    (void)close();
    cleanup();
}

int PendingFile::close() noexcept
{
    if (descriptor_ < 0)
        return 0;
    const int descriptor = descriptor_;
    descriptor_ = -1;
    return ::close(descriptor) == 0 ? 0 : errno;
}

bool PendingFile::owns_path() const noexcept
{
    struct stat current{};
    return owned_ && ::lstat(path_.c_str(), &current) == 0 && current.st_dev == device_ &&
           current.st_ino == inode_;
}

void PendingFile::cleanup() noexcept
{
    if (!owned_)
        return;
    owned_ = false;
    struct stat current{};
    if (::lstat(path_.c_str(), &current) == 0 && current.st_dev == device_ &&
        current.st_ino == inode_)
        (void)::unlink(path_.c_str());
}

void PendingFile::release_path()
{
    if (const int close_error = close(); close_error != 0)
        throw failure("Unable to close temporary file", path_, close_error);
    if (!owned_)
        return;
    struct stat current{};
    if (::lstat(path_.c_str(), &current) != 0)
    {
        const int stat_error = errno;
        if (stat_error == ENOENT)
        {
            owned_ = false;
            return;
        }
        throw failure("Unable to inspect temporary file", path_, stat_error);
    }
    if (current.st_dev != device_ || current.st_ino != inode_)
    {
        owned_ = false; // never clean up the replacement
        throw std::runtime_error("Temporary file was replaced before it could be released: " +
                                 path_.string());
    }
    if (::unlink(path_.c_str()) != 0)
        throw failure("Unable to remove temporary file", path_, errno);
    owned_ = false;
}

void PendingFile::adopt_path()
{
    if (owned_)
        throw std::logic_error("A pending file must release its path before adopting a new entry");
    if (const int close_error = close(); close_error != 0)
        throw failure("Unable to close temporary file", path_, close_error);
    struct stat current{};
    if (::lstat(path_.c_str(), &current) != 0)
        throw failure("Unable to inspect temporary file", path_, errno);
    device_ = current.st_dev;
    inode_ = current.st_ino;
    owned_ = true;
}

void PendingFile::commit()
{
    if (const int close_error = close(); close_error != 0)
        throw failure("Unable to close temporary file", path_, close_error);
    if (!owns_path())
        throw std::runtime_error("Temporary file was replaced before it could be moved to " +
                                 destination_.string() + ": " + path_.string());
    if (::rename(path_.c_str(), destination_.c_str()) != 0)
        throw failure("Unable to replace", destination_, errno);
    owned_ = false;
}
} // namespace alfs::runner
