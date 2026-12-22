// The `build` parts of the Commands tab: pre-flight, dashboard, and the --break-at picker.
#include "alfs/core/Accounts.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/JsonValues.hpp"
#include "alfs/core/Subprocess.hpp"
#include "alfs/runner/BuildControl.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "BuildDashboard.hpp"
#include "CommandsPage.hpp"

namespace alfs::tui
{
using ftxui::Event;

namespace
{
/// @brief Descriptor on which `doctor` writes its events for the pre-flight.
constexpr int kDoctorEventsFd = 3;

/// @brief Reads the `packages` object of a build checkpoint.
/// @param path `logs/build-state.json`.
/// @return Packages, or null when the file is missing or invalid.
/// @throws None.
nlohmann::json checkpoint_packages(const std::filesystem::path &path)
{
    std::ifstream input(path);
    if (!input)
    {
        return nullptr;
    }
    const nlohmann::json state = nlohmann::json::parse(input, nullptr, false);
    return state.is_object() ? state.value("packages", nlohmann::json(nullptr)) : nullptr;
}
/// @brief Finds the package after a node in a followed build.
/// @param build Followed build.
/// @param node_id Node ID.
/// @return Next node ID, or nothing for the last (or an unknown) node.
/// @throws None.
std::optional<std::string> node_after(const runner::BuildView &build, const std::string &node_id)
{
    const auto found = std::ranges::find(build.packages, node_id, &runner::MonitoredPackage::id);
    if (found == build.packages.end() || found + 1 == build.packages.end())
    {
        return std::nullopt;
    }
    return (found + 1)->id;
}
} // namespace

std::optional<std::size_t> CommandsPage::find_form(const std::string &name) const
{
    const auto found = std::ranges::find_if(forms_, [&name](const CommandForm &entry)
                                            { return entry.spec().name == name; });
    if (found == forms_.end())
    {
        return std::nullopt;
    }
    return static_cast<std::size_t>(found - forms_.begin());
}

std::optional<std::size_t> CommandsPage::option_index(const std::string &name) const
{
    const auto &options = form().spec().options;
    const auto found = std::ranges::find(options, name, &core::OptionSpec::name);
    if (found == options.end())
    {
        return std::nullopt;
    }
    return static_cast<std::size_t>(found - options.begin());
}

bool CommandsPage::build_selected() const
{
    return form().spec().name == "build";
}

/// @brief Collects what the pre-flight checks look at for the `build` form's options.
/// @return Inputs of `evaluate_preflight`.
/// @throws None.
PreflightInputs CommandsPage::gather_preflight() const
{
    const auto value = [this](const std::string &name)
    {
        const std::optional<std::size_t> index = option_index(name);
        return index ? form().value(*index) : std::string{};
    };
    PreflightInputs inputs;
    const std::filesystem::path rootfs = value("rootfs");
    inputs.plan = check_plan_at(value("plan"));
    inputs.dry_run = value("dry-run") == "true";
    inputs.skip_tool_check = value("skip-tool-check") == "true";
    inputs.doctor = doctor_;
    inputs.free_bytes = free_space_for(rootfs);
    if (dashboard_->running())
    {
        inputs.running_pid = dashboard_->view().pid;
    }
    else
    {
        inputs.running_pid = runner::target_lock_holder(rootfs);
    }
    try
    {
        const core::BuildPlan plan = core::load_build_plan(value("plan"));
        inputs.target_arch = plan.target_arch;
        std::string config_error;
        const core::DistroConfig config = file_config(config_error);
        inputs.root_password_problem =
            core::missing_root_password(plan, config.accounts).value_or(std::string{});
        std::vector<std::filesystem::path> directories = {rootfs / "sources", config.cache_dir,
                                                          config.source_cache_dir};
        for (const char *option : {"cache-dir", "source-cache-dir"})
        {
            if (!value(option).empty())
            {
                directories.emplace_back(value(option));
            }
        }
        std::tie(inputs.sources_total, inputs.sources_missing) =
            count_missing_sources(plan, directories);
        const nlohmann::json done =
            value("resume") == "true"
                ? checkpoint_packages(dashboard_->events_file().parent_path() / "build-state.json")
                : nlohmann::json(nullptr);
        inputs.needed_mb = remaining_disk_mb(plan, done);
    }
    catch (const std::exception &)
    {
        inputs.needed_mb = 0.0; // the plan check already reports a missing or unreadable plan
    }
    return inputs;
}

/// @brief Recomputes the pre-flight checks and starts `doctor` when it has not run yet.
///
/// @details A `doctor` run (or result) for other checks than the plan needs, because the
/// form now names a plan for another architecture, is dropped and started again.
///
/// @throws None.
void CommandsPage::refresh_preflight()
{
    PreflightInputs inputs = gather_preflight();
    std::vector<std::string> arguments = preflight_doctor_arguments(inputs.target_arch);
    if (arguments != doctor_arguments_)
    {
        doctor_job_.reset();
        doctor_ = DoctorResult{};
    }
    if (!doctor_job_ && !doctor_.finished)
    {
        start_doctor_check(std::move(arguments));
    }
    inputs.doctor = doctor_;
    preflight_ = evaluate_preflight(inputs);
}

/// @brief Runs `alfs-builder --events fd:3 doctor` in the background for the pre-flight.
/// @param arguments `doctor` and its options (preflight_doctor_arguments()).
/// @throws None. A start failure counts as a finished doctor run with one failure.
void CommandsPage::start_doctor_check(std::vector<std::string> arguments)
{
    doctor_arguments_ = std::move(arguments);
    runner::JobOptions options;
    options.argv = {program_, "--events", "fd:" + std::to_string(kDoctorEventsFd)};
    options.argv.insert(options.argv.end(), doctor_arguments_.begin(), doctor_arguments_.end());
    options.events_fd = kDoctorEventsFd;
    options.on_update = [this]
    {
        if (!redraw_pending_.exchange(true) && host_.request_redraw)
        {
            host_.request_redraw();
        }
    };
    doctor_job_ = std::make_unique<runner::JobRunner>(std::move(options));
    try
    {
        doctor_job_->start();
    }
    catch (const std::exception &error)
    {
        doctor_ = DoctorResult{.finished = true,
                               .failed = 1,
                               .warnings = 0,
                               .failed_labels = {std::string("doctor: ") + error.what()}};
    }
}

/// @brief Reads the result of the finished `doctor` run from its `step` events.
/// @throws None.
void CommandsPage::collect_doctor_result()
{
    if (!doctor_job_ || doctor_.finished || !doctor_job_->status().finished())
    {
        return;
    }
    std::map<std::string, std::pair<std::string, std::string>> steps;
    for (const nlohmann::json &event : doctor_job_->events())
    {
        if (core::json_string(event, "event") == "step")
        {
            steps[core::json_string(event, "id")] = {core::json_string(event, "status"),
                                                     core::json_string(event, "label")};
        }
    }
    DoctorResult result{.finished = true, .failed = 0, .warnings = 0, .failed_labels = {}};
    for (const auto &[id, step] : steps)
    {
        if (step.first == "failed")
        {
            ++result.failed;
            result.failed_labels.push_back(step.second);
        }
        result.warnings += step.first == "warning" ? 1 : 0;
    }
    doctor_ = std::move(result);
    preflight_.reset();
}

/// @brief Follows the dashboard's build and the pre-flight's `doctor` run.
/// @throws None.
void CommandsPage::poll_build()
{
    const bool was_running = dashboard_->running();
    if (dashboard_->poll() && was_running && !dashboard_->running())
    {
        plan_freshness_.reset();
        preflight_.reset();
    }
    collect_doctor_result();
}

/// @brief Starts the `build` form after the pre-flight allows it.
/// @param warnings_confirmed Whether the user agreed to start despite warnings.
/// @throws None. Blocking problems are shown as the page message.
void CommandsPage::begin_build(bool warnings_confirmed)
{
    refresh_preflight();
    if (!preflight_)
    {
        return;
    }
    const std::vector<PreflightCheck> &checks = *preflight_;
    if (const std::optional<PreflightCheck> blocking = first_blocking_check(checks))
    {
        message_ = "Start is disabled. " + blocking->label + ": " + blocking->detail + ". " +
                   blocking->fix;
        return;
    }
    const bool pending = std::ranges::any_of(checks, [](const PreflightCheck &check)
                                             { return check.level == CheckLevel::Pending; });
    if (!warnings_confirmed && (warning_count(checks) > 0 || pending))
    {
        prompt_ = RunPrompt::BuildWarnings;
        return;
    }
    start_build(form().arguments());
}

/// @brief Starts a detached build and shows its dashboard.
/// @param arguments `build` and its options.
/// @throws None. A start failure is shown as the page message.
void CommandsPage::start_build(const std::vector<std::string> &arguments)
{
    if (const std::optional<std::string> error = dashboard_->start(program_, arguments))
    {
        message_ = *error;
        return;
    }
    message_.clear();
    preflight_.reset();
    show_dashboard_ = true;
}

/// @brief Shows the dashboard of the build in `logs/events.jsonl`.
/// @throws None.
void CommandsPage::open_dashboard()
{
    if (!dashboard_->running())
    {
        dashboard_->attach();
    }
    if (dashboard_->view().state == runner::BuildRunState::None)
    {
        message_ = "No build has written " + dashboard_->events_file().string() + " yet.";
        return;
    }
    message_.clear();
    show_dashboard_ = true;
}

/// @brief Handles a dashboard key and carries out what it asks for.
/// @param event Key event.
/// @return Always true.
/// @throws None.
bool CommandsPage::handle_dashboard_key(const Event &event)
{
    const DashboardAction action = dashboard_->handle_event(
        event, [this](const std::filesystem::path &path) { open_in_pager(path); });
    if (action == DashboardAction::Back)
    {
        show_dashboard_ = false;
    }
    else if (action == DashboardAction::Report)
    {
        run_report_for_build();
    }
    else if (action == DashboardAction::Resume || action == DashboardAction::Retry)
    {
        const runner::BuildView &build = dashboard_->view();
        std::vector<std::string> arguments = resume_arguments(build.argv);
        if (arguments.empty())
        {
            resume_build(); // unknown command line: the form with --resume
            return true;
        }
        if (action == DashboardAction::Retry)
        {
            const std::optional<std::string> next = node_after(build, build.failed_node);
            if (next)
            {
                arguments.insert(arguments.end(), {"--break-at", *next});
            }
        }
        if (const std::optional<pid_t> holder = runner::target_lock_holder(build.rootfs))
        {
            message_ =
                "Another build holds " + build.rootfs + " (pid " + std::to_string(*holder) + ").";
            show_dashboard_ = false;
            return true;
        }
        start_build(arguments);
    }
    return true;
}

/// @brief Runs the `build` form with `--resume` (through the save question and the pre-flight).
/// @throws None.
void CommandsPage::resume_build()
{
    const std::optional<std::size_t> build = find_form("build");
    if (!build)
    {
        return;
    }
    selected_command_ = *build;
    if (const std::optional<std::size_t> resume = option_index("resume"))
    {
        static_cast<void>(form().set_value(*resume, "true"));
    }
    show_dashboard_ = false;
    form_focused_ = true;
    request_run();
}

/// @brief Shows a file in `$PAGER` (or `less`) with the terminal given back.
/// @param path File.
/// @throws None.
void CommandsPage::open_in_pager(const std::filesystem::path &path) const
{
    if (!host_.with_terminal)
    {
        return;
    }
    const char *pager = std::getenv("PAGER"); // NOLINT(concurrency-mt-unsafe): UI thread only
    // $PAGER may carry options ("less -R"), so the shell splits it, as Git does;
    // the file is passed as "$1" and is absolute, so it can never be read as an option.
    std::error_code error;
    const std::filesystem::path absolute = std::filesystem::absolute(path, error);
    core::SubprocessRequest request;
    request.argv = {"/bin/sh", "-c",
                    "exec " + std::string(pager == nullptr || *pager == '\0' ? "less" : pager) +
                        " \"$1\"",
                    "alfs-pager", (error ? path : absolute).string()};
    request.output = core::SubprocessOutput::Inherit;
    request.null_stdin = false;
    host_.with_terminal(
        [request]
        {
            // The pager reports its own errors on the terminal.
            try
            {
                static_cast<void>(core::run_subprocess(request));
            }
            catch (const std::exception &failure)
            {
                static_cast<void>(failure);
            }
        });
}

/// @brief Opens the picker of an option: plan nodes (`--break-at`) or installed packages.
/// @param option Option index.
/// @throws None. An unreadable plan or database opens the text dialog instead.
void CommandsPage::open_picker(std::size_t option)
{
    picker_nodes_ = picker_choices(option);
    if (picker_nodes_.empty())
    {
        editing_ = true;
        edit_option_ = option;
        edit_buffer_ = form().value(option);
        edit_cursor_ = edit_buffer_.size();
        edit_error_.clear();
        return;
    }
    picking_ = true;
    picker_option_ = option;
    picker_query_.clear();
    const auto current =
        std::ranges::find(picker_nodes_, form().value(option), &PlanNodeChoice::id);
    picker_cursor_ = current == picker_nodes_.end()
                         ? 0
                         : static_cast<std::size_t>(current - picker_nodes_.begin());
}

std::vector<PlanNodeChoice> CommandsPage::picker_matches() const
{
    return filter_plan_nodes(picker_nodes_, picker_query_);
}

/// @brief Handles a key of the plan-node picker: type to filter, Enter picks, Del clears.
/// @param event Key event.
/// @return Always true.
/// @throws None.
bool CommandsPage::handle_picker_key(const Event &event)
{
    const std::size_t count = picker_matches().size();
    if (event == Event::Escape)
    {
        picking_ = false;
    }
    else if (event == Event::Return && count > 0)
    {
        const PlanNodeChoice chosen = picker_matches().at(std::min(picker_cursor_, count - 1));
        pick_node(chosen.id);
        picking_ = false;
    }
    else if (event == Event::Delete)
    {
        static_cast<void>(form().set_value(picker_option_, ""));
        picking_ = false;
    }
    else if (event == Event::ArrowUp || event == Event::PageUp)
    {
        const std::size_t step = event == Event::PageUp ? picker_rows() : 1;
        picker_cursor_ -= std::min(picker_cursor_, step);
    }
    else if ((event == Event::ArrowDown || event == Event::PageDown) && count > 0)
    {
        const std::size_t step = event == Event::PageDown ? picker_rows() : 1;
        picker_cursor_ = std::min(picker_cursor_ + step, count - 1);
    }
    else if (event == Event::Backspace && !picker_query_.empty())
    {
        picker_query_.pop_back();
        picker_cursor_ = 0;
    }
    else if (event.is_character())
    {
        picker_query_ += event.character();
        picker_cursor_ = 0;
    }
    return true;
}

} // namespace alfs::tui
