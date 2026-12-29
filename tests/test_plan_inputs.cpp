#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/core/Subprocess.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

using alfs::core::PlanState;

/// @brief Creates an empty scratch directory.
/// @param name Directory name below the temporary directory.
/// @return Directory path.
/// @throws std::filesystem::filesystem_error If it cannot be created.
std::filesystem::path scratch_directory(const std::string &name)
{
    const std::filesystem::path directory = alfs::test::make_temp_dir(name);
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    return directory;
}

/// @brief Writes a text file.
/// @param path File path.
/// @param text Content.
/// @throws None.
void write_file(const std::filesystem::path &path, const std::string &text)
{
    std::ofstream(path) << text;
}

/// @brief Checks that `to_toml` is what `save_to_file` writes and that it loads back.
/// @throws std::runtime_error If a check fails.
void test_to_toml()
{
    const std::filesystem::path directory = scratch_directory("alfs-test-plan-inputs-toml");
    alfs::core::DistroConfig config;
    config.name = "round-trip";
    config.jobs = 3;
    config.test_level = "critical";
    const std::string path = (directory / "distro.toml").string();
    config.save_to_file(path);
    const alfs::core::DistroConfig loaded = alfs::core::DistroConfig::load_from_file(path);
    require(loaded.name == "round-trip" && loaded.jobs == 3 && loaded.run_tests,
            "to_toml loads back with its name, jobs, and run_tests");
    require(loaded.to_toml() == config.to_toml(), "the loaded configuration serializes the same");
    std::ifstream input(path);
    const std::string written((std::istreambuf_iterator<char>(input)),
                              std::istreambuf_iterator<char>());
    require(written == config.to_toml(), "save_to_file writes what to_toml gives");
    std::filesystem::remove_all(directory);
}

/// @brief Checks which settings and rule-file changes change the hashes.
/// @throws std::runtime_error If a check fails.
void test_hashes()
{
    const alfs::core::DistroConfig config;
    const std::string base = alfs::core::plan_config_hash(config);
    require(base.size() == 64, "plan_config_hash is a SHA-256 hex digest");
    alfs::core::DistroConfig image = config;
    image.image_output = "other.img";
    image.image_size = "64G";
    require(alfs::core::plan_config_hash(image) == base,
            "[image] settings leave the config hash alone"); // the plan does not use [image]
    alfs::core::DistroConfig jobs = config;
    jobs.init_system = "sysvinit";
    require(alfs::core::plan_config_hash(jobs) != base,
            "a changed init system changes the config hash");

    // The custom hash covers the custom packages alone; the distro hash leaves them out.
    const std::filesystem::path custom_directory =
        scratch_directory("alfs-test-plan-inputs-custom");
    const std::filesystem::path custom_file = custom_directory / "custom.toml";
    write_file(custom_file, "[[package]]\nid = \"tool\"\ncommands = [\"make\"]\n");
    const std::string empty_custom = alfs::core::plan_custom_hash(config);
    require(empty_custom.size() == 64, "plan_custom_hash is a SHA-256 hex digest");
    alfs::core::DistroConfig with_custom = config;
    with_custom.custom_file = custom_file.string();
    require(alfs::core::plan_custom_hash(with_custom) != empty_custom,
            "a custom file changes the custom hash");
    alfs::core::DistroConfig other_settings = with_custom;
    other_settings.init_system = "sysvinit";
    require(alfs::core::plan_custom_hash(other_settings) ==
                alfs::core::plan_custom_hash(with_custom),
            "the custom hash leaves the other settings alone");
    require(alfs::core::plan_distro_hash(with_custom) == alfs::core::plan_distro_hash(config),
            "the distro hash leaves the custom packages alone");
    require(alfs::core::plan_distro_hash(with_custom) !=
                alfs::core::plan_config_hash(with_custom),
            "the distro hash differs from the full config hash");
    require(alfs::core::plan_distro_hash(other_settings) !=
                alfs::core::plan_distro_hash(with_custom),
            "a changed init system changes the distro hash");
    std::filesystem::remove_all(custom_directory);

    const std::filesystem::path directory = scratch_directory("alfs-test-plan-inputs-rules");
    const std::filesystem::path rules = directory / "rules.toml";
    write_file(rules, "a = 1\n");
    const std::string first = alfs::core::plan_rules_hash({rules});
    require(alfs::core::plan_rules_hash({rules}) == first,
            "an unchanged rule file keeps the rules hash");
    write_file(rules, "a = 2\n");
    require(alfs::core::plan_rules_hash({rules}) != first,
            "an edited rule file changes the rules hash");
    require(alfs::core::plan_rules_hash({directory / "missing.toml"}) !=
                alfs::core::plan_rules_hash({}),
            "a missing rule file still counts in the rules hash");
    std::filesystem::remove_all(directory);
}

/// @brief Checks the freshness states: missing, unknown, fresh, and the stale reasons.
/// @throws std::runtime_error If a check fails.
void test_freshness()
{
    const std::filesystem::path directory = scratch_directory("alfs-test-plan-inputs-fresh");
    const std::filesystem::path plan_dir = directory / "plan";
    const std::filesystem::path rules = directory / "rules.toml";
    write_file(rules, "a = 1\n");
    alfs::core::DistroConfig config;
    const std::map<std::string, std::string> books = {{"lfs", std::string(40, 'a')}};
    require(alfs::core::check_plan_freshness(plan_dir, config, books).state == PlanState::Missing,
            "a plan that was never saved is missing");

    alfs::core::BuildPlan plan;
    plan.warnings = {"one warning"};
    alfs::core::save_build_plan(plan, plan_dir);
    alfs::core::PlanFreshness freshness = alfs::core::check_plan_freshness(plan_dir, config, books);
    require(freshness.state == PlanState::Untracked && freshness.warnings.size() == 1,
            "a plan without input hashes is untracked and keeps its warning");
    require(alfs::core::plan_state_name(freshness.state) == "unknown",
            "an untracked plan is shown as unknown");

    plan.book_revisions = books;
    plan.config_hash = alfs::core::plan_config_hash(config);
    plan.rule_files = {rules.string()};
    plan.rules_hash = alfs::core::plan_rules_hash({rules});
    alfs::core::save_build_plan(plan, plan_dir);
    freshness = alfs::core::check_plan_freshness(plan_dir, config, books);
    require(freshness.state == PlanState::Fresh && freshness.reasons.empty(),
            "a plan whose inputs match is fresh");

    config.init_system = "sysvinit";
    write_file(rules, "a = 2\n");
    const std::map<std::string, std::string> moved = {{"lfs", std::string(40, 'b')},
                                                      {"blfs", std::string(40, 'c')}};
    freshness = alfs::core::check_plan_freshness(plan_dir, config, moved);
    require(freshness.state == PlanState::Stale && freshness.reasons.size() == 4,
            "changed settings, rules, and books give four stale reasons");
    require(freshness.reasons[0] == "distro.toml changed",
            "the first stale reason is the changed distro.toml");
    require(freshness.reasons[1] == "rule files changed",
            "the second stale reason is the changed rule files");
    freshness = alfs::core::check_plan_freshness(plan_dir, alfs::core::DistroConfig{}, {});
    require(freshness.reasons.back() == "lfs book checkout is gone",
            "a book checkout that is gone is a stale reason");

    // The custom packages file and its lock are named when only they changed.
    const std::filesystem::path custom_plan_dir = directory / "custom-plan";
    const std::filesystem::path custom_file = directory / "custom.toml";
    write_file(custom_file, "[[package]]\nid = \"tool\"\ncommands = [\"make\"]\n");
    alfs::core::DistroConfig custom_config;
    custom_config.custom_file = custom_file.string();
    alfs::core::BuildPlan custom_plan;
    custom_plan.book_revisions = books;
    custom_plan.config_hash = alfs::core::plan_config_hash(custom_config);
    custom_plan.distro_hash = alfs::core::plan_distro_hash(custom_config);
    custom_plan.custom_hash = alfs::core::plan_custom_hash(custom_config);
    custom_plan.rule_files = {rules.string()};
    custom_plan.rules_hash = alfs::core::plan_rules_hash({rules});
    alfs::core::save_build_plan(custom_plan, custom_plan_dir);
    freshness = alfs::core::check_plan_freshness(custom_plan_dir, custom_config, books);
    require(freshness.state == PlanState::Fresh && freshness.reasons.empty(),
            "a plan over a custom packages file is fresh");
    write_file(custom_file, "[[package]]\nid = \"tool\"\ncommands = [\"make all\"]\n");
    freshness = alfs::core::check_plan_freshness(custom_plan_dir, custom_config, books);
    require(freshness.reasons.size() == 1 && freshness.reasons[0] == "the custom packages changed",
            "a changed custom packages file is named as such");
    write_file(custom_file, "[[package]]\nid = \"tool\"\ncommands = [\"make\"]\n");
    custom_config.init_system = "sysvinit";
    freshness = alfs::core::check_plan_freshness(custom_plan_dir, custom_config, books);
    require(freshness.reasons.size() == 1 && freshness.reasons[0] == "distro.toml changed",
            "a changed distro.toml alone is named as such");
    write_file(custom_file, "[[package]]\nid = \"tool\"\ncommands = [\"make all\"]\n");
    freshness = alfs::core::check_plan_freshness(custom_plan_dir, custom_config, books);
    require(freshness.reasons.size() == 2 && freshness.reasons[0] == "distro.toml changed" &&
                freshness.reasons[1] == "the custom packages changed",
            "a change of both names both");
    // A plan without the separate hashes keeps the old wording.
    write_file(custom_file, "[[package]]\nid = \"tool\"\ncommands = [\"make\"]\n");
    custom_config.init_system = "systemd";
    alfs::core::BuildPlan old_plan;
    old_plan.book_revisions = books;
    old_plan.config_hash = alfs::core::plan_config_hash(custom_config);
    old_plan.rule_files = {rules.string()};
    old_plan.rules_hash = alfs::core::plan_rules_hash({rules});
    alfs::core::save_build_plan(old_plan, directory / "old-plan");
    write_file(custom_file, "[[package]]\nid = \"tool\"\ncommands = [\"make all\"]\n");
    freshness = alfs::core::check_plan_freshness(directory / "old-plan", custom_config, books);
    require(freshness.reasons.size() == 1 && freshness.reasons[0] == "distro.toml changed",
            "an old plan keeps the old wording");

    write_file(plan_dir / "manifest.json", "{ not json");
    freshness = alfs::core::check_plan_freshness(plan_dir, config, books);
    require(freshness.state == PlanState::Unreadable && !freshness.reasons.empty(),
            "a damaged manifest makes the plan unreadable, with a reason");
    std::filesystem::remove_all(directory);
}
/// @brief Checks that shipped rules are found outside the source tree and a missing one fails.
/// @throws std::runtime_error If a check fails.
void test_rules_location()
{
    const std::filesystem::path previous = std::filesystem::current_path();
    const std::filesystem::path directory = scratch_directory("alfs-test-plan-inputs-cwd");
    std::filesystem::current_path(directory);
    const std::string shipped = alfs::core::locate_rules_file("rules/optional_flags.toml");
    require(std::filesystem::path(shipped).is_absolute(),
            "shipped rules are found by an absolute path from another directory");
    require(std::filesystem::is_regular_file(shipped), "the shipped rules file is found");
    require(alfs::core::require_rules_file("rules/cycle_breakers.toml")
                .ends_with("rules/cycle_breakers.toml"),
            "require_rules_file finds the shipped cycle breakers");

    std::filesystem::create_directories(directory / "rules");
    write_file(directory / "rules" / "optional_flags.toml", "# local\n");
    require(alfs::core::locate_rules_file("rules/optional_flags.toml") ==
                (directory / "rules" / "optional_flags.toml").string(),
            "a local copy of a rules file is preferred");

    require(alfs::core::locate_rules_file("rules/missing.toml") == "rules/missing.toml",
            "a missing rules file is returned as written");
    bool rejected = false;
    try
    {
        (void)alfs::core::require_rules_file("rules/missing.toml");
    }
    catch (const std::runtime_error &)
    {
        rejected = true;
    }
    require(rejected, "require_rules_file rejects a missing file");
    std::filesystem::current_path(previous);
    std::filesystem::remove_all(directory);
}

/// @brief Option that makes this test program check the rules lookup of a copy outside the
///        build tree (see test_rules_outside_build_tree).
constexpr std::string_view kOutsideBuildTreeOption = "--outside-build-tree";

/// @brief Run by the copy of this program outside the build tree: the shipped rules must not
///        be taken from the source tree there.
/// @return Zero when the source tree was not used.
/// @throws None.
int check_rules_outside_build_tree()
{
    const std::string located = alfs::core::locate_rules_file("rules/optional_flags.toml");
    const bool from_source_tree =
        alfs::core::is_same_or_below(alfs::core::normal_path(located), ALFS_TEST_SOURCE_DIR);
    std::cout << located << '\n';
    return from_source_tree ? 1 : 0;
}

/// @brief Checks that only a program in the build tree falls back to the source tree's rules.
///
/// @details This program finds the shipped rules from another working
/// directory through that fallback (test_rules_location); a copy of it in a
/// temporary directory, like an installed program, must not.
///
/// @throws std::filesystem::filesystem_error If the copy cannot be made.
/// @throws std::runtime_error If a check fails.
void test_rules_outside_build_tree()
{
    if (!ALFS_TEST_SOURCE_TREE_RULES)
        return;
    const alfs::test::TempDir directory("alfs-test-plan-inputs-installed");
    std::filesystem::create_directories(directory.path() / "bin");
    const std::filesystem::path copy = directory.path() / "bin" / "test_plan_inputs";
    std::filesystem::copy_file(std::filesystem::read_symlink("/proc/self/exe"), copy);
    alfs::core::SubprocessRequest request;
    request.argv = {copy.string(), std::string(kOutsideBuildTreeOption)};
    request.working_directory = directory.path();
    const alfs::core::SubprocessResult result = alfs::core::run_subprocess(request);
    require(result.exit_code == 0, "an installed program never reads the source tree's rules");
}

} // namespace

/// @brief Verifies the plan input hashes and the plan freshness check.
///
/// @param argc Number of arguments.
/// @param argv `--outside-build-tree` when run as the copy of test_rules_outside_build_tree;
///             otherwise case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    if (argc == 2 && argv[1] == kOutsideBuildTreeOption)
        return check_rules_outside_build_tree();
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("to_toml", test_to_toml);
    cases.run("hashes", test_hashes);
    cases.run("freshness", test_freshness);
    cases.run("rules_location", test_rules_location);
    cases.run("rules_outside_build_tree", test_rules_outside_build_tree);
    return cases.finish();
}
