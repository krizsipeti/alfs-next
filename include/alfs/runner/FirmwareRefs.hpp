#pragma once

#include "alfs/core/FirmwareSettings.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{
/// @brief Upstream repository kernel firmware comes from.
enum class FirmwareRepo : std::uint8_t
{
    /// @brief linux-firmware (kernel.org, mirrored on GitLab); tags are `YYYYMMDD`.
    LinuxFirmware,
    /// @brief Intel's microcode repository (GitHub); tags are `microcode-YYYYMMDD`.
    IntelMicrocode
};

/// @brief One branch or tag of a firmware repository, as `git ls-remote` reports it.
struct FirmwareRef
{
    /// @brief Branch or tag name without `refs/heads/` or `refs/tags/`.
    std::string name;
    /// @brief Commit it points at (a tag is peeled to its commit).
    std::string commit;
    /// @brief True for a tag, false for a branch.
    bool tag = false;

    /// @brief Compares every field.
    bool operator==(const FirmwareRef &) const = default;
};

/// @brief Lists the refs of a firmware repository; injectable for tests.
using FirmwareRefLister = std::function<std::vector<FirmwareRef>(FirmwareRepo)>;

/// @brief Returns the Git URL of a firmware repository.
/// @param repo Repository.
/// @return URL that `git ls-remote` reads.
/// @throws None.
[[nodiscard]] std::string_view firmware_repo_url(FirmwareRepo repo);

/// @brief Returns a short name of a firmware repository for messages.
/// @param repo Repository.
/// @return `linux-firmware` or `Intel microcode`.
/// @throws None.
[[nodiscard]] std::string_view firmware_repo_name(FirmwareRepo repo);

/// @brief Tells whether a tag is a release of a repository.
/// @details linux-firmware releases are `YYYYMMDD`, Intel's `microcode-YYYYMMDD`.
/// @param repo Repository.
/// @param name Tag name.
/// @return True for a release tag.
/// @throws None.
[[nodiscard]] bool is_firmware_release(FirmwareRepo repo, std::string_view name);

/// @brief Parses `git ls-remote --heads --tags` output.
/// @details A peeled `^{}` line replaces the tag object with its commit; other refs are skipped.
/// @param output Command output, one `<hash>\t<ref>` per line.
/// @return Branches and tags in output order, each once.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<FirmwareRef> parse_firmware_refs(std::string_view output);

/// @brief Lists the branches and tags of a firmware repository with `git ls-remote`.
/// @details Git runs without a terminal or prompts and is stopped after a minute.
/// @param repo Repository.
/// @return Branches and tags.
/// @throws std::runtime_error If Git cannot run or the repository cannot be read.
[[nodiscard]] std::vector<FirmwareRef> list_firmware_refs(FirmwareRepo repo);

/// @brief Returns the release tags of a repository, newest first.
/// @param repo Repository.
/// @param refs Refs from list_firmware_refs().
/// @return Release tags sorted by date, newest first.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<FirmwareRef> firmware_releases(FirmwareRepo repo,
                                                         const std::vector<FirmwareRef> &refs);

/// @brief Resolves a configured firmware revision against the upstream refs.
/// @details An empty value is the newest release tag, a tag stays itself, a
/// branch becomes its commit (so its files are cached and checked per
/// commit), and a full 40-digit commit hash stays itself.
/// @param repo Repository.
/// @param configured Configured revision; empty for the newest release.
/// @param refs Refs from list_firmware_refs().
/// @return Tag name or commit hash used for the download.
/// @throws std::runtime_error If no release exists or the revision is not in the repository.
[[nodiscard]] std::string resolve_firmware_revision(FirmwareRepo repo, std::string_view configured,
                                                    const std::vector<FirmwareRef> &refs);

/// @brief Replaces the revisions of `[firmware]` with the tags or commits a build downloads.
/// @details Only the repositories in @p repos are looked up. When the refs
/// cannot be read (offline), a configured revision is used as written, and
/// the newest release is the newest release directory already in
/// `<source_cache_dir>/firmware/`, or else the built-in fallback release; a
/// warning says so.
/// @param firmware Configured settings.
/// @param repos Repositories the kernel configuration needs files from.
/// @param source_cache_dir Firmware cache root (may be empty).
/// @param lister Ref lister; list_firmware_refs() when empty.
/// @param offline When true (`--offline`), never contact the lister: a
/// configured revision is used as written and an empty one resolves from the
/// cache or the built-in fallback, exactly as a failed listing would.
/// @return Settings with concrete revisions for @p repos.
/// @throws std::runtime_error If a revision is not in the repository.
[[nodiscard]] core::FirmwareSettings
resolve_firmware_settings(const core::FirmwareSettings &firmware,
                          const std::vector<FirmwareRepo> &repos,
                          const std::filesystem::path &source_cache_dir,
                          const FirmwareRefLister &lister = {}, bool offline = false);
} // namespace alfs::runner
