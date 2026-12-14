#include "alfs/tui/Workflow.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace alfs::tui
{

namespace
{
/// @brief Joins names with commas.
/// @param names Names.
/// @return `a, b, c`.
/// @throws None.
std::string join_names(const std::vector<std::string> &names)
{
    std::string text;
    for (const std::string &name : names)
    {
        text += (text.empty() ? "" : ", ") + name;
    }
    return text;
}

/// @brief Starts a step in the Todo state.
/// @param command Command name.
/// @param key Key that opens its form.
/// @return The step.
/// @throws None.
WorkflowStep make_step(std::string command, char key)
{
    WorkflowStep step;
    step.command = std::move(command);
    step.key = key;
    return step;
}

/// @brief Describes the book checkouts.
/// @param inputs Inputs.
/// @return The fetch step.
/// @throws None.
WorkflowStep fetch_step(const WorkflowInputs &inputs)
{
    WorkflowStep step = make_step("fetch", 'f');
    const std::size_t present = inputs.books.size() - inputs.missing_books.size();
    if (inputs.books.empty() || present == 0)
    {
        step.summary = "no book checkouts yet";
    }
    else if (!inputs.missing_books.empty())
    {
        step.state = StepState::Attention;
        step.summary = "missing: " + join_names(inputs.missing_books);
    }
    else
    {
        step.state = StepState::Done;
        step.summary = std::to_string(present) + " of " + std::to_string(inputs.books.size()) +
                       " books checked out";
    }
    step.details.push_back("Books: " +
                           (inputs.books.empty() ? "none configured" : join_names(inputs.books)));
    if (inputs.last_fetch)
    {
        step.details.push_back(
            "Last fetch from the menu: " + format_run_time(inputs.last_fetch->started_ms) + ", " +
            inputs.last_fetch->status);
    }
    return step;
}

/// @brief Describes the last `check` run of the history.
/// @param inputs Inputs.
/// @return The check step.
/// @throws None.
WorkflowStep check_step(const WorkflowInputs &inputs)
{
    WorkflowStep step = make_step("check", 'c');
    if (!inputs.last_check)
    {
        step.summary = "not run from the menu yet";
        return step;
    }
    const RunRecord &check = *inputs.last_check;
    const std::string when = format_run_time(check.started_ms);
    if (check.exit_code != 0)
    {
        step.state = StepState::Failed;
        step.summary = check.status + " on " + when;
    }
    else if (inputs.last_fetch && inputs.last_fetch->started_ms > check.started_ms)
    {
        step.state = StepState::Attention;
        step.summary = "books fetched since the last check (" + when + ")";
    }
    else
    {
        step.state = StepState::Done;
        step.summary = "passed on " + when;
    }
    step.details.push_back("$ " + check.command_line);
    return step;
}

/// @brief Describes the saved plan.
/// @param inputs Inputs.
/// @return The plan step.
/// @throws None.
WorkflowStep plan_step(const WorkflowInputs &inputs)
{
    WorkflowStep step = make_step("plan", 'p');
    const core::PlanFreshness &plan = inputs.plan;
    const std::string reason = plan.reasons.empty() ? std::string{} : ": " + plan.reasons.front();
    switch (plan.state)
    {
    case core::PlanState::Missing:
        step.summary = "no saved plan in " + inputs.plan_dir;
        break;
    case core::PlanState::Fresh:
        step.state = StepState::Done;
        step.summary = "fresh, " + std::to_string(plan.node_count) + " packages";
        break;
    case core::PlanState::Stale:
        step.state = StepState::Attention;
        step.summary = "stale" + reason;
        break;
    case core::PlanState::Unreadable:
        step.state = StepState::Failed;
        step.summary = "unreadable" + reason;
        break;
    case core::PlanState::Untracked:
        step.state = StepState::Attention;
        step.summary = "saved without its inputs; plan again to track them";
        break;
    }
    step.details.push_back("Plan directory: " + inputs.plan_dir);
    for (std::size_t index = 1; index < plan.reasons.size() && index < 4; ++index)
    {
        step.details.push_back("Also: " + plan.reasons[index]);
    }
    if (!plan.warnings.empty())
    {
        step.details.push_back(std::to_string(plan.warnings.size()) + " plan warning(s)");
    }
    return step;
}

/// @brief Describes the build of `logs/events.jsonl`.
/// @param inputs Inputs.
/// @return The build step.
/// @throws None.
WorkflowStep build_step(const WorkflowInputs &inputs)
{
    WorkflowStep step = make_step("build", 'b');
    const std::string progress =
        std::to_string(inputs.build_done) + "/" + std::to_string(inputs.build_total);
    const std::string at = inputs.build_node.empty() ? "" : " at " + inputs.build_node;
    switch (inputs.build)
    {
    case runner::BuildRunState::None:
        step.summary = "not built yet";
        break;
    case runner::BuildRunState::Running:
        step.state = StepState::Running;
        step.summary = "running, " + progress + at;
        break;
    case runner::BuildRunState::Succeeded:
        step.state = StepState::Done;
        step.summary = "built, " + progress + " packages";
        break;
    case runner::BuildRunState::Stopped:
        step.state = StepState::Attention;
        step.summary = "stopped" + at + ", " + progress + "; --resume continues";
        break;
    case runner::BuildRunState::Failed:
        step.state = StepState::Failed;
        step.summary = "failed" + at + ", " + progress;
        break;
    case runner::BuildRunState::Interrupted:
        step.state = StepState::Failed;
        step.summary = "interrupted" + at + ", " + progress + "; --resume continues";
        break;
    }
    if (inputs.build != runner::BuildRunState::None)
    {
        step.details.emplace_back("a opens the build dashboard");
    }
    return step;
}
} // namespace

std::vector<WorkflowStep> workflow_steps(const WorkflowInputs &inputs)
{
    return {fetch_step(inputs), check_step(inputs), plan_step(inputs), build_step(inputs)};
}

std::size_t next_workflow_step(const std::vector<WorkflowStep> &steps)
{
    const auto next = std::ranges::find_if(steps, [](const WorkflowStep &step)
                                           { return step.state != StepState::Done; });
    if (steps.empty())
    {
        return 0;
    }
    return next == steps.end() ? steps.size() - 1 : static_cast<std::size_t>(next - steps.begin());
}

std::size_t built_package_count(const runner::BuildView &build)
{
    return static_cast<std::size_t>(
        std::ranges::count_if(build.packages,
                              [](const runner::MonitoredPackage &package)
                              {
                                  return package.status == runner::PackageRunStatus::Done ||
                                         package.status == runner::PackageRunStatus::Skipped;
                              }));
}

std::optional<RunRecord> last_run_of(const std::vector<RunRecord> &history,
                                     const std::string &command)
{
    const auto found = std::ranges::find(history, command, &RunRecord::command);
    if (found == history.end())
    {
        return std::nullopt;
    }
    return *found;
}

} // namespace alfs::tui
