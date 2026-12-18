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
#include <cassert>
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

#include "TestTempDir.hpp"

namespace
{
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
/// @throws None.
void test_build_arguments()
{
    using alfs::core::build_command_arguments;
    const CommandSpec spec = demo_spec();
    // Defaults produce only the required option.
    std::vector<std::string> texts = {"", "4", "fast", "a, b", "", "lfs", "distro.toml", ""};
    assert((build_command_arguments(spec, texts) == std::vector<std::string>{"--book", "lfs"}));
    texts = {"true", "8", "exact", "c,a", "", "mlfs", "my.toml", "sda 1"};
    const std::vector<std::string> expected = {"--all", "--jobs",    "8",       "--mode",
                                               "exact", "--feature", "c,a",     "--book",
                                               "mlfs",  "--config",  "my.toml", "sda 1"};
    assert(build_command_arguments(spec, texts) == expected);
    // An emptied list is left out instead of passing an empty value.
    texts = {"", "4", "fast", "", "", "lfs", "distro.toml", ""};
    assert((build_command_arguments(spec, texts) == std::vector<std::string>{"--book", "lfs"}));
    bool threw = false;
    try
    {
        static_cast<void>(build_command_arguments(spec, {"only one"}));
    }
    catch (const std::invalid_argument &)
    {
        threw = true;
    }
    assert(threw);
    assert(alfs::core::cli_option_names(spec.options[1]) == "-j,--jobs");
    assert(alfs::core::cli_option_names(spec.options[0]) == "--all");
    assert(alfs::core::cli_option_names(spec.options[7]) == "target");
}

/// @brief Checks shell quoting of the displayed command line.
/// @throws None.
void test_shell_quoting()
{
    using alfs::core::shell_quote;
    assert(shell_quote("doctor") == "doctor");
    assert(shell_quote("--feature=core,image") == "--feature=core,image");
    assert(shell_quote("") == "''");
    assert(shell_quote("two words") == "'two words'");
    assert(shell_quote("it's") == "'it'\\''s'");
    assert(shell_quote("$HOME") == "'$HOME'");
    assert(alfs::core::format_command_line({"alfs-builder", "check", "-c", "my dir/d.toml"}) ==
           "alfs-builder check -c 'my dir/d.toml'");
}

/// @brief Checks value validation and the parsed-value accessors.
/// @throws None.
void test_values()
{
    using alfs::core::validate_option_value;
    const CommandSpec spec = demo_spec();
    assert(!validate_option_value(spec.options[1], "-3"));
    assert(validate_option_value(spec.options[1], "3x"));
    assert(validate_option_value(spec.options[2], "medium"));
    assert(!validate_option_value(spec.options[2], "slow"));
    assert(validate_option_value(spec.options[3], "d"));
    assert(validate_option_value(spec.options[5], ""));

    alfs::core::OptionValues values = alfs::core::OptionValues::defaults_of(spec);
    assert(!values.flag("all"));
    assert(values.integer("jobs", 0) == 4);
    assert(values.text("mode") == "fast");
    assert((values.list("feature") == std::vector<std::string>{"a", "b"}));
    assert(values.text("book").empty());
    values.set("all", {"true"});
    values.set("jobs", {"many"});
    assert(values.flag("all"));
    bool threw = false;
    try
    {
        static_cast<void>(values.integer("jobs", 0));
    }
    catch (const std::runtime_error &)
    {
        threw = true;
    }
    assert(threw);
    values.set("jobs", {});
    assert(values.integer("jobs", 7) == 7);
    assert((alfs::core::split_option_list(" core,, overlay fetch ") ==
            std::vector<std::string>{"core", "overlay", "fetch"}));
}

/// @brief Checks the catalog: unique names, doctor features known to HostTools, config defaults.
/// @throws None.
void test_catalog()
{
    std::set<std::string> names;
    for (const CommandSpec *spec : alfs::core::command_catalog())
    {
        assert(names.insert(spec->name).second);
        assert(alfs::core::find_command_spec(spec->name) == spec);
    }
    assert(alfs::core::find_command_spec("nonexistent") == nullptr);
    // deploy writes onto a device: the target is required and, like --delete, confirmed.
    const CommandSpec &deploy = alfs::core::deploy_command_spec();
    assert(alfs::core::find_command_spec("deploy") == &deploy);
    const auto deploy_option = [&](const std::string &name)
    {
        for (const OptionSpec &option : deploy.options)
            if (option.name == name)
                return option;
        throw std::runtime_error("missing deploy option " + name);
    };
    assert(deploy_option("to").required && deploy_option("to").dangerous);
    assert(deploy_option("delete").dangerous && deploy_option("force").dangerous &&
           deploy_option("allow-unmounted").dangerous && !deploy_option("dry-run").dangerous);
    const CommandSpec &doctor = alfs::core::doctor_command_spec();
    assert(doctor.name == "doctor");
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
        assert(alfs::core::config_option_default(book, config, "x.toml") == base);
    }
    const OptionSpec &config_option = alfs::core::fetch_command_spec().options.at(0);
    assert(alfs::core::config_option_default(config_option, config, "x.toml") == "x.toml");
    assert(!alfs::core::config_option_default(doctor.options.at(1), config, "x.toml"));

    const CommandSpec &plan = alfs::core::plan_command_spec();
    assert(alfs::core::find_command_spec("plan") == &plan);
    assert(plan.options.at(0).name == "out" &&
           plan.options.at(0).default_value == alfs::core::kDefaultPlanDirectory);
    const alfs::core::OptionValues plan_values = alfs::core::OptionValues::defaults_of(plan);
    assert(plan_values.text("rules") == "rules/cycle_breakers.toml");
    assert(!plan_values.flag("fetch-books"));
}

/// @brief Checks that `build` and `add` take tracking, packaging, and source cache defaults from
///        `distro.toml`.
/// @throws None.
void test_build_and_add_config_defaults()
{
    alfs::core::DistroConfig config;
    config.track_method = "snapshot";
    config.package_format = "deb";
    config.package_dir = "/srv/packages";
    for (const std::string command : {"build", "add"})
    {
        const CommandSpec *spec = alfs::core::find_command_spec(command);
        assert(spec != nullptr);
        const auto option = [spec](std::string_view name) -> const OptionSpec &
        {
            const auto found = std::ranges::find(spec->options, name, &OptionSpec::name);
            assert(found != spec->options.end());
            return *found;
        };
        assert(option("track-method").config_key == alfs::core::kTrackMethodKey);
        assert(option("package-format").config_key == alfs::core::kPackageFormatKey);
        assert(option("package-dir").config_key == alfs::core::kPackageDirKey);
        const OptionSpec &source_cache = option("source-cache-dir");
        assert(source_cache.config_key == alfs::core::kSourceCacheKey && source_cache.advanced &&
               source_cache.type == alfs::core::OptionType::Path);
        assert(!alfs::core::config_option_default(source_cache, config, "x.toml"));
        assert(alfs::core::config_option_default(option("track-method"), config, "x.toml") ==
               "snapshot");
        assert(alfs::core::config_option_default(option("package-format"), config, "x.toml") ==
               "deb");
        assert(alfs::core::config_option_default(option("package-dir"), config, "x.toml") ==
               "/srv/packages");

        // The form shows them as configured and passes them on, as for other configured values.
        const alfs::tui::CommandForm form(*spec, config, "x.toml");
        for (std::size_t index = 0; index < spec->options.size(); ++index)
        {
            const std::string &name = spec->options[index].name;
            if (name == "track-method" || name == "package-format" || name == "package-dir")
                assert(form.default_from_config(index) && !form.changed(index));
        }
        const std::vector<std::string> arguments = form.arguments();
        const auto track = std::ranges::find(arguments, "--track-method");
        assert(track != arguments.end() && *std::next(track) == "snapshot");
        const auto packages = std::ranges::find(arguments, "--package-format");
        assert(packages != arguments.end() && *std::next(packages) == "deb");
    }
    config.source_cache_dir = "/srv/prefetched";
    for (const std::string command : {"build", "add"})
    {
        const CommandSpec *spec = alfs::core::find_command_spec(command);
        const auto found = std::ranges::find(spec->options, "source-cache-dir", &OptionSpec::name);
        assert(alfs::core::config_option_default(*found, config, "x.toml") == "/srv/prefetched");
    }
    config.package_format = "none";
    const CommandSpec *build = alfs::core::find_command_spec("build");
    const auto format = std::ranges::find(build->options, "package-format", &OptionSpec::name);
    assert(!alfs::core::config_option_default(*format, config, "x.toml"));
}

/// @brief Checks the menu form: rows, defaults from the configuration, changes, and arguments.
/// @throws None.
void test_form()
{
    using alfs::tui::FormRowKind;
    const CommandSpec spec = demo_spec();
    alfs::core::DistroConfig config;
    config.profile = "blfs-mlfs";
    alfs::tui::CommandForm form(spec, config, "other.toml");
    assert(form.value(5) == "mlfs" && form.default_from_config(5) && !form.changed(5));
    assert(form.value(6) == "other.toml" && !form.changed(6));
    // A configured default that differs from the CLI default is still passed on.
    assert((form.arguments() ==
            std::vector<std::string>{"demo", "--book", "mlfs", "--config", "other.toml"}));
    assert(form.command_line("alfs-builder") ==
           "alfs-builder demo --book mlfs --config other.toml");

    // Common rows: flag, jobs, mode, three list choices, book, target; then the fold and Run.
    std::vector<alfs::tui::FormRow> rows = form.rows();
    assert(rows.size() == 10);
    assert(rows[3].kind == FormRowKind::ListChoice && rows[5].choice == 2);
    assert(rows[8].kind == FormRowKind::AdvancedToggle && rows[9].kind == FormRowKind::Run);
    assert(form.advanced_count() == 2);
    form.toggle_advanced();
    rows = form.rows();
    assert(rows.size() == 12 && rows[9].option == 4 && rows[10].option == 6);

    form.toggle_list_choice(3, 0);
    assert(form.value(3) == "b" && form.changed(3));
    form.toggle_list_choice(3, 0);
    assert(form.value(3) == "a,b" && !form.changed(3)); // choice order is kept
    form.cycle_choice(2, -1);
    assert(form.value(2) == "exact");
    form.cycle_choice(2, 1);
    assert(form.value(2) == "fast");
    assert(form.set_value(1, "x").has_value() && form.value(1) == "4");
    assert(!form.set_value(1, "12") && form.changed(1));
    assert(form.set_value(3, "a, d").has_value());

    assert(!form.dangerous());
    form.toggle_flag(4);
    assert(form.dangerous());
    form.reset_all();
    assert(!form.dangerous() && !form.changed(1));
    assert(!form.validation_error());
    assert(!form.set_value(5, "lfs") && form.changed(5));
    assert(form.set_value(5, "").has_value()); // required

    // New configuration defaults reach untouched options; changed values stay.
    form.reset_all();
    assert(form.reads_config_file("other.toml") && !form.reads_config_file("distro.toml"));
    assert(!form.set_value(1, "6"));
    config.profile = "lfs";
    config.jobs = 2;
    form.refresh_defaults(config, "moved.toml");
    assert(form.value(5) == "lfs" && !form.changed(5));
    assert(form.value(6) == "moved.toml" && form.reads_config_file("moved.toml"));
    assert(form.value(1) == "6" && form.changed(1));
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
/// @throws None.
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
        assert(run_captured(std::format("{}{} {} --config typo.toml", cd, builder, command),
                            output) != 0);
        assert(output.find("typo.toml does not exist") != std::string::npos);
    }
    // Without distro.toml, --build-tree still applies: disk needs a directory.
    assert(run_captured(cd + builder +
                            " build --dry-run --skip-tool-check --build-tree disk --plan missing",
                        output) != 0);
    assert(output.find("needs a fast disk directory") != std::string::npos);
    std::filesystem::remove_all(directory);
}

/// @brief Checks that `build` refuses a base-system plan without a root password.
/// @throws std::runtime_error If a file cannot be written.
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
    assert(run_captured(builder, output) != 0);
    assert(output.find("no root password is set") != std::string::npos);
    assert(!std::filesystem::exists(directory.path() / "rootfs") &&
           "a refused build touches nothing");
    run_captured(builder + " --dry-run", output);
    assert(output.find("Warning: The plan builds a new base system") != std::string::npos);

    std::ofstream(directory.path() / "distro.toml")
        << "[distro]\nprofile = \"lfs\"\n[system]\nroot_password_hash = \"$6$saltsalt$"
        << std::string(86, 'a') << "\"\n";
    run_captured(builder + " --dry-run", output);
    assert(output.find("no root password is set") == std::string::npos);
    assert(output.find("Invalid") == std::string::npos && "the configured hash is accepted");
}

/// @brief Runs `alfs-builder --events <file> doctor` and checks the event file.
/// @throws None.
void test_cli_events()
{
    const std::filesystem::path directory = alfs::test::make_temp_dir("alfs-test-command-spec");
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    const std::filesystem::path events = directory / "events.jsonl";
    const std::string command = std::string(ALFS_BUILDER_PATH) + " --events " + events.string() +
                                " doctor --no-probe --feature core > /dev/null";
    const int status = std::system(command.c_str());
    assert(WIFEXITED(status));
    std::ifstream input(events);
    std::vector<nlohmann::json> parsed;
    for (std::string line; std::getline(input, line);)
    {
        const std::optional<nlohmann::json> event = alfs::runner::parse_event_line(line);
        assert(event && (*event)["v"] == alfs::runner::kEventSchemaVersion);
        parsed.push_back(*event);
    }
    assert(parsed.size() >= 3);
    assert(parsed.front()["event"] == "started" && parsed.front()["command"] == "doctor");
    assert(parsed.front()["version"] == std::string(alfs::core::tool_version()));
    assert(parsed[1]["event"] == "step" && parsed[1]["id"].get<std::string>().starts_with("core/"));
    assert(parsed.back()["event"] == "finished");
    assert(parsed.back()["exit_code"] == WEXITSTATUS(status));

    // A bad target is a fatal error, and an invalid choice is rejected by CLI11.
    const std::string bad_fd =
        std::string(ALFS_BUILDER_PATH) + " --events fd:987 doctor 2>/dev/null";
    const int bad_fd_status = std::system(bad_fd.c_str());
    assert(WIFEXITED(bad_fd_status) && WEXITSTATUS(bad_fd_status) == 1);
    const std::string bad_feature =
        std::string(ALFS_BUILDER_PATH) + " doctor --feature bogus > /dev/null 2>&1";
    const int bad_feature_status = std::system(bad_feature.c_str());
    assert(WIFEXITED(bad_feature_status) && WEXITSTATUS(bad_feature_status) != 0);
    std::filesystem::remove_all(directory);
}

/// @brief Checks that `alfs-builder --version` prints the version without a subcommand.
/// @throws None.
void test_cli_version()
{
    const std::string version(alfs::core::tool_version());
    assert(!version.empty());
    std::string output;
    assert(run_captured(std::string(ALFS_BUILDER_PATH) + " --version", output) == 0);
    assert(output == "alfs-builder " + version + "\n");
    // Before the subcommand only: after it, --version is not an option of the subcommand.
    assert(run_captured(std::string(ALFS_BUILDER_PATH) + " doctor --version", output) != 0);
}

/// @brief Runs `alfs-builder fetch` against a local repository and checks its step events.
/// @throws None.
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
    assert(std::system(setup.c_str()) == 0);
    std::ofstream(directory / "distro.toml")
        << "[books]\n"
        << "lfs_dir = '" << (directory / "lfs").string() << "'\nmlfs_dir = ''\n"
        << "blfs_dir = ''\nglfs_dir = ''\nslfs_dir = ''\nlfs_repo = '" << origin.string() << "'\n";
    const std::filesystem::path events = directory / "events.jsonl";
    const std::string command = std::string(ALFS_BUILDER_PATH) + " --events " + events.string() +
                                " fetch --config " + (directory / "distro.toml").string() +
                                " > /dev/null 2>&1";
    const int status = std::system(command.c_str());
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    std::ifstream input(events);
    std::vector<nlohmann::json> steps;
    std::vector<nlohmann::json> progress;
    for (std::string line; std::getline(input, line);)
    {
        const std::optional<nlohmann::json> event = alfs::runner::parse_event_line(line);
        assert(event);
        if ((*event)["event"] == "step")
        {
            steps.push_back(*event);
        }
        else if ((*event)["event"] == "progress")
        {
            progress.push_back(*event);
        }
    }
    assert(steps.size() == 2 && steps[0]["id"] == "book/LFS" && steps[0]["status"] == "running");
    assert(steps[1]["status"] == "ok");
    assert(!progress.empty() && progress.back()["done"] == progress.back()["total"]);
    assert(std::filesystem::exists(directory / "lfs" / ".git"));
    std::filesystem::remove_all(directory);
}
} // namespace

/// @brief Verifies `CommandSpec`, the command catalog, the menu form, and the `--events` option.
///
/// @return Zero when all assertions pass.
/// @throws None.
int main()
{
    test_config_option();
    test_root_password_required();
    test_build_arguments();
    test_shell_quoting();
    test_values();
    test_catalog();
    test_build_and_add_config_defaults();
    test_form();
    test_cli_events();
    test_cli_version();
    test_fetch_events();
    std::cout << "All command spec tests passed!\n";
    return 0;
}
