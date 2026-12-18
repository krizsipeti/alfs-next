#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/core/Subprocess.hpp"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "TestTempDir.hpp"

namespace
{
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
/// @throws None.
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
    assert(loaded.name == "round-trip" && loaded.jobs == 3 && loaded.run_tests);
    assert(loaded.to_toml() == config.to_toml());
    std::ifstream input(path);
    const std::string written((std::istreambuf_iterator<char>(input)),
                              std::istreambuf_iterator<char>());
    assert(written == config.to_toml());
    std::filesystem::remove_all(directory);
}

/// @brief Checks which settings and rule-file changes change the hashes.
/// @throws None.
void test_hashes()
{
    const alfs::core::DistroConfig config;
    const std::string base = alfs::core::plan_config_hash(config);
    assert(base.size() == 64);
    alfs::core::DistroConfig image = config;
    image.image_output = "other.img";
    image.image_size = "64G";
    assert(alfs::core::plan_config_hash(image) == base); // the plan does not use [image]
    alfs::core::DistroConfig jobs = config;
    jobs.init_system = "sysvinit";
    assert(alfs::core::plan_config_hash(jobs) != base);

    const std::filesystem::path directory = scratch_directory("alfs-test-plan-inputs-rules");
    const std::filesystem::path rules = directory / "rules.toml";
    write_file(rules, "a = 1\n");
    const std::string first = alfs::core::plan_rules_hash({rules});
    assert(alfs::core::plan_rules_hash({rules}) == first);
    write_file(rules, "a = 2\n");
    assert(alfs::core::plan_rules_hash({rules}) != first);
    assert(alfs::core::plan_rules_hash({directory / "missing.toml"}) !=
           alfs::core::plan_rules_hash({}));
    std::filesystem::remove_all(directory);
}

/// @brief Checks the freshness states: missing, unknown, fresh, and the stale reasons.
/// @throws None.
void test_freshness()
{
    const std::filesystem::path directory = scratch_directory("alfs-test-plan-inputs-fresh");
    const std::filesystem::path plan_dir = directory / "plan";
    const std::filesystem::path rules = directory / "rules.toml";
    write_file(rules, "a = 1\n");
    alfs::core::DistroConfig config;
    const std::map<std::string, std::string> books = {{"lfs", std::string(40, 'a')}};
    assert(alfs::core::check_plan_freshness(plan_dir, config, books).state == PlanState::Missing);

    alfs::core::BuildPlan plan;
    plan.warnings = {"one warning"};
    alfs::core::save_build_plan(plan, plan_dir);
    alfs::core::PlanFreshness freshness = alfs::core::check_plan_freshness(plan_dir, config, books);
    assert(freshness.state == PlanState::Untracked && freshness.warnings.size() == 1);
    assert(alfs::core::plan_state_name(freshness.state) == "unknown");

    plan.book_revisions = books;
    plan.config_hash = alfs::core::plan_config_hash(config);
    plan.rule_files = {rules.string()};
    plan.rules_hash = alfs::core::plan_rules_hash({rules});
    alfs::core::save_build_plan(plan, plan_dir);
    freshness = alfs::core::check_plan_freshness(plan_dir, config, books);
    assert(freshness.state == PlanState::Fresh && freshness.reasons.empty());

    config.init_system = "sysvinit";
    write_file(rules, "a = 2\n");
    const std::map<std::string, std::string> moved = {{"lfs", std::string(40, 'b')},
                                                      {"blfs", std::string(40, 'c')}};
    freshness = alfs::core::check_plan_freshness(plan_dir, config, moved);
    assert(freshness.state == PlanState::Stale && freshness.reasons.size() == 4);
    assert(freshness.reasons[0] == "distro.toml changed");
    assert(freshness.reasons[1] == "rule files changed");
    freshness = alfs::core::check_plan_freshness(plan_dir, alfs::core::DistroConfig{}, {});
    assert(freshness.reasons.back() == "lfs book checkout is gone");

    write_file(plan_dir / "manifest.json", "{ not json");
    freshness = alfs::core::check_plan_freshness(plan_dir, config, books);
    assert(freshness.state == PlanState::Unreadable && !freshness.reasons.empty());
    std::filesystem::remove_all(directory);
}
/// @brief Checks that shipped rules are found outside the source tree and a missing one fails.
/// @throws None.
void test_rules_location()
{
    const std::filesystem::path previous = std::filesystem::current_path();
    const std::filesystem::path directory = scratch_directory("alfs-test-plan-inputs-cwd");
    std::filesystem::current_path(directory);
    const std::string shipped = alfs::core::locate_rules_file("rules/optional_flags.toml");
    assert(std::filesystem::path(shipped).is_absolute());
    assert(std::filesystem::is_regular_file(shipped));
    assert(alfs::core::require_rules_file("rules/cycle_breakers.toml")
               .ends_with("rules/cycle_breakers.toml"));

    std::filesystem::create_directories(directory / "rules");
    write_file(directory / "rules" / "optional_flags.toml", "# local\n");
    assert(alfs::core::locate_rules_file("rules/optional_flags.toml") ==
           (directory / "rules" / "optional_flags.toml").string());

    assert(alfs::core::locate_rules_file("rules/missing.toml") == "rules/missing.toml");
    bool rejected = false;
    try
    {
        (void)alfs::core::require_rules_file("rules/missing.toml");
    }
    catch (const std::runtime_error &)
    {
        rejected = true;
    }
    assert(rejected);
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
    assert(result.exit_code == 0 && "an installed program never reads the source tree's rules");
}

} // namespace

/// @brief Verifies the plan input hashes and the plan freshness check.
///
/// @param argc Number of arguments.
/// @param argv `--outside-build-tree` when run as the copy of test_rules_outside_build_tree.
/// @return Zero when all assertions pass.
/// @throws None.
int main(int argc, char **argv)
{
    if (argc == 2 && argv[1] == kOutsideBuildTreeOption)
        return check_rules_outside_build_tree();
    test_to_toml();
    test_hashes();
    test_freshness();
    test_rules_location();
    test_rules_outside_build_tree();
    std::cout << "All plan input tests passed!\n";
    return 0;
}
