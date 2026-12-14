// Workflow home view of the Commands tab: where the user is in fetch → check → plan → build,
// with one key to each step's command.

#include "alfs/parser/BookFetcher.hpp"
#include "alfs/tui/RunHistory.hpp"
#include "alfs/tui/Workflow.hpp"

#include <ftxui/dom/elements.hpp>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "BuildDashboard.hpp"
#include "CommandsPage.hpp"
#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{

using ftxui::Element;
using ftxui::Elements;
using ftxui::Event;

namespace
{
/// @brief Mark and color of a step state.
/// @param state State.
/// @return `✓` green, `!` yellow, `✗` red, `▶` cyan, or `·`.
/// @throws None.
Element state_mark(StepState state)
{
    using namespace ftxui;
    switch (state)
    {
    case StepState::Done:
        return text(" ✓ ") | color(Color::GreenLight) | bold;
    case StepState::Attention:
        return text(" ! ") | color(Color::YellowLight) | bold;
    case StepState::Failed:
        return text(" ✗ ") | color(Color::RedLight) | bold;
    case StepState::Running:
        return text(" ▶ ") | color(detail::kMcLightCyan) | bold;
    case StepState::Todo:
        break;
    }
    return text(" · ") | dim;
}
} // namespace

/// @brief Shows the workflow view with the step to do next selected.
/// @throws None.
void CommandsPage::open_home()
{
    show_home_ = true;
    show_history_ = false;
    home_loaded_ = false;
    home_cursor_.reset();
    form_focused_ = false;
}

/// @brief Reads the book checkouts and the run history the workflow view shows.
/// @throws None. Unreadable settings show every book as missing.
void CommandsPage::refresh_home()
{
    home_loaded_ = true;
    home_books_.clear();
    home_missing_books_.clear();
    history_ = load_run_history(run_history_directory(config_path_));
    std::string error;
    const core::DistroConfig config = file_config(error);
    try
    {
        for (const parser::BookRepoSpec &repo : parser::BookFetcher::default_repos(config))
        {
            home_books_.push_back(repo.name);
            if (repo.target_dir.empty() ||
                !std::filesystem::exists(std::filesystem::path(repo.target_dir) / ".git"))
            {
                home_missing_books_.push_back(repo.name);
            }
        }
    }
    catch (const std::exception &)
    {
        home_missing_books_ = home_books_;
    }
}

/// @brief Collects the workflow view's inputs.
/// @return Books, history, plan, and build state.
/// @throws None.
WorkflowInputs CommandsPage::workflow_inputs() const
{
    WorkflowInputs inputs;
    inputs.books = home_books_;
    inputs.missing_books = home_missing_books_;
    inputs.last_fetch = last_run_of(history_, "fetch");
    inputs.last_check = last_run_of(history_, "check");
    if (plan_freshness_)
    {
        inputs.plan = *plan_freshness_;
    }
    inputs.plan_dir = plan_freshness_dir_;
    const runner::BuildView &build = dashboard_->view();
    inputs.build = build.state;
    inputs.build_done = built_package_count(build);
    inputs.build_total = build.total;
    inputs.build_node = build.current_node;
    return inputs;
}

/// @brief Opens the form of a workflow step's command.
/// @param command Command name.
/// @param run True to run it with the form's values.
/// @throws None.
void CommandsPage::open_step(const std::string &command, bool run)
{
    const std::optional<std::size_t> index = find_form(command);
    if (!index)
    {
        return;
    }
    selected_command_ = *index;
    show_home_ = false;
    form_focused_ = !run;
    form_row_ = 0;
    form_first_ = 0;
    preflight_.reset();
    message_.clear();
    if (run)
    {
        request_run();
    }
}

/// @brief Handles keys in the workflow view.
/// @param event Key event.
/// @return True when consumed; other keys go to the list.
/// @throws None.
bool CommandsPage::handle_home_key(const Event &event)
{
    const std::vector<WorkflowStep> steps = workflow_steps(workflow_inputs());
    std::size_t cursor = home_cursor_.value_or(next_workflow_step(steps));
    if (event == Event::Escape || event == Event::Character('w'))
    {
        show_home_ = false;
        return true;
    }
    if (event == Event::ArrowUp || event == Event::Character('k'))
    {
        cursor -= cursor > 0 ? 1 : 0;
    }
    else if (event == Event::ArrowDown || event == Event::Character('j'))
    {
        cursor = std::min(cursor + 1, steps.size() - 1);
    }
    else if (event == Event::Return || event == Event::Character('r'))
    {
        open_step(steps[cursor].command, event == Event::Character('r'));
    }
    else if (event == Event::Character('a') &&
             workflow_inputs().build != runner::BuildRunState::None)
    {
        show_home_ = false;
        open_dashboard();
    }
    else
    {
        const auto jump = std::ranges::find_if(steps, [&event](const WorkflowStep &step)
                                               { return event == Event::Character(step.key); });
        if (jump == steps.end())
        {
            return false;
        }
        open_step(jump->command, false);
        return true;
    }
    home_cursor_ = cursor;
    return true;
}

/// @brief Renders the workflow view: one row per step, the selected step's details below.
/// @return Panel content.
/// @throws None.
Element CommandsPage::render_home() const
{
    using namespace ftxui;
    const std::vector<WorkflowStep> steps = workflow_steps(workflow_inputs());
    const std::size_t next = next_workflow_step(steps);
    const std::size_t cursor = std::min(home_cursor_.value_or(next), steps.size() - 1);
    Elements rows{hbox({text(" Workflow ") | bold | color(detail::kMcLightCyan),
                        text(" fetch → check → plan → build") | dim}),
                  text("")};
    for (std::size_t index = 0; index < steps.size(); ++index)
    {
        const WorkflowStep &step = steps[index];
        const Element row =
            hbox({state_mark(step.state),
                  text(std::string(1, step.key) + "  ") | color(detail::kMcLightCyan),
                  text(step.command) | bold | size(WIDTH, EQUAL, 7), text(step.summary) | flex,
                  text(index == next ? " next " : "      ") | dim});
        rows.push_back(index == cursor ? row | inverted : row);
    }
    rows.push_back(text(""));
    for (const std::string &line : steps[cursor].details)
    {
        rows.push_back(paragraph(" " + line) | dim);
    }
    return vbox(std::move(rows)) | flex;
}

} // namespace alfs::tui
