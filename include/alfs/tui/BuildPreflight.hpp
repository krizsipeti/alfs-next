#pragma once

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/PlanInputs.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <sys/types.h>

namespace alfs::tui
{

/// @brief Outcome of one pre-flight check of `build`.
enum class CheckLevel : std::uint8_t
{
    /// @brief Nothing to do.
    Ok,
    /// @brief Still being checked (the doctor run).
    Pending,
    /// @brief Start is allowed after an explicit confirmation.
    Warning,
    /// @brief Start is disabled until the problem is fixed.
    Blocking
};

/// @brief One line of the pre-flight list.
struct PreflightCheck
{
    /// @brief Short name (`Build plan`, `Disk space`, ...).
    std::string label;
    CheckLevel level = CheckLevel::Ok;
    /// @brief What was found.
    std::string detail;
    /// @brief What to do first; empty when nothing is needed.
    std::string fix;
};

/// @brief Result of the `doctor` run the pre-flight starts.
struct DoctorResult
{
    /// @brief Whether `doctor` has finished.
    bool finished = false;
    /// @brief Checks reported as failed and as warnings.
    std::size_t failed = 0;
    std::size_t warnings = 0;
    /// @brief Labels of the failed checks, for the message.
    std::vector<std::string> failed_labels;
};

/// @brief What the pre-flight looked at.
struct PreflightInputs
{
    /// @brief Freshness of the plan the form names.
    core::PlanFreshness plan;
    /// @brief `target_arch` of that plan; empty when it cannot be read.
    std::string target_arch;
    /// @brief Free bytes where the rootfs lives, when known.
    std::optional<std::uintmax_t> free_bytes;
    /// @brief Installed size still to come (MiB): the estimate of the packages not completed.
    double needed_mb = 0.0;
    /// @brief Source files of the plan and how many are not downloaded yet.
    std::size_t sources_total = 0;
    std::size_t sources_missing = 0;
    /// @brief Process holding the rootfs lock or a running followed build, when any.
    std::optional<pid_t> running_pid;
    /// @brief `doctor` result.
    DoctorResult doctor;
    /// @brief Why the plan may not be built without a root password
    ///        (`core::missing_root_password`); empty when the build may start.
    std::string root_password_problem;
    /// @brief The form asks for `--dry-run` (nothing is built, so only the plan matters).
    bool dry_run = false;
    /// @brief The form asks for `--skip-tool-check`.
    bool skip_tool_check = false;
};

/// @brief Evaluates the pre-flight checks of `build`.
///
/// @details Blocking: a missing or unreadable plan, another build on the
/// rootfs, a base-system plan without a root password, and host tools that
/// `doctor` reports as failed (unless the tool check is skipped). Warnings: a
/// stale or untracked plan, less free space than the remaining estimate,
/// sources that still have to be downloaded, and `doctor` warnings. A dry run
/// only needs a readable plan; a missing root password is then a warning.
///
/// @param inputs Findings.
/// @return Checks in display order: plan, other build, root password, host tools, disk
///         space, sources.
/// @throws None.
[[nodiscard]] std::vector<PreflightCheck> evaluate_preflight(const PreflightInputs &inputs);

/// @brief Builds the arguments of the `doctor` run the pre-flight starts for a plan.
///
/// @details `build` runs the `ia32` host checks for a plan whose chroot steps run 32-bit
/// x86 programs (`runner::target_abi_for_arch` gives `TargetAbi::Ia32`), so for such a
/// plan the `ia32` feature joins doctor's default features; any other plan, or an
/// unreadable one, gets the plain `doctor` run.
///
/// @param target_arch `target_arch` of the plan the form names; empty when unknown.
/// @return Arguments after the global options: `doctor` and its `--feature` options.
/// @throws std::bad_alloc If the arguments cannot be allocated.
[[nodiscard]] std::vector<std::string> preflight_doctor_arguments(std::string_view target_arch);

/// @brief Returns the first blocking check.
/// @param checks Evaluated checks.
/// @return Blocking check, or nothing.
/// @throws None.
[[nodiscard]] std::optional<PreflightCheck>
first_blocking_check(const std::vector<PreflightCheck> &checks);

/// @brief Counts the warnings.
/// @param checks Evaluated checks.
/// @return Checks at `Warning` level.
/// @throws None.
[[nodiscard]] std::size_t warning_count(const std::vector<PreflightCheck> &checks);

/// @brief Counts the plan's source files that are in none of the directories.
/// @param plan Build plan.
/// @param directories Sources directory and caches; missing directories are skipped.
/// @return Total distinct file names and how many are missing.
/// @throws None.
[[nodiscard]] std::pair<std::size_t, std::size_t>
count_missing_sources(const core::BuildPlan &plan,
                      const std::vector<std::filesystem::path> &directories);

/// @brief Sums the estimated installed size of the packages a run still has to build.
/// @param plan Build plan.
/// @param checkpoint_packages `packages` object of `logs/build-state.json` (may be null).
/// @return MiB of the packages that are not `completed`.
/// @throws None.
[[nodiscard]] double remaining_disk_mb(const core::BuildPlan &plan,
                                       const nlohmann::json &checkpoint_packages);

/// @brief Finds the free space of the filesystem that holds (or will hold) a path.
/// @param path Path; its nearest existing parent is measured.
/// @return Bytes available to unprivileged users, or nothing.
/// @throws None.
[[nodiscard]] std::optional<std::uintmax_t> free_space_for(const std::filesystem::path &path);

/// @brief One entry of the `--break-at` picker.
struct PlanNodeChoice
{
    /// @brief Plan node ID.
    std::string id;
    /// @brief Package title.
    std::string name;
};

/// @brief Filters plan nodes by a query.
/// @param nodes Nodes in plan order.
/// @param query Case-insensitive text matched against the ID and the title; empty keeps all.
/// @return Matching nodes in plan order.
/// @throws None.
[[nodiscard]] std::vector<PlanNodeChoice>
filter_plan_nodes(const std::vector<PlanNodeChoice> &nodes, const std::string &query);

/// @brief Builds the argument vector that resumes a build.
///
/// @details Removes `--events` (and its value) and `--break-at` (and its value), and adds
/// `--resume` after the `build` subcommand unless it is there.
///
/// @param argv Argument vector of the earlier build (from its `started` event).
/// @return Arguments after the program name; empty when @p argv has no `build` subcommand.
/// @throws None.
[[nodiscard]] std::vector<std::string> resume_arguments(const std::vector<std::string> &argv);

} // namespace alfs::tui
