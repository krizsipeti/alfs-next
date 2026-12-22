#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/Version.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/HostTools.hpp"
#include "alfs/tui/CommandForm.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <sys/wait.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

using alfs::core::CommandSpec;
using alfs::core::OptionSpec;
using alfs::core::OptionType;

/// @brief Builds a spec with one option of every kind.
/// @return Test spec `demo`.
/// @throws None.
CommandSpec demo_spec()
{
    OptionSpec flag{.name = "all", .type = OptionType::Flag};
    OptionSpec jobs{
        .name = "jobs", .short_flag = 'j', .type = OptionType::Integer, .default_value = "4"};
    OptionSpec mode{.name = "mode",
                    .type = OptionType::Choice,
                    .default_value = "fast",
                    .choices = {"fast", "slow", "exact"}};
    OptionSpec list{.name = "feature",
                    .type = OptionType::List,
                    .default_value = "a,b",
                    .choices = {"a", "b", "c"}};
    OptionSpec wipe{.name = "wipe", .type = OptionType::Flag, .advanced = true, .dangerous = true};
    OptionSpec book{.name = "book",
                    .type = OptionType::Choice,
                    .choices = {"lfs", "mlfs"},
                    .config_key = std::string(alfs::core::kBaseBookKey),
                    .required = true};
    OptionSpec config{.name = "config",
                      .short_flag = 'c',
                      .type = OptionType::Path,
                      .default_value = "distro.toml",
                      .config_key = std::string(alfs::core::kConfigFileKey),
                      .advanced = true};
    OptionSpec target{.name = "target", .type = OptionType::Text, .positional = true};
    return {.name = "demo",
            .summary = "Demo command",
            .options = {flag, jobs, mode, list, wipe, book, config, target}};
}

/// @brief Checks which arguments are written for which values.
/// @throws std::runtime_error If a check fails.
void test_build_arguments()
{
    using alfs::core::build_command_arguments;
    const CommandSpec spec = demo_spec();
    // Defaults produce only the required option.
    std::vector<std::string> texts = {"", "4", "fast", "a, b", "", "lfs", "distro.toml", ""};
    require(build_command_arguments(spec, texts) == std::vector<std::string>{"--book", "lfs"},
            "default values leave only the required option");
    texts = {"true", "8", "exact", "c,a", "", "mlfs", "my.toml", "sda 1"};
    const std::vector<std::string> expected = {"--all", "--jobs",    "8",       "--mode",
                                               "exact", "--feature", "c,a",     "--book",
                                               "mlfs",  "--config",  "my.toml", "sda 1"};
    require(build_command_arguments(spec, texts) == expected,
            "changed values are written in option order, the positional last");
    // An emptied list is left out instead of passing an empty value.
    texts = {"", "4", "fast", "", "", "lfs", "distro.toml", ""};
    require(build_command_arguments(spec, texts) == std::vector<std::string>{"--book", "lfs"},
            "an emptied list is left out");
    bool threw = false;
    try
    {
        static_cast<void>(build_command_arguments(spec, {"only one"}));
    }
    catch (const std::invalid_argument &)
    {
        threw = true;
    }
    require(threw, "a wrong number of values is refused");
    require(alfs::core::cli_option_names(spec.options[1]) == "-j,--jobs",
            "an option with a short flag is named by both");
    require(alfs::core::cli_option_names(spec.options[0]) == "--all",
            "a flag without a short flag is named by its long name");
    require(alfs::core::cli_option_names(spec.options[7]) == "target",
            "a positional is named without dashes");
}

/// @brief Checks shell quoting of the displayed command line.
/// @throws std::runtime_error If a check fails.
void test_shell_quoting()
{
    using alfs::core::shell_quote;
    require(shell_quote("doctor") == "doctor", "a plain word is not quoted");
    require(shell_quote("--feature=core,image") == "--feature=core,image",
            "commas and equals signs are not quoted");
    require(shell_quote("") == "''", "an empty word is quoted");
    require(shell_quote("two words") == "'two words'", "a word with a space is quoted");
    require(shell_quote("it's") == "'it'\\''s'", "a single quote is escaped inside the quotes");
    require(shell_quote("$HOME") == "'$HOME'", "a dollar sign is quoted");
    require(alfs::core::format_command_line({"alfs-builder", "check", "-c", "my dir/d.toml"}) ==
                "alfs-builder check -c 'my dir/d.toml'",
            "the command line quotes only the words that need it");
}

/// @brief Checks value validation and the parsed-value accessors.
/// @throws std::runtime_error If a check fails.
void test_values()
{
    using alfs::core::validate_option_value;
    const CommandSpec spec = demo_spec();
    require(!validate_option_value(spec.options[1], "-3"),
            "an integer is accepted, even a negative one");
    require(validate_option_value(spec.options[1], "3x").has_value(),
            "a jobs value that is no number is refused");
    require(validate_option_value(spec.options[2], "medium").has_value(),
            "a value outside the choices is refused");
    require(!validate_option_value(spec.options[2], "slow"), "a listed choice is accepted");
    require(validate_option_value(spec.options[3], "d").has_value(),
            "a list item outside the choices is refused");
    require(validate_option_value(spec.options[5], "").has_value(),
            "a required option refuses an empty value");

    alfs::core::OptionValues values = alfs::core::OptionValues::defaults_of(spec);
    require(!values.flag("all"), "a flag is off by default");
    require(values.integer("jobs", 0) == 4, "the jobs default is parsed as an integer");
    require(values.text("mode") == "fast", "the mode default is read as text");
    require(values.list("feature") == std::vector<std::string>{"a", "b"},
            "the list default is split into its items");
    require(values.text("book").empty(), "the required book has no default");
    values.set("all", {"true"});
    values.set("jobs", {"many"});
    require(values.flag("all"), "a set flag is on");
    bool threw = false;
    try
    {
        static_cast<void>(values.integer("jobs", 0));
    }
    catch (const std::runtime_error &)
    {
        threw = true;
    }
    require(threw, "a jobs value that is no number throws when read");
    values.set("jobs", {});
    require(values.integer("jobs", 7) == 7, "an emptied integer gives the fallback");
    require(alfs::core::split_option_list(" core,, overlay fetch ") ==
                std::vector<std::string>{"core", "overlay", "fetch"},
            "split_option_list drops blanks and empty items");
}

/// @brief Checks the catalog: unique names, doctor features known to HostTools, config defaults.
/// @throws std::runtime_error If a check fails.
void test_catalog()
{
    std::set<std::string> names;
    for (const CommandSpec *spec : alfs::core::command_catalog())
    {
        require(names.insert(spec->name).second, "every command name in the catalog is unique");
        require(alfs::core::find_command_spec(spec->name) == spec,
                "every command is found by its name");
    }
    require(alfs::core::find_command_spec("nonexistent") == nullptr,
            "an unknown command is not found");
    // deploy writes onto a device: the target is required and, like --delete, confirmed.
    const CommandSpec &deploy = alfs::core::deploy_command_spec();
    require(alfs::core::find_command_spec("deploy") == &deploy, "deploy is in the catalog");
    const auto deploy_option = [&](const std::string &name)
    {
        for (const OptionSpec &option : deploy.options)
            if (option.name == name)
                return option;
        throw std::runtime_error("missing deploy option " + name);
    };
    require(deploy_option("to").required && deploy_option("to").dangerous,
            "deploy's --to is required and confirmed");
    require(deploy_option("delete").dangerous && deploy_option("force").dangerous &&
                deploy_option("allow-unmounted").dangerous && !deploy_option("dry-run").dangerous,
            "deploy's --delete, --force, and --allow-unmounted are confirmed, --dry-run is not");
    const CommandSpec &doctor = alfs::core::doctor_command_spec();
    require(doctor.name == "doctor", "the doctor spec is named doctor");
    for (const std::string &feature : doctor.options.at(0).choices)
    {
        static_cast<void>(alfs::runner::parse_tool_feature(feature)); // throws when unknown
    }

    alfs::core::DistroConfig config;
    const OptionSpec &book = alfs::core::check_command_spec().options.at(0);
    for (const auto &[profile, base] :
         std::vector<std::pair<std::string, std::string>>{{"lfs", "lfs"},
                                                          {"blfs-lfs", "lfs"},
                                                          {"mlfs", "mlfs"},
                                                          {"glfs", "mlfs"},
                                                          {"slfs-mlfs", "mlfs"}})
    {
        config.profile = profile;
        require(alfs::core::config_option_default(book, config, "x.toml") == base,
                "the base book follows the configured profile");
    }
    const OptionSpec &config_option = alfs::core::fetch_command_spec().options.at(0);
    require(alfs::core::config_option_default(config_option, config, "x.toml") == "x.toml",
            "--config defaults to the configuration file in use");
    require(!alfs::core::config_option_default(doctor.options.at(1), config, "x.toml"),
            "doctor's features have no configuration default");

    const CommandSpec &plan = alfs::core::plan_command_spec();
    require(alfs::core::find_command_spec("plan") == &plan, "plan is in the catalog");
    require(plan.options.at(0).name == "out" &&
                plan.options.at(0).default_value == alfs::core::kDefaultPlanDirectory,
            "plan's first option is --out with the default plan directory");
    const alfs::core::OptionValues plan_values = alfs::core::OptionValues::defaults_of(plan);
    require(plan_values.text("rules") == "rules/cycle_breakers.toml",
            "plan reads the shipped cycle breakers by default");
    require(!plan_values.flag("fetch-books"), "plan does not fetch books by default");
}

/// @brief Checks that `build` and `add` take tracking, packaging, and source cache defaults from
///        `distro.toml`.
/// @throws std::runtime_error If a check fails.
void test_build_and_add_config_defaults()
{
    alfs::core::DistroConfig config;
    config.track_method = "snapshot";
    config.package_format = "deb";
    config.package_dir = "/srv/packages";
    for (const std::string command : {"build", "add"})
    {
        const CommandSpec *spec = alfs::core::find_command_spec(command);
        require(spec != nullptr, "the command is in the catalog");
        const auto option = [spec](std::string_view name) -> const OptionSpec &
        {
            const auto found = std::ranges::find(spec->options, name, &OptionSpec::name);
            require(found != spec->options.end(), "the command has the option");
            return *found;
        };
        require(option("track-method").config_key == alfs::core::kTrackMethodKey,
                "--track-method follows the tracking configuration key");
        require(option("package-format").config_key == alfs::core::kPackageFormatKey,
                "--package-format follows the package format key");
        require(option("package-dir").config_key == alfs::core::kPackageDirKey,
                "--package-dir follows the package directory key");
        const OptionSpec &source_cache = option("source-cache-dir");
        require(source_cache.config_key == alfs::core::kSourceCacheKey && source_cache.advanced &&
                    source_cache.type == alfs::core::OptionType::Path,
                "--source-cache-dir is an advanced path that follows the source cache key");
        require(!alfs::core::config_option_default(source_cache, config, "x.toml"),
                "an unset source cache gives no default");
        require(alfs::core::config_option_default(option("track-method"), config, "x.toml") ==
                    "snapshot",
                "--track-method defaults to the configured snapshot");
        require(alfs::core::config_option_default(option("package-format"), config, "x.toml") ==
                    "deb",
                "--package-format defaults to the configured deb");
        require(alfs::core::config_option_default(option("package-dir"), config, "x.toml") ==
                    "/srv/packages",
                "--package-dir defaults to the configured directory");

        // The form shows them as configured and passes them on, as for other configured values.
        const alfs::tui::CommandForm form(*spec, config, "x.toml");
        for (std::size_t index = 0; index < spec->options.size(); ++index)
        {
            const std::string &name = spec->options[index].name;
            if (name == "track-method" || name == "package-format" || name == "package-dir")
                require(form.default_from_config(index) && !form.changed(index),
                        "a configured default fills the form unchanged");
        }
        const std::vector<std::string> arguments = form.arguments();
        const auto track = std::ranges::find(arguments, "--track-method");
        require(track != arguments.end() && *std::next(track) == "snapshot",
                "the configured tracking method is passed on");
        const auto packages = std::ranges::find(arguments, "--package-format");
        require(packages != arguments.end() && *std::next(packages) == "deb",
                "the configured package format is passed on");
    }
    config.source_cache_dir = "/srv/prefetched";
    for (const std::string command : {"build", "add"})
    {
        const CommandSpec *spec = alfs::core::find_command_spec(command);
        const auto found = std::ranges::find(spec->options, "source-cache-dir", &OptionSpec::name);
        require(alfs::core::config_option_default(*found, config, "x.toml") == "/srv/prefetched",
                "a configured source cache is the default of build and add");
    }
    config.package_format = "none";
    const CommandSpec *build = alfs::core::find_command_spec("build");
    const auto format = std::ranges::find(build->options, "package-format", &OptionSpec::name);
    require(!alfs::core::config_option_default(*format, config, "x.toml"),
            "package_format none gives no default");
}

/// @brief Checks the menu form: rows, defaults from the configuration, changes, and arguments.
/// @throws std::runtime_error If a check fails.
void test_form()
{
    using alfs::tui::FormRowKind;
    const CommandSpec spec = demo_spec();
    alfs::core::DistroConfig config;
    config.profile = "blfs-mlfs";
    alfs::tui::CommandForm form(spec, config, "other.toml");
    require(form.value(5) == "mlfs" && form.default_from_config(5) && !form.changed(5),
            "the book row takes mlfs from the configuration, unchanged");
    require(form.value(6) == "other.toml" && !form.changed(6),
            "the config row shows the configuration file in use, unchanged");
    // A configured default that differs from the CLI default is still passed on.
    require(form.arguments() ==
                std::vector<std::string>{"demo", "--book", "mlfs", "--config", "other.toml"},
            "configured defaults that differ from the CLI defaults are passed on");
    require(form.command_line("alfs-builder") ==
                "alfs-builder demo --book mlfs --config other.toml",
            "the command line shows the passed arguments");

    // Common rows: flag, jobs, mode, three list choices, book, target; then the fold and Run.
    std::vector<alfs::tui::FormRow> rows = form.rows();
    require(rows.size() == 10, "the form has its common rows, the fold, and Run");
    require(rows[3].kind == FormRowKind::ListChoice && rows[5].choice == 2,
            "a list option has one choice row per item");
    require(rows[8].kind == FormRowKind::AdvancedToggle && rows[9].kind == FormRowKind::Run,
            "the fold and Run come last");
    require(form.advanced_count() == 2, "two options are advanced");
    form.toggle_advanced();
    rows = form.rows();
    require(rows.size() == 12 && rows[9].option == 4 && rows[10].option == 6,
            "unfolding shows the advanced options");

    form.toggle_list_choice(3, 0);
    require(form.value(3) == "b" && form.changed(3), "toggling a list item changes the value");
    form.toggle_list_choice(3, 0);
    require(form.value(3) == "a,b" && !form.changed(3),
            "toggling it back restores the default"); // choice order is kept
    form.cycle_choice(2, -1);
    require(form.value(2) == "exact", "cycling backwards wraps to the last choice");
    form.cycle_choice(2, 1);
    require(form.value(2) == "fast", "cycling forward wraps to the first choice");
    require(form.set_value(1, "x").has_value() && form.value(1) == "4",
            "an invalid value is refused and the value kept");
    require(!form.set_value(1, "12") && form.changed(1),
            "a valid value is set and marked as changed");
    require(form.set_value(3, "a, d").has_value(), "a list item outside the choices is refused");

    require(!form.dangerous(), "the form is not dangerous by default");
    form.toggle_flag(4);
    require(form.dangerous(), "a dangerous flag makes the form dangerous");
    form.reset_all();
    require(!form.dangerous() && !form.changed(1),
            "reset_all clears the dangerous flag and the changes");
    require(!form.validation_error(), "a reset form has no validation error");
    require(!form.set_value(5, "lfs") && form.changed(5),
            "a book value is set and marked as changed");
    require(form.set_value(5, "").has_value(),
            "an empty value for a required option is refused"); // required

    // New configuration defaults reach untouched options; changed values stay.
    form.reset_all();
    require(form.reads_config_file("other.toml") && !form.reads_config_file("distro.toml"),
            "the form reads the configuration file it was given");
    require(!form.set_value(1, "6"), "the jobs value is set");
    config.profile = "lfs";
    config.jobs = 2;
    form.refresh_defaults(config, "moved.toml");
    require(form.value(5) == "lfs" && !form.changed(5),
            "new configuration defaults reach an untouched option");
    require(form.value(6) == "moved.toml" && form.reads_config_file("moved.toml"),
            "a new configuration file reaches the config row");
    require(form.value(1) == "6" && form.changed(1), "a changed value stays after new defaults");
}

/// @brief Runs a shell command and captures what it prints (both streams).
/// @param command Shell command.
/// @param output Receives the output.
/// @return Exit status of the command.
/// @throws None.
int run_captured(const std::string &command, std::string &output)
{
    output.clear();
    FILE *pipe = ::popen((command + " 2>&1").c_str(), "r");
    if (pipe == nullptr)
        return -1;
    std::array<char, 4096> buffer{};
    while (std::fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) != nullptr)
        output += buffer.data();
    const int status = ::pclose(pipe);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/// @brief Checks how commands treat a missing configuration file.
///
/// @details A missing default `distro.toml` means defaults, but a file named
/// with `--config` must exist; and `build --build-tree` is honored without any
/// configuration file.
///
/// @throws std::runtime_error If a check fails.
void test_config_option()
{
    const std::filesystem::path directory =
        alfs::test::make_temp_dir("alfs-test-command-spec-config");
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    const std::string cd = "cd '" + directory.string() + "' && ";
    const std::string builder = std::string(ALFS_BUILDER_PATH);
    std::string output;
    for (const std::string command : {"build --dry-run --skip-tool-check", "fetch", "prefetch",
                                      "check --book lfs", "status", "image --dry-run"})
    {
        require(run_captured(std::format("{}{} {} --config typo.toml", cd, builder, command),
                             output) != 0,
                "a missing --config file fails the command");
        require(output.find("typo.toml does not exist") != std::string::npos,
                "the error names the missing configuration file");
    }
    // Without distro.toml, --build-tree still applies: disk needs a directory.
    require(run_captured(cd + builder +
                             " build --dry-run --skip-tool-check --build-tree disk --plan missing",
                         output) != 0,
            "build --build-tree disk applies without a distro.toml");
    require(output.find("needs a fast disk directory") != std::string::npos,
            "disk without a directory is refused");
    std::filesystem::remove_all(directory);
}

/// @brief Checks that `build` refuses a base-system plan without a root password.
/// @throws std::runtime_error If a file cannot be written or a check fails.
void test_root_password_required()
{
    const alfs::test::TempDir directory("alfs-test-command-spec-root");
    alfs::core::BuildPlan plan;
    plan.nodes["lfs:shadow"].node_id = "lfs:shadow";
    plan.nodes["lfs:shadow"].book = alfs::core::BookSource::LFS;
    plan.execution_order = {"lfs:shadow"};
    alfs::core::save_build_plan(plan, directory.path() / "plan.json");
    std::ofstream(directory.path() / "distro.toml") << "[distro]\nprofile = \"lfs\"\n";
    const std::string builder = "cd '" + directory.path().string() + "' && " +
                                std::string(ALFS_BUILDER_PATH) +
                                " build --skip-tool-check --plan plan.json --rootfs rootfs";
    std::string output;
    require(run_captured(builder, output) != 0,
            "a base-system plan without a root password fails build");
    require(output.find("no root password is set") != std::string::npos,
            "the failure says no root password is set");
    require(!std::filesystem::exists(directory.path() / "rootfs"),
            "a refused build touches nothing");
    run_captured(builder + " --dry-run", output);
    require(output.find("Warning: The plan builds a new base system") != std::string::npos,
            "a dry run only warns about the missing root password");

    std::ofstream(directory.path() / "distro.toml")
        << "[distro]\nprofile = \"lfs\"\n[system]\nroot_password_hash = \"$6$saltsalt$"
        << std::string(86, 'a') << "\"\n";
    run_captured(builder + " --dry-run", output);
    require(output.find("no root password is set") == std::string::npos,
            "a configured root password hash satisfies build");
    require(output.find("Invalid") == std::string::npos, "the configured hash is accepted");
}

/// @brief Runs `alfs-builder --events <file> doctor` and checks the event file.
/// @throws std::runtime_error If a check fails.
void test_cli_events()
{
    const std::filesystem::path directory = alfs::test::make_temp_dir("alfs-test-command-spec");
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    const std::filesystem::path events = directory / "events.jsonl";
    const std::string command = std::string(ALFS_BUILDER_PATH) + " --events " + events.string() +
                                " doctor --no-probe --feature core > /dev/null";
    const int status = std::system(command.c_str());
    require(WIFEXITED(status), "doctor exits normally");
    std::ifstream input(events);
    std::vector<nlohmann::json> parsed;
    for (std::string line; std::getline(input, line);)
    {
        const std::optional<nlohmann::json> event = alfs::runner::parse_event_line(line);
        require(event && (*event)["v"] == alfs::runner::kEventSchemaVersion,
                "every event line parses and has the schema version");
        parsed.push_back(*event);
    }
    require(parsed.size() >= 3, "doctor writes its start, steps, and finish");
    require(parsed.front()["event"] == "started" && parsed.front()["command"] == "doctor",
            "the first event is started for doctor");
    require(parsed.front()["version"] == std::string(alfs::core::tool_version()),
            "the started event has the tool version");
    require(parsed[1]["event"] == "step" && parsed[1]["id"].get<std::string>().starts_with("core/"),
            "the second event is a core step");
    require(parsed.back()["event"] == "finished", "the last event is finished");
    require(parsed.back()["exit_code"] == WEXITSTATUS(status),
            "the finished event has the exit code");

    // A bad target is a fatal error, and an invalid choice is rejected by CLI11.
    const std::string bad_fd =
        std::string(ALFS_BUILDER_PATH) + " --events fd:987 doctor 2>/dev/null";
    const int bad_fd_status = std::system(bad_fd.c_str());
    require(WIFEXITED(bad_fd_status) && WEXITSTATUS(bad_fd_status) == 1,
            "an invalid event descriptor fails with exit code 1");
    const std::string bad_feature =
        std::string(ALFS_BUILDER_PATH) + " doctor --feature bogus > /dev/null 2>&1";
    const int bad_feature_status = std::system(bad_feature.c_str());
    require(WIFEXITED(bad_feature_status) && WEXITSTATUS(bad_feature_status) != 0,
            "an unknown feature fails doctor");
    std::filesystem::remove_all(directory);
}

/// @brief Checks that `alfs-builder --version` prints the version without a subcommand.
/// @throws std::runtime_error If a check fails.
void test_cli_version()
{
    const std::string version(alfs::core::tool_version());
    require(!version.empty(), "the tool has a version");
    std::string output;
    require(run_captured(std::string(ALFS_BUILDER_PATH) + " --version", output) == 0,
            "--version succeeds without a subcommand");
    require(output == "alfs-builder " + version + "\n",
            "--version prints the program and the version");
    // Before the subcommand only: after it, --version is not an option of the subcommand.
    require(run_captured(std::string(ALFS_BUILDER_PATH) + " doctor --version", output) != 0,
            "--version after the subcommand is refused");
}

/// @brief Runs `alfs-builder fetch` against a local repository and checks its step events.
/// @throws std::runtime_error If a check fails.
void test_fetch_events()
{
    const std::filesystem::path directory =
        alfs::test::make_temp_dir("alfs-test-command-spec-fetch");
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    const std::filesystem::path origin = directory / "origin";
    const std::string git =
        "git -c user.name=alfs -c user.email=alfs@example.invalid -C '" + origin.string() + "' ";
    const std::string setup = "git init -q -b trunk '" + origin.string() + "' && " + git +
                              "commit -q --allow-empty -m one && " + git + "branch multilib";
    require(std::system(setup.c_str()) == 0, "the local origin repository is set up");
    std::ofstream(directory / "distro.toml")
        << "[books]\n"
        << "lfs_dir = '" << (directory / "lfs").string() << "'\nmlfs_dir = ''\n"
        << "blfs_dir = ''\nglfs_dir = ''\nslfs_dir = ''\nlfs_repo = '" << origin.string() << "'\n";
    const std::filesystem::path events = directory / "events.jsonl";
    const std::string command = std::string(ALFS_BUILDER_PATH) + " --events " + events.string() +
                                " fetch --config " + (directory / "distro.toml").string() +
                                " > /dev/null 2>&1";
    const int status = std::system(command.c_str());
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "fetch succeeds against the local repository");
    std::ifstream input(events);
    std::vector<nlohmann::json> steps;
    std::vector<nlohmann::json> progress;
    for (std::string line; std::getline(input, line);)
    {
        const std::optional<nlohmann::json> event = alfs::runner::parse_event_line(line);
        require(event.has_value(), "every event line parses");
        if ((*event)["event"] == "step")
        {
            steps.push_back(*event);
        }
        else if ((*event)["event"] == "progress")
        {
            progress.push_back(*event);
        }
    }
    require(steps.size() == 2 && steps[0]["id"] == "book/LFS" && steps[0]["status"] == "running",
            "fetch reports the book step running first");
    require(steps[1]["status"] == "ok", "the book step finishes ok");
    require(!progress.empty() && progress.back()["done"] == progress.back()["total"],
            "the progress events reach the total");
    require(std::filesystem::exists(directory / "lfs" / ".git"), "fetch clones the book");
    std::filesystem::remove_all(directory);
}
} // namespace

/// @brief Verifies `CommandSpec`, the command catalog, the menu form, and the `--events` option.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws None.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("config_option", test_config_option);
    cases.run("root_password_required", test_root_password_required);
    cases.run("build_arguments", test_build_arguments);
    cases.run("shell_quoting", test_shell_quoting);
    cases.run("values", test_values);
    cases.run("catalog", test_catalog);
    cases.run("build_and_add_config_defaults", test_build_and_add_config_defaults);
    cases.run("form", test_form);
    cases.run("cli_events", test_cli_events);
    cases.run("cli_version", test_cli_version);
    cases.run("fetch_events", test_fetch_events);
    return cases.finish();
}
