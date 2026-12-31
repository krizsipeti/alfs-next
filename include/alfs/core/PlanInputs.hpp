#pragma once

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/Config.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace alfs::core
{

/// @brief Hashes the configuration a plan is made from.
///
/// @details SHA-256 of `DistroConfig::to_toml()` with the `[image]` settings
/// reset to their defaults (they never change a plan), followed by the
/// content of `[books].custom_file` and of its lock (core::custom_lock_path()) when
/// those files exist.
///
/// @param config Configuration `plan` reads.
/// @return Lowercase hexadecimal SHA-256 digest.
/// @throws std::runtime_error If the configuration cannot be serialized, or the
///         custom file or its lock exists but cannot be read.
[[nodiscard]] std::string plan_config_hash(const DistroConfig &config);

/// @brief Hashes the custom packages file and its lock alone.
///
/// @details SHA-256 of the same custom part `plan_config_hash()` appends, so the
/// plan freshness check can tell a change in the custom packages from one in
/// `distro.toml` (core::BuildPlan::custom_hash).
///
/// @param config Configuration whose `[books].custom_file` is hashed.
/// @return Lowercase hexadecimal SHA-256 digest; the digest of empty text without
///         a custom file. A missing custom file contributes only its header line,
///         exactly as in `plan_config_hash()` before the separate hashes existed.
/// @throws std::runtime_error If the custom file or its lock exists but cannot be
///         read, or OpenSSL cannot calculate the digest.
[[nodiscard]] std::string plan_custom_hash(const DistroConfig &config);

/// @brief Hashes the plan configuration without the custom packages.
///
/// @details SHA-256 of the same text `plan_config_hash()` hashes with the
/// `[books].custom_file` setting cleared, so the plan freshness check can tell a
/// change in `distro.toml` (and its overlay and kernel inputs) from one in the
/// custom packages (core::BuildPlan::distro_hash).
///
/// @param config Configuration `plan` reads.
/// @return Lowercase hexadecimal SHA-256 digest.
/// @throws std::runtime_error If the configuration cannot be serialized.
[[nodiscard]] std::string plan_distro_hash(const DistroConfig &config);

/// @brief Finds a rules file: as given, else among the rules shipped with alfs-next.
///
/// @details A relative path missing under the working directory (the menu runs
/// commands in the project directory, which has no `rules/`) is looked up next
/// to the executable (`<bin>/../<path>`, the build tree inside the source tree,
/// and `<bin>/../share/alfs-next/<path>`), in the installed data directory, and,
/// only for a program run from the CMake build tree it was built in (and when
/// `ALFS_SOURCE_TREE_RULES` is on), in the source tree alfs-next was built from.
/// An installed program never reads the source tree.
///
/// @param path Rules file as given, such as `rules/cycle_breakers.toml`.
/// @return Absolute path of the first existing candidate, or @p path when none exists.
/// @throws None.
[[nodiscard]] std::string locate_rules_file(const std::string &path);

/// @brief Finds a directory of shipped rules, such as `rules/cpu_presets`, in the places
///        locate_rules_file() looks for a file.
///
/// @param path Directory as given.
/// @return Absolute path of the first candidate that is a directory, or @p path when none is.
/// @throws None.
[[nodiscard]] std::string locate_rules_directory(const std::string &path);

/// @brief Finds a rules file that must exist, such as the cycle-breaker rules.
///
/// @details A plan made without its rules silently lacks the pass-1 nodes and
/// book corrections, so `plan` and `add` stop instead.
///
/// @param path Rules file as given.
/// @return Absolute path from locate_rules_file().
/// @throws std::runtime_error If no candidate exists.
[[nodiscard]] std::string require_rules_file(const std::string &path);

/// @brief Hashes the rule files a plan is resolved with.
/// @param rule_files Paths in a fixed order; a missing file counts as empty.
/// @return Lowercase hexadecimal SHA-256 digest of every path and its content.
/// @throws None.
[[nodiscard]] std::string plan_rules_hash(const std::vector<std::filesystem::path> &rule_files);

/// @brief Whether a build plan still matches its inputs.
enum class PlanState : std::uint8_t
{
    /// @brief No plan directory.
    Missing,
    /// @brief The plan cannot be read.
    Unreadable,
    /// @brief An older plan without input hashes; freshness is unknown.
    Untracked,
    /// @brief The configuration, book revisions, and rules are the ones the plan was made from.
    Fresh,
    /// @brief At least one input changed; see `PlanFreshness::reasons`.
    Stale
};

/// @brief Freshness and totals of a build plan.
struct PlanFreshness
{
    /// @brief Freshness state.
    PlanState state = PlanState::Missing;
    /// @brief Why the plan is stale or unreadable, one entry per changed input.
    std::vector<std::string> reasons;
    /// @brief Nodes in execution order.
    std::size_t node_count = 0;
    /// @brief Estimated SBU of the whole plan.
    double estimated_sbu = 0.0;
    /// @brief Estimated disk space in megabytes.
    double estimated_disk_mb = 0.0;
    /// @brief Warnings recorded by `plan`.
    std::vector<std::string> warnings;
};

/// @brief Compares a saved plan with the current inputs.
///
/// @param plan_dir Build-plan directory.
/// @param config Configuration `plan` would read now.
/// @param book_revisions Current commit of every book checkout, keyed like
///        `BuildPlan::book_revisions` (`lfs`, `blfs`, ...).
/// @return State, reasons, and totals.
/// @throws None. A plan that cannot be read is reported as `Unreadable`.
[[nodiscard]] PlanFreshness
check_plan_freshness(const std::filesystem::path &plan_dir, const DistroConfig &config,
                     const std::map<std::string, std::string> &book_revisions);

/// @brief Describes a freshness state in one word.
/// @param state State.
/// @return `missing`, `unreadable`, `unknown`, `fresh`, or `stale`.
/// @throws None.
[[nodiscard]] std::string plan_state_name(PlanState state);

} // namespace alfs::core
