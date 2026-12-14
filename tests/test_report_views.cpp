#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/BuildReport.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/ReportJson.hpp"
#include "alfs/tui/ReportViews.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

namespace
{
using alfs::runner::BuildNodeAction;
using alfs::runner::BuildReport;
using alfs::runner::BuildReportEntry;
using alfs::runner::BuildStatusReport;
using alfs::tui::ReportSort;
using alfs::tui::StatusFilter;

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

/// @brief Builds a status report with one node per action.
/// @return Report with a skipped, a built, and a rebuilt node.
/// @throws None.
BuildStatusReport sample_status()
{
    BuildStatusReport report;
    report.distro_name = "test-lfs";
    report.profile = "lfs";
    report.checkpoint_exists = true;
    report.bootstrap_completed = true;
    report.total = 3;
    report.skip_count = 1;
    report.build_count = 1;
    report.rebuild_count = 1;
    report.remaining_estimated_sbu = 2.5;
    report.next_node_id = "t:b";
    report.nodes = {{.node_id = "t:a", .name = "A-1.0", .action = BuildNodeAction::Skip},
                    {.node_id = "t:b",
                     .name = "B-1.0",
                     .action = BuildNodeAction::Build,
                     .reasons = {"not built"},
                     .has_resume_units = true,
                     .completed_units = 2,
                     .total_units = 5},
                    {.node_id = "t:c",
                     .name = "C-1.0",
                     .action = BuildNodeAction::Rebuild,
                     .reasons = {"t:b changed", "recipe changed"}}};
    return report;
}

/// @brief Builds a report entry.
/// @param id Node ID.
/// @param elapsed Measured seconds, if any.
/// @param peak Peak memory in KiB, if any.
/// @param actual_sbu Measured SBU, if any.
/// @return Entry with an estimate of 1 SBU.
/// @throws None.
BuildReportEntry entry(const std::string &id, std::optional<std::int64_t> elapsed,
                       std::optional<std::int64_t> peak, std::optional<double> actual_sbu)
{
    BuildReportEntry result;
    result.node_id = id;
    result.name = id + "-1.0";
    result.status = elapsed ? "completed" : "pending";
    result.estimated_sbu = 1.0;
    result.actual_sbu = actual_sbu;
    result.elapsed_seconds = elapsed;
    result.estimated_disk_mb = 10.0;
    result.actual_disk_delta_mb =
        elapsed ? std::optional<double>(static_cast<double>(*elapsed) / 10.0) : std::nullopt;
    result.peak_rss_kb = peak;
    return result;
}

/// @brief Builds a build report with three measured and one pending node.
/// @return Report.
/// @throws None.
BuildReport sample_report()
{
    BuildReport report;
    report.distro_name = "test-lfs";
    report.completed_count = 3;
    report.total_count = 4;
    report.total_elapsed_seconds = 60;
    report.total_actual_sbu = 4.0;
    report.max_peak_rss_kb = 3000;
    report.max_peak_rss_node = "t:b";
    report.nodes = {entry("t:a", 10, 1000, 0.5), entry("t:b", 40, 3000, 2.5),
                    entry("t:c", 10, 2000, 1.0),
                    entry("t:d", std::nullopt, std::nullopt, std::nullopt)};
    report.slowest_nodes = {report.nodes[1]};
    return report;
}

/// @brief Collects the node IDs of report rows.
/// @param rows Rows.
/// @return IDs in order.
/// @throws None.
std::vector<std::string> ids_of(const std::vector<BuildReportEntry> &rows)
{
    std::vector<std::string> ids;
    ids.reserve(rows.size());
    for (const BuildReportEntry &row : rows)
    {
        ids.push_back(row.node_id);
    }
    return ids;
}

/// @brief Checks that a status report survives the `build_status` event.
/// @throws std::runtime_error If a field is lost.
void test_status_json_round_trip()
{
    const BuildStatusReport original = sample_status();
    const nlohmann::json json = alfs::runner::build_status_to_json(original);
    require(json["nodes"][1]["action"] == "build" && json["next_node"] == "t:b" &&
                !json["nodes"][0].contains("total_units"),
            "status JSON fields");
    const BuildStatusReport read =
        alfs::runner::build_status_from_json(nlohmann::json::parse(json.dump()));
    require(read.distro_name == "test-lfs" && read.checkpoint_exists && read.bootstrap_completed &&
                !read.chroot_setup_completed && read.total == 3 && read.rebuild_count == 1 &&
                read.remaining_estimated_sbu == 2.5 && read.next_node_id == "t:b",
            "status totals are read back");
    require(read.nodes.size() == 3 && read.nodes[2].action == BuildNodeAction::Rebuild &&
                read.nodes[2].reasons.size() == 2 && read.nodes[1].has_resume_units &&
                read.nodes[1].completed_units == 2 && !read.nodes[0].has_resume_units,
            "status nodes are read back");
    require(alfs::runner::build_status_from_json(nlohmann::json::array()).nodes.empty(),
            "a non-object reads as an empty report");
    const nlohmann::json odd = {{"total", "x"}, {"nodes", {{{"id", "n"}, {"action", "fly"}}}}};
    const BuildStatusReport tolerant = alfs::runner::build_status_from_json(odd);
    require(tolerant.total == 0 && tolerant.nodes.size() == 1 &&
                tolerant.nodes[0].action == BuildNodeAction::Build,
            "mistyped fields keep their defaults");
    require(!alfs::runner::parse_build_node_action("fly") &&
                alfs::runner::parse_build_node_action(alfs::runner::build_node_action_name(
                    BuildNodeAction::Skip)) == BuildNodeAction::Skip,
            "action names");
}

/// @brief Checks that a build report survives the `build_report` event, optionals included.
/// @throws std::runtime_error If a field is lost.
void test_report_json_round_trip()
{
    const BuildReport original = sample_report();
    const nlohmann::json json = alfs::runner::build_report_to_json(original);
    require(json["nodes"][3]["elapsed_seconds"].is_null() && json["total_actual_disk_mb"].is_null(),
            "absent measurements are null");
    const BuildReport read =
        alfs::runner::build_report_from_json(nlohmann::json::parse(json.dump()));
    require(read.completed_count == 3 && read.total_count == 4 &&
                read.total_elapsed_seconds == 60 && read.total_actual_sbu == 4.0 &&
                !read.total_actual_disk_mb && read.max_peak_rss_kb == 3000 &&
                read.max_peak_rss_node == "t:b" && read.slowest_nodes.size() == 1,
            "report totals are read back");
    require(read.nodes.size() == 4 && read.nodes[1].elapsed_seconds == 40 &&
                read.nodes[1].peak_rss_kb == 3000 && read.nodes[1].actual_sbu == 2.5 &&
                read.nodes[1].actual_disk_delta_mb == 4.0 && !read.nodes[3].elapsed_seconds &&
                !read.nodes[3].peak_rss_kb && read.nodes[3].status == "pending",
            "report entries are read back");
}

/// @brief Checks the status view's rows, filter, and icons.
/// @throws std::runtime_error If a row is wrong.
void test_status_rows()
{
    const BuildStatusReport report = sample_status();
    const std::vector<alfs::tui::StatusRow> pending =
        alfs::tui::status_rows(report, StatusFilter::Pending);
    require(pending.size() == 2 && pending[0].node_id == "t:b" &&
                pending[0].detail == "not built [2/5 units]" &&
                pending[1].detail == "t:b changed; recipe changed",
            "pending rows and details");
    require(alfs::tui::status_rows(report, StatusFilter::All).size() == 3, "all rows");
    require(alfs::tui::initial_status_filter(report) == StatusFilter::Pending,
            "pending first when work is left");
    BuildStatusReport done = report;
    done.build_count = 0;
    done.rebuild_count = 0;
    require(alfs::tui::initial_status_filter(done) == StatusFilter::All,
            "everything when nothing is left");
    require(alfs::tui::status_action_icon(BuildNodeAction::Skip) == "✓" &&
                alfs::tui::status_action_icon(BuildNodeAction::Rebuild) == "↻",
            "action icons");
}

/// @brief Checks the report view's orders, filter, ratio, and formatting helpers.
/// @throws std::runtime_error If an order or text is wrong.
void test_report_rows()
{
    const BuildReport report = sample_report();
    require(ids_of(alfs::tui::report_rows(report, ReportSort::PlanOrder, false)) ==
                std::vector<std::string>{"t:a", "t:b", "t:c", "t:d"},
            "plan order");
    require(ids_of(alfs::tui::report_rows(report, ReportSort::Elapsed, false)) ==
                std::vector<std::string>{"t:b", "t:a", "t:c", "t:d"},
            "longest first, ties and unmeasured in plan order");
    require(ids_of(alfs::tui::report_rows(report, ReportSort::PeakMemory, true)) ==
                std::vector<std::string>{"t:b", "t:c", "t:a"},
            "peak memory, measured only");
    require(ids_of(alfs::tui::report_rows(report, ReportSort::SbuRatio, true)) ==
                std::vector<std::string>{"t:b", "t:c", "t:a"},
            "SBU ratio");
    require(alfs::tui::sbu_ratio(report.nodes[1]) == 2.5 && !alfs::tui::sbu_ratio(report.nodes[3]),
            "sbu_ratio");
    ReportSort sort = ReportSort::PlanOrder;
    for (int step = 0; step < 5; ++step)
    {
        sort = alfs::tui::next_report_sort(sort);
    }
    require(sort == ReportSort::PlanOrder &&
                alfs::tui::report_sort_label(ReportSort::Elapsed) == "time",
            "the order cycles");
    require(alfs::tui::report_status_icon("failed") == "✗" &&
                alfs::tui::report_status_icon("") == "·",
            "status icons");
    require(alfs::tui::format_size_mb(512.4) == "512 MB" &&
                alfs::tui::format_size_mb(1536.0, true) == "+1.5 GB" &&
                alfs::tui::format_size_mb(-3.0, true) == "-3 MB" &&
                alfs::tui::format_size_mb(0.2, true) == "0 MB",
            "sizes");
}

/// @brief Checks cursor scrolling, recorded option values, and package log paths.
/// @throws std::runtime_error If a helper is wrong.
void test_view_helpers()
{
    require(
        alfs::tui::scroll_to_cursor(0, 5, 10) == 0 && alfs::tui::scroll_to_cursor(12, 0, 10) == 3 &&
            alfs::tui::scroll_to_cursor(6, 2, 10) == 2 && alfs::tui::scroll_to_cursor(4, 0, 0) == 4,
        "the cursor stays visible");
    const std::vector<std::string> argv = {"alfs-builder",  "build",    "-p",    "first",
                                           "--plan=second", "--rootfs", "/mnt/x"};
    require(alfs::tui::command_option_value(argv, "plan", 'p') == "second" &&
                alfs::tui::command_option_value(argv, "rootfs", '\0') == "/mnt/x" &&
                !alfs::tui::command_option_value(argv, "logs", '\0') &&
                !alfs::tui::command_option_value({"x", "--plan"}, "plan", 'p'),
            "recorded option values");
    require(alfs::runner::package_file_id("lfs:gcc/pass 1") == "lfs-gcc-pass-1" &&
                alfs::runner::package_file_id("") == "package" &&
                alfs::runner::package_log_path("logs", "t:a") == "logs/packages/t-a.log",
            "package log paths");
}

/// @brief Checks the `status` and `report` entries of the command catalog.
/// @throws std::runtime_error If a spec is wrong.
void test_specs()
{
    const alfs::core::CommandSpec &status = alfs::core::status_command_spec();
    const alfs::core::CommandSpec &report = alfs::core::report_command_spec();
    const auto common = [](const alfs::core::CommandSpec &spec)
    {
        std::vector<std::string> names;
        for (const alfs::core::OptionSpec &option : spec.options)
        {
            if (!option.advanced)
            {
                names.push_back(option.name);
            }
        }
        return names;
    };
    require(common(status) == std::vector<std::string>{"plan", "rootfs", "logs", "test-level"},
            "common status options");
    require(common(report) == std::vector<std::string>{"plan", "rootfs", "logs"},
            "common report options");
    require(alfs::core::find_command_spec("status") == &status &&
                alfs::core::find_command_spec("report") == &report,
            "status and report are in the menu");
}

/// @brief Creates an empty scratch directory with a saved three-node plan.
/// @return Directory path.
/// @throws std::filesystem::filesystem_error If it cannot be created.
std::filesystem::path plan_directory()
{
    const std::filesystem::path directory = std::filesystem::temp_directory_path() /
                                            ("alfs-report-views-" + std::to_string(::getpid()));
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    alfs::core::BuildPlan plan;
    for (const std::string id : {"t:a", "t:b", "t:c"})
    {
        alfs::core::PackageNode node;
        node.node_id = id;
        node.name = id + "-1.0";
        node.context = alfs::core::ExecContext::HostCrossUser;
        node.estimated_sbu = 1.0;
        node.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
        plan.execution_order.push_back(id);
        plan.nodes.emplace(id, std::move(node));
    }
    alfs::core::save_build_plan(plan, directory / "plan");
    return directory;
}

/// @brief Runs a command in a directory and returns the last event of a type it wrote.
/// @param directory Working directory.
/// @param arguments Subcommand and options.
/// @param type Event type.
/// @return The event, or null.
/// @throws std::runtime_error If the command fails.
nlohmann::json run_for_event(const std::filesystem::path &directory, const std::string &arguments,
                             const std::string &type)
{
    std::filesystem::remove(directory / "events.jsonl");
    const std::string command = "cd '" + directory.string() +
                                "' && '" ALFS_BUILDER_PATH "' --events events.jsonl " + arguments +
                                " > out.txt 2>&1";
    // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
    require(std::system(command.c_str()) == 0, arguments + " succeeds");
    nlohmann::json found;
    std::ifstream input(directory / "events.jsonl");
    for (std::string text; std::getline(input, text);)
    {
        nlohmann::json event = nlohmann::json::parse(text);
        if (event.value("event", "") == type)
        {
            found = std::move(event);
        }
    }
    return found;
}

/// @brief Checks the `build_status` and `build_report` events of the real commands.
/// @throws std::runtime_error If an event is missing or wrong.
void test_command_events()
{
    const std::filesystem::path directory = plan_directory();
    const std::string location = " --plan plan --rootfs rootfs --logs logs --config none.toml";
    const nlohmann::json status = run_for_event(directory, "status" + location, "build_status");
    const BuildStatusReport read =
        alfs::runner::build_status_from_json(status.value("report", nlohmann::json{}));
    require(read.total == 3 && read.build_count == 3 && read.next_node_id == "t:a" &&
                !read.checkpoint_exists && read.nodes.size() == 3,
            "status writes build_status");
    const nlohmann::json report =
        run_for_event(directory, "report --plan plan --rootfs rootfs --logs logs", "build_report");
    const BuildReport built =
        alfs::runner::build_report_from_json(report.value("report", nlohmann::json{}));
    require(built.total_count == 3 && built.completed_count == 0 && built.nodes.size() == 3 &&
                !built.nodes[0].elapsed_seconds,
            "report writes build_report");
    std::ifstream output(directory / "out.txt");
    const std::string text((std::istreambuf_iterator<char>(output)), {});
    require(text.find("Build report") != std::string::npos, "the text report is still printed");
    std::filesystem::remove_all(directory);
}
} // namespace

/// @brief Runs the status and report view tests.
/// @return Zero on success, one on failure.
int main()
{
    try
    {
        test_status_json_round_trip();
        test_report_json_round_trip();
        test_status_rows();
        test_report_rows();
        test_view_helpers();
        test_specs();
        test_command_events();
    }
    catch (const std::exception &error)
    {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    std::cout << "Report view tests passed\n";
    return 0;
}
