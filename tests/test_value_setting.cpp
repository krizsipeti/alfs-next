#include "alfs/tui/ValueSetting.hpp"

#include <iostream>
#include <string>
#include <vector>

#include "TestSupport.hpp"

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
} // namespace

/// @brief Verifies the value-setting choice lists and checks used by the configurator dialogs.
///
/// @return Zero when all assertions pass.
/// @throws None.
int main()
{
    test_optional_choices();
    test_value_checks();
    test_host_value();
    std::cout << "All value setting tests passed!\n";
    return 0;
}
