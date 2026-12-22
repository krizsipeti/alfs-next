#include "alfs/core/Config.hpp"
#include "alfs/core/CpuPreset.hpp"
#include "alfs/tui/CpuPresetChoices.hpp"
#include "alfs/tui/ValueSetting.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

/// @brief Checks the choice list of an optional setting with presets and custom values.
/// @throws std::runtime_error If a check fails.
void test_optional_choices()
{
    using namespace alfs::tui;
    std::string value = "eurlatgr";
    const ValueSetting font{
        .label = "Console font",
        .value = &value,
        .empty_text = "kernel default",
        .empty_description = "Keep the kernel font",
        .choices = {{"Lat2-Terminus16", "First font"}, {"eurlatgr", "Second font"}}};
    const std::vector<ValueChoice> choices = value_choices(font);
    require(choices.size() == 3, "an optional setting offers the empty value and its two presets");
    require(choices.front().value.empty(), "the empty value comes first");
    require(choices.front().description == "Keep the kernel font",
            "the empty value is described by empty_description");

    const std::vector<std::string> rows = format_value_choices(font, choices);
    require(rows.size() == 4, "the rows are the empty value, the presets, and Custom value...");
    require(rows.front().starts_with("(kernel default)"),
            "the empty value is shown as (kernel default)");
    require(rows.back().starts_with("Custom value..."), "Custom value... comes last");
    // Descriptions start in one column after the widest value.
    require(rows[1].find("First font") == rows[2].find("Second font"),
            "descriptions start in one column");
    require(rows[1].find("First font") == std::string("(kernel default)").size() + 3,
            "descriptions start after the widest value and a gap");

    require(initial_choice_index(font, choices) == 2, "the current value's preset is highlighted");
    value.clear();
    require(initial_choice_index(font, choices) == 0, "an empty value highlights the empty choice");
    value = "lat9w-16";
    // A value outside the presets highlights "Custom value...".
    require(initial_choice_index(font, choices) == 3,
            "a value outside the presets highlights Custom value...");
}

/// @brief Checks required settings, fixed lists, trimming, and validators.
/// @throws std::runtime_error If a check fails.
void test_value_checks()
{
    using namespace alfs::tui;
    std::string jobs = "8";
    const ValueSetting required{.value = &jobs, .validate = number_validator(1, 64, "Jobs")};
    require(value_choices(required).empty(), "a required setting without presets has no choices");
    require(format_value_choices(required, {}).size() == 1,
            "a required setting without presets shows only Custom value...");
    require(check_value(required, "") == "A value is required.",
            "a required setting refuses an empty value");
    require(check_value(required, "12").empty(), "a number in range is accepted");
    require(check_value(required, "0") == "Jobs must be a whole number from 1 to 64.",
            "a number out of range is refused with the range");
    require(!check_value(required, "4x").empty(), "a value that is not a number is refused");

    std::string paper = "A4";
    const ValueSetting fixed{
        .value = &paper, .choices = {{"A4", ""}, {"letter", ""}}, .allow_custom = false};
    require(format_value_choices(fixed, value_choices(fixed)).size() == 2,
            "a fixed list offers only its values");
    require(check_value(fixed, "letter").empty(), "a listed value is accepted");
    require(check_value(fixed, "legal") == "Choose one of the listed values.",
            "an unlisted value is refused from a fixed list");
    paper = "legal";
    require(initial_choice_index(fixed, value_choices(fixed)) == 0,
            "an unlisted current value highlights the first entry of a fixed list");

    std::string domain;
    const ValueSetting optional{
        .value = &domain, .empty_text = "none", .validate = characters_validator(".-", "Domain")};
    require(check_value(optional, "").empty(), "an optional setting accepts an empty value");
    require(check_value(optional, "my-lan.local").empty(), "allowed characters are accepted");
    require(check_value(optional, "my lan") ==
                "Domain may contain only letters, digits, and .- characters.",
            "a space is refused with the allowed characters");
    require(characters_validator("", "Size")("8G").empty(), "letters and digits are accepted");
    require(characters_validator("", "Size")("8 G") == "Size may contain only letters and digits.",
            "a space is refused when no extra characters are allowed");
    require(book_revision_validator()("").empty(), "an empty book revision is accepted");
    require(book_revision_validator()("r12.2-systemd").empty(),
            "a tag name is a valid book revision");
    require(book_revision_validator()("4f1c2d9e").empty(),
            "a commit hash is a valid book revision");
    require(!book_revision_validator()("--upload-pack=x").empty(),
            "a revision that looks like an option is refused");
    require(!book_revision_validator()("main..topic").empty(), "a revision range is refused");

    require(trim_blanks("  \thu_HU.UTF-8 \t") == "hu_HU.UTF-8",
            "trim_blanks removes spaces and tabs at both ends");
    require(trim_blanks(" \t ").empty(), "trim_blanks turns blanks into an empty value");
}

/// @brief Checks how the host's value is added to or marked among presets.
/// @throws std::runtime_error If a check fails.
void test_host_value()
{
    using namespace alfs::tui;
    const std::vector<ValueChoice> presets = {{"UTC", "Universal"}, {"Europe/Budapest", "HU"}};
    const auto marked = with_host_value(presets, "Europe/Budapest");
    require(marked.size() == 2, "the host's value among the presets adds no row");
    require(marked[1].description == "HU (this host)",
            "the host's preset is marked as this host's");
    const auto added = with_host_value(presets, "Asia/Kolkata");
    require(added.size() == 3, "the host's value outside the presets is added");
    require(added.front().value == "Asia/Kolkata", "the added host value comes first");
    require(added.front().description == "This host's setting",
            "the added host value is described as this host's setting");
    require(with_host_value(presets, "").size() == 2, "an empty host value adds nothing");
    require(with_host_value(presets, "POSIX").size() == 2, "the POSIX locale adds nothing");
    require(with_host_value(presets, "C").size() == 2, "the C locale adds nothing");
}

/// @brief Checks a setting whose choices come from `choices_source`.
/// @throws std::runtime_error If a check fails.
void test_dynamic_choices()
{
    using namespace alfs::tui;
    std::string cpu;
    std::vector<ValueChoice> offered;
    const ValueSetting setting{.value = &cpu,
                               .empty_text = "generic",
                               .empty_description = "No preset",
                               .choices_source = [&offered] { return offered; },
                               .allow_custom = false};
    require(has_value_choices(setting), "a choices_source opens a list even while it is empty");
    require(value_choices(setting).size() == 1 && value_choices(setting).front().value.empty(),
            "an empty source still offers the empty value");
    require(check_value(setting, "x86-64-v3") == "Choose one of the listed values.",
            "a value the source does not list is refused");
    offered = {{"x86-64-v3", "AVX2"}};
    require(value_choices(setting).size() == 2 && preset_value_choices(setting).size() == 1,
            "the source is asked again each time");
    require(check_value(setting, "x86-64-v3").empty(), "a value the source lists is accepted");
    const ValueSetting text_only{.value = &cpu};
    require(!has_value_choices(text_only), "a setting without presets opens the text dialog");
}

/// @brief Checks the Target CPU, Target architecture, and Build page helpers of the menu.
/// @throws std::runtime_error If a check fails.
void test_cpu_preset_choices()
{
    using namespace alfs::tui;
    namespace core = alfs::core;
    const alfs::test::TempDir directory("alfs-menu-cpu-presets");
    {
        std::ofstream file(directory / "mine.toml");
        file << "[[cpu]]\nid = \"my-northwood\"\nname = \"Pentium 4 (Northwood)\"\n"
                "vendor = \"Intel\"\nfamily = \"NetBurst\"\nyear = 2002\narchs = [\"i686\"]\n"
                "march = \"pentium4\"\nextra_flags = \"-mfpmath=sse\"\n";
    }
    const MenuCpuPresets presets = load_menu_cpu_presets({(directory / "mine.toml").string()});
    require(presets.error.empty(), "readable preset files give no error: " + presets.error);
    const core::CpuPreset *northwood = presets.catalog.find("my-northwood");
    require(northwood != nullptr && presets.catalog.find("x86-64-v3") != nullptr,
            "the menu offers the shipped and the user's presets");
    require(presets.replaced_ids.empty(), "a user preset with a new ID replaces nothing");

    const MenuCpuPresets broken = load_menu_cpu_presets({(directory / "missing").string()});
    require(broken.error.find("is not a file or directory") != std::string::npos &&
                broken.catalog.find("x86-64-v3") != nullptr &&
                broken.catalog.find("my-northwood") == nullptr,
            "an unreadable path keeps the shipped presets and says why");

    require(target_arch_choices(nullptr).size() == 2 &&
                target_arch_choices(nullptr).front().value == "x86_64",
            "without a CPU both architectures are offered");
    const std::vector<ValueChoice> archs = target_arch_choices(northwood);
    require(archs.size() == 1 && archs.front().value == "i686",
            "a CPU offers only the architectures it runs");
    require(target_cpu_status(presets.catalog, "", "x86_64").empty(),
            "the generic processor has no status");
    require(target_cpu_status(presets.catalog, "my-northwood", "i686") == "Pentium 4 (Northwood)",
            "the status names the selected CPU");
    require(target_cpu_status(presets.catalog, "my-northwood", "x86_64") == "⚠ does not run x86_64",
            "an architecture the CPU does not run is warned about");
    require(target_cpu_status(presets.catalog, "gone", "x86_64") == "⚠ not a known CPU preset",
            "an unknown CPU is warned about");

    require(cpu_optimization_note(nullptr, "safe").empty(), "no CPU, no note");
    require(cpu_optimization_note(northwood, "safe") ==
                "Target CPU my-northwood adds -march=pentium4 -mfpmath=sse (Rust: -C "
                "target-cpu=pentium4).",
            "safe names the flags the CPU adds");
    require(cpu_optimization_note(northwood, "native").starts_with("⚠"),
            "native with a CPU is a warning");
    require(cpu_optimization_note(northwood, "custom").find("adds nothing") != std::string::npos,
            "custom flags are used as written");
    require(cpu_optimization_note(northwood, "none").find("keeps the book's flags") !=
                std::string::npos,
            "none keeps the book's flags");

    core::DistroConfig config;
    config.target_arch = "i686";
    config.target_cpu = "my-northwood";
    config.optimize_preset = "aggressive";
    require(menu_optimization_flags(config, presets.catalog).cflags ==
                "-O3 -pipe -march=pentium4 -mfpmath=sse",
            "the menu shows the flags build will use");
    config.optimize_preset = "native";
    require(menu_optimization_flags(config, presets.catalog).cflags == "-O3 -pipe -march=native",
            "native with a CPU shows the native flags instead of failing");
    config.optimize_preset = "safe";
    config.target_cpu = "gone";
    require(menu_optimization_flags(config, presets.catalog).cflags == "-O2 -pipe",
            "an unknown CPU shows the flags without it instead of failing");
}
} // namespace

/// @brief Verifies the value-setting choice lists and checks used by the configurator dialogs.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws None.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("optional_choices", test_optional_choices);
    cases.run("value_checks", test_value_checks);
    cases.run("host_value", test_host_value);
    cases.run("dynamic_choices", test_dynamic_choices);
    cases.run("cpu_preset_choices", test_cpu_preset_choices);
    return cases.finish();
}
