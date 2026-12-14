#include "alfs/tui/Workflow.hpp"

#include <cstdint>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
/// @brief Throws a readable error when a test condition fails.
/// @param condition Condition being checked.
/// @param message Error description.
/// @throws std::runtime_error If the condition is false.
void require(bool condition, const std::string &message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

/// @brief Builds a history record.
/// @param command Command name.
/// @param started Start time (ms).
/// @param exit_code Exit code.
/// @return The record.
/// @throws None.
alfs::tui::RunRecord run(const std::string &command, std::int64_t started, int exit_code)
{
    alfs::tui::RunRecord record;
    record.command = command;
    record.command_line = "alfs-builder " + command;
    record.started_ms = started;
    record.finished_ms = started + 10;
    record.exit_code = exit_code;
    record.status = exit_code == 0 ? "ok" : "failed (exit 1)";
    return record;
}

/// @brief Checks a fresh project: nothing done, fetch first.
/// @throws std::runtime_error If a state is wrong.
void test_empty_project()
{
    alfs::tui::WorkflowInputs inputs;
    inputs.books = {"LFS", "BLFS"};
    inputs.missing_books = inputs.books;
    inputs.plan_dir = "build-plan";
    const std::vector<alfs::tui::WorkflowStep> steps = alfs::tui::workflow_steps(inputs);
    require(steps.size() == 4 && steps[0].command == "fetch" && steps[3].command == "build",
            "four steps in order");
    for (const alfs::tui::WorkflowStep &step : steps)
    {
        require(step.state == alfs::tui::StepState::Todo, step.command + " is to do");
    }
    require(steps[2].summary == "no saved plan in build-plan", "missing plan");
    require(alfs::tui::next_workflow_step(steps) == 0, "fetch comes first");
    inputs.missing_books = {"BLFS"};
    require(alfs::tui::workflow_steps(inputs)[0].state == alfs::tui::StepState::Attention &&
                alfs::tui::workflow_steps(inputs)[0].summary == "missing: BLFS",
            "a missing book");
}

/// @brief Checks the history, plan, and build states, and the next step.
/// @throws std::runtime_error If a state is wrong.
void test_progress()
{
    alfs::tui::WorkflowInputs inputs;
    inputs.books = {"LFS"};
    const std::vector<alfs::tui::RunRecord> history = {run("check", 300, 0), run("fetch", 200, 0),
                                                       run("check", 100, 1)};
    inputs.last_fetch = alfs::tui::last_run_of(history, "fetch");
    inputs.last_check = alfs::tui::last_run_of(history, "check");
    require(inputs.last_check && inputs.last_check->started_ms == 300 &&
                !alfs::tui::last_run_of(history, "plan"),
            "the newest run of a command");
    inputs.plan.state = alfs::core::PlanState::Stale;
    inputs.plan.reasons = {"book lfs changed", "distro.toml changed"};
    std::vector<alfs::tui::WorkflowStep> steps = alfs::tui::workflow_steps(inputs);
    require(steps[0].state == alfs::tui::StepState::Done && steps[0].summary.starts_with("1 of 1"),
            "books present");
    require(steps[1].state == alfs::tui::StepState::Done, "the newest check passed");
    require(steps[2].state == alfs::tui::StepState::Attention &&
                steps[2].summary == "stale: book lfs changed" &&
                steps[2].details.at(1) == "Also: distro.toml changed",
            "a stale plan with its reasons");
    require(alfs::tui::next_workflow_step(steps) == 2, "plan comes next");

    inputs.last_fetch = run("fetch", 400, 0);
    require(alfs::tui::workflow_steps(inputs)[1].state == alfs::tui::StepState::Attention,
            "a fetch after the check makes it out of date");
    inputs.last_check = run("check", 500, 1);
    require(alfs::tui::workflow_steps(inputs)[1].state == alfs::tui::StepState::Failed,
            "a failed check");

    inputs.last_check = run("check", 500, 0);
    inputs.plan.state = alfs::core::PlanState::Fresh;
    inputs.plan.node_count = 42;
    inputs.build = alfs::runner::BuildRunState::Running;
    inputs.build_done = 3;
    inputs.build_total = 42;
    inputs.build_node = "lfs:gcc";
    steps = alfs::tui::workflow_steps(inputs);
    require(steps[2].summary == "fresh, 42 packages", "a fresh plan");
    require(steps[3].state == alfs::tui::StepState::Running &&
                steps[3].summary == "running, 3/42 at lfs:gcc",
            "a running build");
    require(alfs::tui::next_workflow_step(steps) == 3, "the running build is the current step");
    inputs.build = alfs::runner::BuildRunState::Succeeded;
    steps = alfs::tui::workflow_steps(inputs);
    require(steps[3].state == alfs::tui::StepState::Done, "a finished build");
    require(alfs::tui::next_workflow_step(steps) == 3, "everything done points at build");
    alfs::runner::BuildView view;
    view.packages.resize(4);
    view.packages[0].status = alfs::runner::PackageRunStatus::Done;
    view.packages[1].status = alfs::runner::PackageRunStatus::Skipped;
    view.packages[2].status = alfs::runner::PackageRunStatus::Failed;
    require(alfs::tui::built_package_count(view) == 2, "built and skipped packages count");
    inputs.build = alfs::runner::BuildRunState::Interrupted;
    require(alfs::tui::workflow_steps(inputs)[3].state == alfs::tui::StepState::Failed,
            "an interrupted build");
}
} // namespace

/// @brief Runs the workflow view tests.
/// @return Zero on success, one on failure.
int main()
{
    try
    {
        test_empty_project();
        test_progress();
    }
    catch (const std::exception &error)
    {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    std::cout << "Workflow tests passed\n";
    return 0;
}
