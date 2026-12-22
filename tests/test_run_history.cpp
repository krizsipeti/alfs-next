#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/tui/CommandForm.hpp"
#include "alfs/tui/RunHistory.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

/// @brief Finds the index of an option of a form's spec.
/// @param form Form.
/// @param name Option name.
/// @return Index.
/// @throws std::runtime_error If there is no such option.
std::size_t index_of(const alfs::tui::CommandForm &form, const std::string &name)
{
    const auto &options = form.spec().options;
    const auto found = std::ranges::find(options, name, &alfs::core::OptionSpec::name);
    require(found != options.end(), "--" + name + " exists");
    return static_cast<std::size_t>(found - options.begin());
}

/// @brief Checks appending, the limit (with the dropped logs), loading, and the formats.
/// @throws std::runtime_error If the history is wrong.
void test_history_file()
{
    const std::filesystem::path directory = alfs::test::make_temp_dir("alfs-run-history");
    std::filesystem::remove_all(directory);
    require(alfs::tui::load_run_history(directory).empty(), "no file, no runs");
    std::vector<std::string> logs;
    for (int index = 0; index < 4; ++index)
    {
        alfs::tui::RunRecord record;
        record.command = index % 2 == 0 ? "plan" : "doctor";
        record.arguments = {record.command, "--all"};
        record.command_line = "alfs-builder " + record.command + " --all";
        record.started_ms = 1000 + index;
        record.finished_ms = 2000 + index;
        record.exit_code = index == 3 ? 1 : 0;
        record.status = index == 3 ? "failed (exit 1)" : "ok";
        record.summary = {{"title", "run " + std::to_string(index)}};
        record.log = alfs::tui::write_run_log(directory, record, {"line " + std::to_string(index)});
        logs.push_back(record.log);
        alfs::tui::append_run_record(directory, record, 3);
    }
    std::ofstream(directory / "history.jsonl", std::ios::app) << "{not json\n";
    const std::vector<alfs::tui::RunRecord> history = alfs::tui::load_run_history(directory);
    require(history.size() == 3 && history.front().started_ms == 1003 &&
                history.back().started_ms == 1001,
            "newest first, the oldest dropped, a broken line skipped");
    require(history.front().exit_code == 1 &&
                history.front().summary.value("title", "") == "run 3" &&
                history.front().arguments == std::vector<std::string>{"doctor", "--all"},
            "fields survive");
    require(!std::filesystem::exists(directory / logs.front()) &&
                std::filesystem::exists(directory / logs.back()),
            "the dropped run's log is deleted");
    require(alfs::tui::run_history_directory("conf/distro.toml") == "conf/.alfs-menu", "location");
    require(alfs::tui::format_run_duration(400) == "0.4s" &&
                alfs::tui::format_run_duration(12'000) == "12s" &&
                alfs::tui::format_run_duration(185'000) == "3m 05s" &&
                alfs::tui::format_run_duration(3'720'000) == "1h 02m",
            "durations");
    require(alfs::tui::format_run_time(0).size() == 19, "time format");

    // Output that is not UTF-8 is stored, not thrown on.
    alfs::tui::RunRecord binary;
    binary.command = "plan";
    binary.started_ms = 5000;
    binary.command_line = "alfs-builder plan \xff\xfe";
    binary.summary = {{"title", "bad \xc3"}};
    alfs::tui::append_run_record(directory, binary, 3);
    require(alfs::tui::load_run_history(directory).front().started_ms == 5000,
            "a record with bytes that are not UTF-8 is kept");

    // The history gets a random temporary name: a link planted at the fixed name an
    // older writer used (history.jsonl.tmp) is not written through.
    const std::filesystem::path victim = directory / "victim";
    std::ofstream(victim) << "victim\n";
    std::filesystem::create_symlink(victim, directory / "history.jsonl.tmp");
    alfs::tui::RunRecord linked;
    linked.command = "plan";
    linked.started_ms = 5500;
    alfs::tui::append_run_record(directory, linked, 3);
    std::ifstream victim_input(victim);
    const std::string victim_text{std::istreambuf_iterator<char>(victim_input), {}};
    require(victim_text == "victim\n" &&
                std::filesystem::is_regular_file(
                    std::filesystem::symlink_status(directory / "history.jsonl")) &&
                alfs::tui::load_run_history(directory).front().started_ms == 5500,
            "a link at the old temporary name is left alone");
    std::filesystem::remove(directory / "history.jsonl.tmp");
    std::filesystem::remove(victim);

    // A history that cannot be written leaves the old one whole and keeps the logs it names.
    // Root writes into a read-only directory anyway, so only another user can check this.
    if (::geteuid() != 0)
    {
        const auto before = alfs::tui::load_run_history(directory);
        std::filesystem::permissions(directory, std::filesystem::perms::owner_read |
                                                    std::filesystem::perms::owner_exec);
        alfs::tui::RunRecord blocked;
        blocked.command = "plan";
        blocked.started_ms = 6000;
        bool threw = false;
        try
        {
            alfs::tui::append_run_record(directory, blocked, 1);
        }
        catch (const std::exception &)
        {
            threw = true;
        }
        std::filesystem::permissions(directory, std::filesystem::perms::owner_all);
        const auto after = alfs::tui::load_run_history(directory);
        require(threw && after.size() == before.size() &&
                    after.front().started_ms == before.front().started_ms &&
                    std::filesystem::exists(directory / before.back().log),
                "a failed write keeps the old history and its logs");
    }
    std::filesystem::remove_all(directory);
}

/// @brief Checks that `load_arguments` restores what `arguments` produced, and its errors.
/// @throws std::runtime_error If a value is lost.
void test_load_arguments()
{
    const alfs::core::DistroConfig config;
    alfs::tui::CommandForm form(alfs::core::remove_command_spec(), config, "distro.toml");
    require(!form.set_value(index_of(form, "packages"), "t:a t:b"), "packages");
    require(!form.set_value(index_of(form, "rootfs"), "/srv/target dir"), "rootfs");
    form.toggle_flag(index_of(form, "recursive"));
    std::vector<std::string> arguments = form.arguments();
    arguments.erase(arguments.begin());
    alfs::tui::CommandForm loaded(alfs::core::remove_command_spec(), config, "distro.toml");
    require(!loaded.load_arguments(arguments), "the arguments load");
    require(loaded.arguments() == form.arguments(), "the same command line comes back");

    alfs::tui::CommandForm build(alfs::core::build_command_spec(), config, "distro.toml");
    require(!build.load_arguments(
                {"-j", "4", "--keep-build-tree", "a", "--keep-build-tree=b", "--resume"}),
            "short flags, repeated lists, and --name=value");
    require(build.value(index_of(build, "jobs")) == "4" &&
                build.value(index_of(build, "resume")) == "true" &&
                build.value(index_of(build, "keep-build-tree")).find('b') != std::string::npos,
            "values");
    const std::string jobs = build.value(index_of(build, "jobs"));
    require(build.load_arguments({"--no-such-option"}) == "unknown option --no-such-option" &&
                build.value(index_of(build, "jobs")) == jobs,
            "an unknown option leaves the form unchanged");
    require(build.load_arguments({"--jobs"}) == "--jobs needs a value", "a missing value");
    require(build.load_arguments({"stray"}) == "unexpected argument stray", "a stray word");
}
} // namespace

/// @brief Runs the run history tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("history_file", test_history_file);
    cases.run("load_arguments", test_load_arguments);
    return cases.finish();
}
