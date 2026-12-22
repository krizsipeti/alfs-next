#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/tui/CommandForm.hpp"
#include "alfs/tui/SavedDefaults.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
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

/// @brief Checks which configuration keys can be written, and their labels.
/// @throws std::runtime_error If a key is mapped wrongly.
void test_setting_labels()
{
    require(alfs::core::config_setting_label(alfs::core::kJobsKey) == "[distro] jobs", "jobs");
    require(alfs::core::config_setting_label("build.package_dir") == "[build] package_dir",
            "package_dir");
    require(alfs::core::config_setting_label(alfs::core::kTrackMethodKey) == "[build] track_method",
            "track_method");
    require(alfs::core::config_setting_label(alfs::core::kPackageFormatKey) ==
                "[build] package_format",
            "package_format");
    require(alfs::core::config_setting_label("image.boot_mode") == "[image] boot_mode",
            "boot mode");
    require(!alfs::core::config_setting_label("image.nonsense"), "an unknown image key");
    require(!alfs::core::config_setting_label(alfs::core::kConfigFileKey), "config_file");
    require(!alfs::core::config_setting_label(alfs::core::kBaseBookKey), "the base book");
    require(!alfs::core::config_setting_label(""), "no key");
}

/// @brief Checks the destinations, the store round trip, and the form defaults.
/// @throws std::runtime_error If a value goes to the wrong place or is lost.
void test_store_and_forms()
{
    const alfs::core::DistroConfig config;
    alfs::tui::CommandForm form(alfs::core::build_command_spec(), config, "distro.toml");
    require(alfs::tui::plan_default_changes(form).empty(), "nothing changed");
    require(!form.set_value(index_of(form, "jobs"), "3"), "jobs");
    form.toggle_flag(index_of(form, "resume"));
    const std::vector<alfs::tui::DefaultChange> changes = alfs::tui::plan_default_changes(form);
    require(changes.size() == 2 && changes[0].option == "jobs" &&
                changes[0].setting == "[distro] jobs" && changes[1].option == "resume" &&
                changes[1].config_key.empty() && changes[1].value == "true",
            "jobs goes to distro.toml, --resume to the menu's file");

    const std::filesystem::path directory = alfs::test::make_temp_dir("alfs-saved");
    std::filesystem::remove_all(directory);
    alfs::tui::SavedDefaults saved = alfs::tui::load_saved_defaults(directory);
    alfs::tui::merge_saved_defaults(saved, form, changes);
    alfs::tui::save_saved_defaults(directory, saved);
    saved = alfs::tui::load_saved_defaults(directory);
    require(saved.size() == 1 && saved["build"].size() == 1 && saved["build"]["resume"] == "true",
            "only --resume is stored");

    alfs::tui::CommandForm fresh(alfs::core::build_command_spec(), config, "distro.toml");
    fresh.set_saved_defaults(saved["build"], config, "distro.toml");
    const std::size_t resume = index_of(fresh, "resume");
    require(fresh.value(resume) == "true" && !fresh.changed(resume) && fresh.default_saved(resume),
            "a saved default is the form default");
    fresh.set_saved_defaults({}, config, "distro.toml");
    require(fresh.value(resume).empty() && !fresh.default_saved(resume),
            "dropping it falls back to the command-line default");

    form.toggle_flag(index_of(form, "resume"));
    alfs::tui::CommandForm back(alfs::core::build_command_spec(), config, "distro.toml");
    back.set_saved_defaults(saved["build"], config, "distro.toml");
    back.toggle_flag(index_of(back, "resume"));
    alfs::tui::merge_saved_defaults(saved, back, alfs::tui::plan_default_changes(back));
    require(!saved.contains("build"), "saving the command-line default removes the entry");

    std::ofstream(directory / "defaults.json") << "{broken";
    require(alfs::tui::load_saved_defaults(directory).empty(), "a broken file applies nothing");
    std::filesystem::remove_all(directory);
}

/// @brief A defaults file that cannot be written is an error, not a silent loss.
/// @throws std::runtime_error If the failure goes unnoticed or leaves a temporary file.
void test_failed_save()
{
    const alfs::test::TempDir directory("alfs-saved-failed");
    // A directory where the file belongs: the new file cannot take its name.
    std::filesystem::create_directories(directory / "defaults.json" / "kept");
    alfs::tui::SavedDefaults saved;
    saved["plan"]["out"] = "elsewhere";
    bool threw = false;
    try
    {
        alfs::tui::save_saved_defaults(directory.path(), saved);
    }
    catch (const std::runtime_error &)
    {
        threw = true;
    }
    require(threw, "a defaults file that cannot be written is reported");
    require(std::filesystem::is_directory(directory / "defaults.json" / "kept"),
            "what is in the way stays");
    for (const auto &entry : std::filesystem::directory_iterator(directory.path()))
        require(entry.path().filename() == "defaults.json",
                "no temporary file is left: " + entry.path().string());
}

/// @brief The build form shows the distro.toml values of the build-tree, adaptive-jobs, and
/// archive cache options; none of them can be saved back from the form.
/// @throws std::runtime_error If a configured value is not the form's default.
void test_build_settings_shown()
{
    alfs::core::DistroConfig config;
    config.jobs = 6;
    config.adaptive_jobs = true;
    config.memory_reserve_mb = 1024;
    config.build_tree_placement = "ram";
    config.build_tree_dir = "/fast";
    config.cache_dir = "/var/cache/archives";
    const alfs::tui::CommandForm form(alfs::core::build_command_spec(), config, "distro.toml");
    require(form.default_value(index_of(form, "jobs")) == "6", "jobs from [distro]");
    require(form.default_value(index_of(form, "adaptive-jobs")) == "true", "adaptive jobs");
    require(form.default_value(index_of(form, "memory-reserve")) == "1024", "memory reserve");
    require(form.default_value(index_of(form, "build-tree")) == "ram", "build tree");
    require(form.default_value(index_of(form, "build-tree-dir")) == "/fast", "build tree dir");
    require(form.default_value(index_of(form, "cache-dir")) == "/var/cache/archives",
            "archive cache, not the source cache");
    for (const std::string_view key :
         {alfs::core::kAdaptiveJobsKey, alfs::core::kMemoryReserveKey, alfs::core::kBuildTreeKey,
          alfs::core::kBuildTreeDirKey, alfs::core::kCacheDirKey})
        require(!alfs::core::config_setting_label(key), std::string(key) + " is shown only");
}

} // namespace

/// @brief Runs the "Save as default" tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("setting_labels", test_setting_labels);
    cases.run("store_and_forms", test_store_and_forms);
    cases.run("failed_save", test_failed_save);
    cases.run("build_settings_shown", test_build_settings_shown);
    return cases.finish();
}
