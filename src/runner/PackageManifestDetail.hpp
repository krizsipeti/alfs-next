#pragma once

/// @file
/// @brief Internal declarations shared by the PackageManifest*.cpp files; not installed.

#include <filesystem>
#include <string>

namespace alfs::runner::detail
{
/// @brief Computes the lowercase hexadecimal SHA-256 digest from an open descriptor.
///
/// @param fd Readable descriptor positioned at the beginning of the file.
/// @return Lowercase hexadecimal SHA-256 digest.
/// @throws std::runtime_error If reading or hashing fails.
std::string compute_fd_sha256(int fd);

/// @brief Returns true if `candidate` equals `excluded` or is inside it.
///
/// @param candidate Path being inspected.
/// @param excluded Directory prefix to exclude.
/// @return True when `candidate` matches or is a descendant of `excluded`.
/// @throws None.
bool is_same_or_under(const std::filesystem::path &candidate,
                      const std::filesystem::path &excluded);
} // namespace alfs::runner::detail
