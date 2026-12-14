#pragma once

#include "alfs/core/PlanInputs.hpp"
#include "alfs/runner/BuildMonitor.hpp"
#include "alfs/tui/RunHistory.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

/// @file
/// @brief The fetch → check → plan → build overview of the Commands tab (FTXUI-free).

namespace alfs::tui
{

/// @brief How far one workflow step is.
enum class StepState : std::uint8_t
{
    /// @brief Not done yet.
    Todo,
    /// @brief Done.
    Done,
    /// @brief Done once, but out of date or half finished.
    Attention,
    /// @brief The last attempt failed.
    Failed,
    /// @brief Running now.
    Running
};

/// @brief Everything the overview is computed from.
struct WorkflowInputs
{
    /// @brief Configured books, by name.
    std::vector<std::string> books;
    /// @brief Configured books without a checkout.
    std::vector<std::string> missing_books;
    /// @brief Newest `fetch` and `check` runs of the run history.
    std::optional<RunRecord> last_fetch;
    std::optional<RunRecord> last_check;
    /// @brief Saved plan and its directory.
    core::PlanFreshness plan;
    std::string plan_dir;
    /// @brief Build of `logs/events.jsonl`.
    runner::BuildRunState build = runner::BuildRunState::None;
    std::size_t build_done = 0;
    std::size_t build_total = 0;
    std::string build_node;
};

/// @brief One step of the overview.
struct WorkflowStep
{
    /// @brief Command the step runs (`fetch`, `check`, `plan`, `build`).
    std::string command;
    /// @brief Key that opens its form.
    char key = 0;
    StepState state = StepState::Todo;
    /// @brief One-line state.
    std::string summary;
    /// @brief Further lines for the selected step.
    std::vector<std::string> details;
};

/// @brief Computes the four steps.
/// @param inputs State of the books, history, plan, and build.
/// @return fetch, check, plan, and build, in that order.
/// @throws None.
[[nodiscard]] std::vector<WorkflowStep> workflow_steps(const WorkflowInputs &inputs);

/// @brief Finds the step to do next: the first one that is not done.
/// @param steps Steps from `workflow_steps`.
/// @return Its index; the last step when every step is done.
/// @throws None.
[[nodiscard]] std::size_t next_workflow_step(const std::vector<WorkflowStep> &steps);

/// @brief Counts the packages a build has built or skipped (a failed or stopped one is not).
/// @param build Build view.
/// @return Packages done.
/// @throws None.
[[nodiscard]] std::size_t built_package_count(const runner::BuildView &build);

/// @brief Picks the newest run of a command.
/// @param history Runs, newest first.
/// @param command Command name.
/// @return The run, or nothing.
/// @throws None.
[[nodiscard]] std::optional<RunRecord> last_run_of(const std::vector<RunRecord> &history,
                                                   const std::string &command);

} // namespace alfs::tui
