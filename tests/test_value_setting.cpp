#include "alfs/tui/ValueSetting.hpp"

#include <cassert>
#include <iostream>
#include <string>
#include <vector>

namespace
{
/// @brief Checks the choice list of an optional setting with presets and custom values.
/// @throws None.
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
    assert(choices.size() == 3);
    assert(choices.front().value.empty());
    assert(choices.front().description == "Keep the kernel font");

    const std::vector<std::string> rows = format_value_choices(font, choices);
    assert(rows.size() == 4);
    assert(rows.front().starts_with("(kernel default)"));
    assert(rows.back().starts_with("Custom value..."));
    // Descriptions start in one column after the widest value.
    assert(rows[1].find("First font") == rows[2].find("Second font"));
    assert(rows[1].find("First font") == std::string("(kernel default)").size() + 3);

    assert(initial_choice_index(font, choices) == 2);
    value.clear();
    assert(initial_choice_index(font, choices) == 0);
    value = "lat9w-16";
    // A value outside the presets highlights "Custom value...".
    assert(initial_choice_index(font, choices) == 3);
}

/// @brief Checks required settings, fixed lists, trimming, and validators.
/// @throws None.
void test_value_checks()
{
    using namespace alfs::tui;
    std::string jobs = "8";
    const ValueSetting required{.value = &jobs, .validate = number_validator(1, 64, "Jobs")};
    assert(value_choices(required).empty());
    assert(format_value_choices(required, {}).size() == 1);
    assert(check_value(required, "") == "A value is required.");
    assert(check_value(required, "12").empty());
    assert(check_value(required, "0") == "Jobs must be a whole number from 1 to 64.");
    assert(!check_value(required, "4x").empty());

    std::string paper = "A4";
    const ValueSetting fixed{
        .value = &paper, .choices = {{"A4", ""}, {"letter", ""}}, .allow_custom = false};
    assert(format_value_choices(fixed, value_choices(fixed)).size() == 2);
    assert(check_value(fixed, "letter").empty());
    assert(check_value(fixed, "legal") == "Choose one of the listed values.");
    paper = "legal";
    assert(initial_choice_index(fixed, value_choices(fixed)) == 0);

    std::string domain;
    const ValueSetting optional{
        .value = &domain, .empty_text = "none", .validate = characters_validator(".-", "Domain")};
    assert(check_value(optional, "").empty());
    assert(check_value(optional, "my-lan.local").empty());
    assert(check_value(optional, "my lan") ==
           "Domain may contain only letters, digits, and .- characters.");
    assert(characters_validator("", "Size")("8G").empty());
    assert(characters_validator("", "Size")("8 G") == "Size may contain only letters and digits.");
    assert(book_revision_validator()("").empty());
    assert(book_revision_validator()("r12.2-systemd").empty());
    assert(book_revision_validator()("4f1c2d9e").empty());
    assert(!book_revision_validator()("--upload-pack=x").empty());
    assert(!book_revision_validator()("main..topic").empty());

    assert(trim_blanks("  \thu_HU.UTF-8 \t") == "hu_HU.UTF-8");
    assert(trim_blanks(" \t ").empty());
}

/// @brief Checks how the host's value is added to or marked among presets.
/// @throws None.
void test_host_value()
{
    using namespace alfs::tui;
    const std::vector<ValueChoice> presets = {{"UTC", "Universal"}, {"Europe/Budapest", "HU"}};
    const auto marked = with_host_value(presets, "Europe/Budapest");
    assert(marked.size() == 2);
    assert(marked[1].description == "HU (this host)");
    const auto added = with_host_value(presets, "Asia/Kolkata");
    assert(added.size() == 3);
    assert(added.front().value == "Asia/Kolkata");
    assert(added.front().description == "This host's setting");
    assert(with_host_value(presets, "").size() == 2);
    assert(with_host_value(presets, "POSIX").size() == 2);
    assert(with_host_value(presets, "C").size() == 2);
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
