#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/BuildProgress.hpp"

#include <nlohmann/json.hpp>

#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "TestSupport.hpp"

namespace
{
using alfs::runner::BuildProgress;
using alfs::runner::ProgressMode;
using alfs::runner::ProgressSnapshot;

using alfs::test::require;

/// @brief Redirects `std::cout` and `std::cerr` into strings for one scope.
struct CapturedOutput
{
    std::ostringstream out;
    std::ostringstream error;
    std::streambuf *saved_out = std::cout.rdbuf(out.rdbuf());
    std::streambuf *saved_error = std::cerr.rdbuf(error.rdbuf());

    /// @brief Restores the original stream buffers.
    /// @throws None.
    ~CapturedOutput()
    {
        std::cout.rdbuf(saved_out);
        std::cerr.rdbuf(saved_error);
    }

    CapturedOutput() = default;
    CapturedOutput(const CapturedOutput &) = delete;
    CapturedOutput &operator=(const CapturedOutput &) = delete;
    CapturedOutput(CapturedOutput &&) = delete;
    CapturedOutput &operator=(CapturedOutput &&) = delete;
};

/// @brief Builds a plan with the given nodes and SBU estimates.
/// @param nodes Node IDs with their estimated SBU, in execution order.
/// @return Plan holding the nodes.
/// @throws None.
alfs::core::BuildPlan make_plan(const std::vector<std::pair<std::string, double>> &nodes)
{
    alfs::core::BuildPlan plan;
    for (const auto &[node_id, sbu] : nodes)
    {
        alfs::core::PackageNode node;
        node.node_id = node_id;
        node.estimated_sbu = sbu;
        plan.nodes.emplace(node_id, node);
        plan.execution_order.push_back(node_id);
    }
    return plan;
}

/// @brief Checks clock text, the status line, and the mode choice.
/// @throws std::runtime_error If a formatted value is wrong.
void test_formatting()
{
    require(alfs::runner::format_clock(0) == "0:00" && alfs::runner::format_clock(59) == "0:59" &&
                alfs::runner::format_clock(3661) == "1:01:01" &&
                alfs::runner::format_clock(-5) == "0:00",
            "Clock text should be M:SS below an hour and H:MM:SS above.");
    const ProgressSnapshot snapshot{.done = 5,
                                    .total = 10,
                                    .node_id = "blfs:gtk4",
                                    .step = "build 2/4",
                                    .elapsed_seconds = 75,
                                    .eta_seconds = 3600};
    const std::string line = alfs::runner::format_progress_line(snapshot, 200);
    require(line == "[##########----------] 5/10 blfs:gtk4 (build 2/4) | 1:15 | ETA ~1:00:00",
            "Unexpected status line: " + line);
    require(alfs::runner::format_progress_line(snapshot, 30).size() == 29,
            "The status line should stay off the terminal's last column.");
    ProgressSnapshot unknown = snapshot;
    unknown.eta_seconds.reset();
    require(alfs::runner::format_progress_line(unknown, 200).ends_with("ETA n/a"),
            "Without a calibration the ETA should be shown as unknown.");
    require(alfs::runner::choose_progress_mode(true, false, true) == ProgressMode::Off &&
                alfs::runner::choose_progress_mode(false, false, true) == ProgressMode::Live &&
                alfs::runner::choose_progress_mode(false, true, true) == ProgressMode::Lines &&
                alfs::runner::choose_progress_mode(false, false, false) == ProgressMode::Lines,
            "Live output needs a terminal and no --verbose; dry runs show nothing.");
}

/// @brief Checks done counts, `[PROGRESS]` lines, and both ETA sources.
/// @throws std::runtime_error If a count, line, or estimate is wrong.
void test_lines_and_eta()
{
    const auto plan =
        make_plan({{"lfs:ch-tools-binutils-pass1", 1.0}, {"blfs:a", 2.0}, {"blfs:b", 3.0}});
    const nlohmann::json checkpoint = {
        {"lfs:ch-tools-binutils-pass1", {{"status", "completed"}, {"elapsed_seconds", 100}}}};
    const CapturedOutput captured;
    {
        BuildProgress progress(plan, checkpoint, ProgressMode::Lines);
        progress.start_node("lfs:ch-tools-binutils-pass1");
        progress.skip_node();
        progress.finish_node();
        progress.start_node("blfs:a");
        const ProgressSnapshot snapshot = progress.snapshot();
        require(snapshot.done == 1 && snapshot.total == 3 && snapshot.node_id == "blfs:a",
                "A skipped node should count as done.");
        require(snapshot.eta_seconds && *snapshot.eta_seconds >= 490 &&
                    *snapshot.eta_seconds <= 500,
                "The checkpoint's Binutils time should price the remaining 5 SBU.");
        progress.set_step("configure 1/3");
        require(progress.snapshot().step == "configure 1/3", "The current step should be kept.");
    }
    require(captured.out.str().find("[PROGRESS] 1/3 blfs:a | 0:00 | ETA ~") != std::string::npos,
            "Lines mode should print a progress line per node: " + captured.out.str());
    require(captured.out.str().find('\r') == std::string::npos,
            "Lines mode should never draw a status line.");

    BuildProgress measured(make_plan({{"blfs:a", 1.0}, {"blfs:b", 2.0}}), nlohmann::json::object(),
                           ProgressMode::Off);
    require(!measured.snapshot().eta_seconds, "Without any measurement there is no ETA.");
    measured.start_node("blfs:a");
    measured.finish_node();
    require(measured.snapshot().eta_seconds.has_value(),
            "A built node of at least half an SBU should calibrate the ETA.");
}

/// @brief Checks that live mode keeps program output intact around the status line.
/// @throws std::runtime_error If output is lost, mixed with the line, or not restored.
void test_live_output()
{
    const CapturedOutput captured;
    std::streambuf *const capture_buffer = std::cout.rdbuf();
    {
        BuildProgress progress(make_plan({{"blfs:a", 1.0}}), nlohmann::json::object(),
                               ProgressMode::Live);
        progress.start_node("blfs:a");
        std::cout << "[BUILD] blfs:a\n";
        std::cout << "partial";
        progress.set_step("install 1/1");
        std::cout << " line\n";
        std::cerr << "[WARN] something\n";
        progress.finish_node();
    }
    const std::string out = captured.out.str();
    require(std::cout.rdbuf() == capture_buffer, "Live mode should restore std::cout.");
    require(out.find("[BUILD] blfs:a\n") != std::string::npos &&
                out.find("partial line\n") != std::string::npos,
            "Program output should pass through unchanged: " + out);
    require(out.find("\r\033[K[--------------------] 0/1 blfs:a") != std::string::npos &&
                out.find("1/1 |") != std::string::npos,
            "The status line should be drawn and updated: " + out);
    require(out.ends_with("\r\033[K"), "The status line should be cleared at the end.");
    require(captured.error.str() == "[WARN] something\n",
            "Error output should pass through unchanged.");
}

/// @brief Checks that a Pause hides the status line while a command writes past the filter.
/// @throws std::runtime_error If the line is drawn during the pause or not restored after it.
void test_pause()
{
    const CapturedOutput captured;
    std::string during;
    {
        BuildProgress progress(make_plan({{"blfs:a", 1.0}, {"blfs:b", 1.0}}),
                               nlohmann::json::object(), ProgressMode::Live);
        progress.start_node("blfs:a");
        std::size_t paused_at = 0;
        {
            const BuildProgress::Pause pause(&progress);
            paused_at = captured.out.str().size();
            progress.set_step("setup");
            progress.finish_node();
            progress.start_node("blfs:b");
            std::cout.flush(); // sync goes through the display's lock
            during = captured.out.str().substr(paused_at);
        }
        require(captured.out.str().find("1/2 blfs:b (") == std::string::npos &&
                    captured.out.str().find("1/2 blfs:b") != std::string::npos,
                "The status line should come back after the pause: " + captured.out.str());
        progress.finish_node();
    }
    require(during.empty(), "Nothing should be drawn while paused: " + during);
    const BuildProgress::Pause nothing(nullptr); // no display: a no-op
}

} // namespace

/// @brief Runs the build progress tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws std::runtime_error If a check fails.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("formatting", test_formatting);
    cases.run("lines_and_eta", test_lines_and_eta);
    cases.run("live_output", test_live_output);
    cases.run("pause", test_pause);
    return cases.finish();
}
