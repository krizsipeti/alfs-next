#pragma once

#include "alfs/core/KernelVersion.hpp"
#include "alfs/runner/HttpDownload.hpp"

#include <functional>
#include <string>
#include <string_view>

namespace alfs::runner
{

/// @brief Downloads a small text file (releases.json, sha256sums.asc).
/// @details Returns the body; throws when the transfer fails.
using TextFetcher = std::function<std::string(const std::string &url)>;

/// @brief Reports the size of a remote file in bytes, or -1 when unknown.
using SizeProbe = std::function<long long(const std::string &url)>;

/// @brief Resolves a `[system].kernel_version` request against kernel.org.
/// @details `latest`/`latest-lts` read releases.json; every request reads the
/// `sha256sums.asc` of its major series for the tarball's SHA-256.
/// @param request `latest`, `latest-lts`, or `X.Y[.Z]`.
/// @param fetch_text Fetches releases.json and sha256sums.asc.
/// @param size_of Optional size probe of the tarball.
/// @return The lock entry, stamped with the current UTC time.
/// @throws std::runtime_error If a file cannot be fetched or does not list the version.
[[nodiscard]] core::KernelLock resolve_kernel_lock(std::string_view request,
                                                   const TextFetcher &fetch_text,
                                                   const SizeProbe &size_of = {});

/// @brief Returns a TextFetcher that downloads with libcurl through a temporary file.
/// @param connect_timeout_seconds Connection timeout.
/// @param retries Extra attempts after transient failures.
/// @param github_api_base Base URL of the GitHub API whose requests carry the token
///        (github_authorization()); kDefaultGithubApiBase by default.
/// @return The fetcher.
/// @throws None.
[[nodiscard]] TextFetcher
http_text_fetcher(long connect_timeout_seconds, int retries,
                  const std::string &github_api_base = std::string(kDefaultGithubApiBase));

} // namespace alfs::runner
