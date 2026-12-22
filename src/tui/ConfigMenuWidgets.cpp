#include "alfs/core/BookSource.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/tui/PackageBrowserState.hpp"
#include "alfs/tui/UserSettings.hpp"

#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ConfigMenuDetail.hpp"

namespace alfs::tui::detail
{

/// @brief Formats an SBU estimate with one decimal place.
///
/// @param estimate Estimated Standard Build Units.
/// @return One-decimal SBU estimate.
/// @throws None.
std::string format_sbu_estimate(double estimate)
{
    std::ostringstream output;
    output << std::fixed << std::setprecision(1) << estimate;
    return output.str();
}

/// @brief Formats a megabyte estimate using MB or GB display units.
///
/// @param estimate_mb Disk-space estimate in megabytes.
/// @return One-decimal MB or two-decimal GB representation.
/// @throws None.
std::string format_disk_estimate(double estimate_mb)
{
    std::ostringstream output;
    if (estimate_mb >= 1024.0)
    {
        output << std::fixed << std::setprecision(2) << estimate_mb / 1024.0 << " GB";
    }
    else
    {
        output << std::fixed << std::setprecision(1) << estimate_mb << " MB";
    }
    return output.str();
}

/// @brief Resolves a dependency reference and classifies its selection state.
///
/// @param browser Current package selection and dependency-closure state.
/// @param reference Raw dependency reference from the book.
/// @param source Package that declares the dependency.
/// @return Marker, resolved label, and colour for the inspector.
/// @throws None.
DependencyStatus classify_dependency(const PackageBrowserState &browser,
                                     const std::string &reference, const core::PackageNode &source)
{
    const core::PackageNode *dependency = browser.resolve_package_reference(reference, &source);
    if (dependency == nullptr)
        return {.marker = "[?] ",
                .label = reference + " (not buildable here)",
                .color = ftxui::Color::GrayLight};
    const std::string label =
        dependency->node_id + (dependency->name.empty() ? std::string() : "  " + dependency->name);
    if (PackageBrowserState::is_base_package(*dependency))
        return {.marker = "[B] ", .label = label, .color = ftxui::Color::White};
    if (browser.is_explicitly_selected(dependency->node_id))
        return {.marker = "[X] ", .label = label, .color = ftxui::Color::Yellow};
    if (browser.is_implied(dependency->node_id))
        return {.marker = "[D] ", .label = label, .color = ftxui::Color::CyanLight};
    return {.marker = "[ ] ", .label = label, .color = kMcLightCyan};
}

namespace
{
/// @brief Appends a package's selection state and the dependency chains that pull it in.
/// @param browser Current package selection and dependency-closure state.
/// @param package Package being described.
/// @param lines Info lines that receive the entries.
/// @throws None.
void append_selection_lines(const PackageBrowserState &browser, const core::PackageNode &package,
                            std::vector<std::string> &lines)
{
    if (PackageBrowserState::is_base_package(package))
        lines.emplace_back("Selection: [BASE] included by profile");
    else if (browser.is_explicitly_selected(package.node_id))
        lines.emplace_back("Selection: [X] explicitly selected");
    else if (browser.is_implied(package.node_id))
        lines.emplace_back("Selection: [DEP] dependency");
    else
        lines.emplace_back("Selection: [ ] not selected");

    lines.emplace_back("Dependency chains from selected packages:");
    const auto paths = browser.dependency_paths_to(package.node_id);
    if (paths.empty())
    {
        lines.emplace_back("  (none)");
    }
    else
    {
        for (const std::vector<std::string> &path : paths)
        {
            std::string chain;
            for (const std::string &node_id : path)
            {
                if (!chain.empty())
                    chain += " -> ";
                chain += node_id;
            }
            lines.push_back("  " + chain);
        }
    }
}

/// @brief Appends one direct-dependency category to the package details.
///
/// @param lines Info lines that receive the category.
/// @param browser Current package selection and dependency-closure state.
/// @param package Package that declares the dependencies.
/// @param label Category heading.
/// @param dependencies Direct dependency references to display.
/// @param show_when_empty Whether an empty category is shown as `(none)` rather than left out.
/// @throws None.
void append_dependency_group(std::vector<std::string> &lines, const PackageBrowserState &browser,
                             const core::PackageNode &package, std::string_view label,
                             const std::vector<std::string> &dependencies, bool show_when_empty)
{
    if (dependencies.empty() && !show_when_empty)
        return;
    lines.push_back(std::string(label) + ":");
    if (dependencies.empty())
    {
        lines.emplace_back("  (none)");
        return;
    }
    for (const std::string &dependency : dependencies)
    {
        const DependencyStatus status = classify_dependency(browser, dependency, package);
        lines.push_back("  " + status.marker + status.label);
    }
}

/// @brief Appends a package's source archives and patches with their URLs.
/// @param package Package being described.
/// @param lines Info lines that receive the entries.
/// @throws None.
void append_source_lines(const core::PackageNode &package, std::vector<std::string> &lines)
{
    lines.emplace_back("Sources and patches:");
    if (package.artifacts.empty())
    {
        lines.emplace_back("  (none)");
    }
    else
    {
        for (const core::SourceArtifact &artifact : package.artifacts)
        {
            lines.push_back(std::string(artifact.is_patch ? "  Patch: " : "  Source: ") +
                            artifact.filename);
            lines.push_back("    URL: " +
                            (artifact.url.empty() ? std::string("(none)") : artifact.url));
        }
    }
}
} // namespace

/// @brief Builds readable package metadata and dependency details for the info overlay.
///
/// @param browser Current package selection and dependency-closure state.
/// @param package Package whose symbol and source details are displayed.
/// @return Scrollable lines describing the package and its dependencies.
/// @throws None.
std::vector<std::string> format_package_info_lines(const PackageBrowserState &browser,
                                                   const core::PackageNode &package)
{
    std::vector<std::string> lines = {
        PackageBrowserState::package_title(package), "Node ID: " + package.node_id,
        "Menu path: " + (PackageBrowserState::package_path(package).empty()
                             ? std::string("(root)")
                             : PackageBrowserState::package_path(package))};
    switch (package.context)
    {
    case core::ExecContext::HostCrossUser:
        lines.emplace_back("Execution context: HostCrossUser");
        break;
    case core::ExecContext::ChrootRoot:
        lines.emplace_back("Execution context: ChrootRoot");
        break;
    case core::ExecContext::ChrootUnprivileged:
        lines.emplace_back("Execution context: ChrootUnprivileged");
        break;
    }
    lines.push_back("Estimated build time: " + format_sbu_estimate(package.estimated_sbu) + " SBU");
    lines.push_back("Estimated disk space: " + format_disk_estimate(package.estimated_disk_mb));
    append_selection_lines(browser, package, lines);

    lines.emplace_back(
        "Legend: [X] selected  [D] pulled in  [B] base  [ ] not selected  [?] unresolved");
    append_dependency_group(lines, browser, package, "Required", package.dependencies.required,
                            true);
    append_dependency_group(lines, browser, package, "Recommended",
                            package.dependencies.recommended, true);
    append_dependency_group(lines, browser, package, "Optional", package.dependencies.optional,
                            true);
    append_dependency_group(lines, browser, package, "Runtime (install afterwards), required",
                            package.dependencies.runtime_required, false);
    append_dependency_group(lines, browser, package, "Runtime (install afterwards), recommended",
                            package.dependencies.runtime_recommended, false);
    append_dependency_group(lines, browser, package, "Runtime (install afterwards), optional",
                            package.dependencies.runtime_optional, false);
    append_source_lines(package, lines);
    return lines;
}

/// @brief Builds the details of one member of a grouped package.
///
/// @param browser Current package selection state.
/// @param group Grouped package node.
/// @param member_index Member position within the group.
/// @return Lines for the inspector or the details overlay.
/// @throws None.
std::vector<std::string> format_member_info_lines(const PackageBrowserState &browser,
                                                  const core::PackageNode &group,
                                                  std::size_t group_package_index,
                                                  std::size_t member_index)
{
    const std::vector<core::GroupMember> &members = browser.members_of(group_package_index);
    if (member_index >= members.size())
        return {};
    const core::GroupMember &member = members[member_index];
    std::vector<std::string> lines = {
        member.label,
        "Part of: " + PackageBrowserState::package_title(group) + " (" + group.node_id + ")",
        "Selection ID: " + group.node_id + core::kGroupMemberSeparator + member.name,
        "Build order: " + std::to_string(member_index + 1) + " of " +
            std::to_string(members.size()) + " in the group"};
    if (browser.is_member_selected(group, member))
        lines.emplace_back("Selection: [X] selected");
    else if (browser.is_implied(group.node_id))
        lines.emplace_back("Selection: [DEP] whole group is a dependency");
    else
        lines.emplace_back("Selection: [ ] not selected");
    if (member.artifact_index >= 0 &&
        static_cast<std::size_t>(member.artifact_index) < group.artifacts.size())
    {
        const core::SourceArtifact &artifact =
            group.artifacts[static_cast<std::size_t>(member.artifact_index)];
        lines.push_back("Source: " + artifact.filename);
        if (!artifact.url.empty())
            lines.push_back("URL: " + artifact.url);
        if (!artifact.checksum.empty())
            lines.push_back(
                (artifact.hash_algo.empty() ? std::string("Checksum") : artifact.hash_algo) + ": " +
                artifact.checksum);
    }
    lines.push_back("Shares the build recipe and dependencies of the group; the estimates "
                    "below are for the whole group (" +
                    format_sbu_estimate(group.estimated_sbu) + " SBU, " +
                    format_disk_estimate(group.estimated_disk_mb) + ").");
    lines.emplace_back("Group dependencies (required):");
    if (group.dependencies.required.empty())
        lines.emplace_back("  (none)");
    for (const std::string &dependency : group.dependencies.required)
        lines.push_back("  - " + dependency);
    return lines;
}

/// @brief Renders package entries with distinct styles for implied dependencies.
///
/// @param state FTXUI state and display label for the package entry.
/// @return A styled menu row.
/// @throws None.
ftxui::Element mc_menu_entry(const ftxui::EntryState &state)
{
    using namespace ftxui;
    const bool directory = state.label.starts_with("[+]") || state.label.starts_with("[..]") ||
                           state.label.ends_with("/") || state.label.ends_with("--->") ||
                           state.label.starts_with("[BASE]");
    const bool checked = state.label.starts_with("[X]") || state.label.starts_with("[*]");
    const bool dependency = state.label.starts_with("[DEP]");
    // "[~]": folder or grouped package with only some packages selected.
    const bool partial = state.label.starts_with("[~]");
    Color foreground = directory    ? Color::White
                       : checked    ? Color::Yellow
                       : partial    ? Color::Yellow
                       : dependency ? Color::CyanLight
                                    : kMcLightCyan;
    Color background = kMcBlue;
    if (state.active)
    {
        foreground = Color::Black;
        background = state.focused ? kMcCyan : kMcLightCyan;
    }

    Element entry =
        hbox({text(state.label), filler()}) | color(foreground) | bgcolor(background) | xflex;
    if (state.active || directory || checked || dependency)
        entry |= bold;
    if (dependency && !state.active)
        entry |= dim;
    return entry;
}

/// @brief Renders a book tab with its numeric navigation shortcut emphasized.
///
/// @param state FTXUI state and label for the tab being rendered.
/// @return A styled tab element with the shortcut key highlighted.
/// @throws None.
ftxui::Element mc_book_tab(const ftxui::EntryState &state)
{
    using namespace ftxui;
    const Element label = hbox({text(state.label.substr(0, 1)) | color(Color::Yellow) | bold,
                                text(state.label.substr(1))});
    if (state.focused)
        return hbox({text("["), label, text("]")}) | bgcolor(kMcBlue) | color(Color::Yellow) | bold;
    if (state.active)
        return hbox({text("*"), label, text("*")}) | bgcolor(kMcActiveTab) | color(Color::White) |
               bold;
    return hbox({text(" "), label, text(" ")}) | bgcolor(kMcCyan) | color(Color::Black);
}

/// @brief Renders one compact blfs-tool-style scroll indicator row.
///
/// The returned row always renders exactly one terminal line so that the
/// package list keeps a stable height above and below the visible window.
///
/// @param active Whether entries are hidden beyond this edge of the list.
/// @param arrows Arrow run rendered when entries are hidden (for example a run of `▲` or `▼`
/// triangles).
/// @return Yellow bold arrow row, or an empty dim placeholder row.
/// @throws None.
ftxui::Element render_scroll_indicator(bool active, std::string_view arrows)
{
    using namespace ftxui;
    if (!active)
        return text("  ") | dim;
    return text("  " + std::string(arrows)) | color(Color::Yellow) | bold;
}

/// @brief Wraps text into rows of at most @p width columns.
///
/// @details Breaks at spaces; words longer than a row (URLs,
/// checksums) are split so nothing is cut off and no horizontal
/// scrolling is ever needed. Continuation rows keep the leading
/// indentation of the original line.
///
/// @param line Text to wrap (UTF-8 is treated byte-wise only for
///        ASCII-sized splitting of overlong words).
/// @param width Maximum row width; values below 8 are raised to 8.
/// @return At least one row.
/// @throws None.
std::vector<std::string> wrap_text_rows(std::string_view line, int width)
{
    const std::size_t limit = static_cast<std::size_t>(std::max(8, width));
    const std::size_t indent_size = std::min(line.find_first_not_of(' ') == std::string_view::npos
                                                 ? std::size_t{0}
                                                 : line.find_first_not_of(' '),
                                             limit / 2);
    const std::string indent(indent_size, ' ');
    std::vector<std::string> rows;
    std::string row(line.substr(0, indent_size));
    std::size_t position = indent_size;
    const auto flush = [&]
    {
        rows.push_back(row);
        row = indent;
    };
    while (position < line.size())
    {
        std::size_t word_end = line.find(' ', position);
        if (word_end == std::string_view::npos)
            word_end = line.size();
        std::string_view word = line.substr(position, word_end - position);
        position = word_end + 1;
        if (word.empty())
            continue;
        const bool row_has_text = row.size() > indent.size();
        if (row_has_text && row.size() + 1 + word.size() > limit)
            flush();
        if (row.size() > indent.size())
            row += ' ';
        while (row.size() + word.size() > limit)
        {
            const std::size_t take = limit - row.size();
            row.append(word.substr(0, take));
            word.remove_prefix(take);
            flush();
        }
        row.append(word);
    }
    if (row.size() > indent.size() || rows.empty())
        rows.push_back(row);
    return rows;
}

/// @brief Renders wrapped text as a column of rows (see wrap_text_rows()).
/// @param line Text to show.
/// @param width Maximum row width.
/// @return vbox of text rows.
/// @throws None.
ftxui::Element wrapped_text(std::string_view line, int width)
{
    ftxui::Elements rows;
    for (const std::string &row : wrap_text_rows(line, width))
        rows.push_back(ftxui::text(row));
    return ftxui::vbox(std::move(rows));
}

/// @brief Renders a compact key-hint bar (`Key Action` pairs, keys highlighted).
///
/// @param hints Ordered key and action pairs for the current context.
/// @return One-line element; text beyond the terminal width is clipped.
/// @throws None.
ftxui::Element render_key_hints(const std::vector<std::pair<std::string, std::string>> &hints)
{
    using namespace ftxui;
    // Show only the hints that fit completely (the list is ordered by
    // importance) instead of letting FTXUI squeeze every label.
    const int available_width = std::max(10, Terminal::Size().dimx - 2);
    int used_width = 0;
    Elements parts;
    for (const auto &[key, action] : hints)
    {
        const int width = static_cast<int>(key.size() + action.size()) + 3;
        if (used_width + width > available_width)
            break;
        used_width += width;
        parts.push_back(text(" " + key) | color(Color::Yellow) | bold);
        parts.push_back(text(" " + action + " ") | color(Color::White));
    }
    parts.push_back(filler());
    return hbox(std::move(parts)) | kMcPanelBackground | xflex;
}

/// @brief Returns the Midnight Commander styled options of a text field.
/// @return Input options with the shared colors.
/// @throws None.
ftxui::InputOption mc_input_option()
{
    ftxui::InputOption option;
    option.transform = [](ftxui::InputState state)
    {
        state.element |=
            ftxui::color(state.focused ? ftxui::Color::Yellow : ftxui::Color::CyanLight);
        state.element |= ftxui::bgcolor(state.focused ? kMcBlue : kMcInputRecessed);
        if (state.focused)
            state.element |= ftxui::bold;
        return state.element;
    };
    return option;
}

/// @brief Styles a compact selector row as an interactive Midnight Commander entry.
///
/// @return Button options using the configurator's focused and idle colors.
/// @throws None.
ftxui::ButtonOption mc_selector_option()
{
    ftxui::ButtonOption option = ftxui::ButtonOption::Simple();
    option.transform = [](const ftxui::EntryState &state)
    {
        using namespace ftxui;
        Element entry = hbox({text(state.label), filler()});
        entry |= color(state.focused ? Color::Black : Color::White);
        entry |= bgcolor(state.focused ? kMcCyan : kMcBlue);
        if (state.focused)
            entry |= bold;
        return entry;
    };
    return option;
}

/// @brief Styles checkbox states without highlighting unfocused checked labels.
///
/// @return Checkbox options using the focused and idle Midnight Commander colors.
/// @throws None.
ftxui::CheckboxOption mc_checkbox_option()
{
    ftxui::CheckboxOption option;
    option.transform = [](const ftxui::EntryState &state)
    {
        using namespace ftxui;
        Element entry =
            hbox({text(state.state ? "  [X] " : "  [ ] "), text(state.label), filler()});
        entry |= color(state.focused ? Color::Black : Color::White);
        entry |= bgcolor(state.focused ? kMcCyan : kMcBlue);
        if (state.focused)
            entry |= bold;
        return entry;
    };
    return option;
}

/// @brief Returns the Midnight Commander styled options of the Save and Cancel buttons.
/// @return Button options with the shared colors.
/// @throws None.
ftxui::ButtonOption mc_action_button_option()
{
    ftxui::ButtonOption option;
    option.transform = [](const ftxui::EntryState &state)
    {
        using namespace ftxui;
        const Element button = text(" " + state.label + " ");
        if (state.focused)
            return button | bgcolor(kMcCyan) | color(Color::Black) | bold;
        return button | bgcolor(kMcInput) | color(Color::White);
    };
    return option;
}

/// @brief Finds the zero-based choice index or uses the first option as fallback.
///
/// @param choices Ordered canonical choice values.
/// @param selected Currently configured value.
/// @return Matching choice index, or zero when no match exists.
/// @throws None.
int find_choice_index(const std::vector<std::string> &choices, std::string_view selected)
{
    const auto found = std::ranges::find(choices, selected);
    return found == choices.end() ? 0 : static_cast<int>(std::distance(choices.begin(), found));
}

/// @brief Returns a selector's fixed-width row text for the current choice.
///
/// @param label Setting name shown before the value.
/// @param value Human-readable selected option.
/// @return Compact single-line selector content.
/// @throws None.
std::string format_selector_row(std::string_view label, std::string_view value)
{
    std::ostringstream row;
    row << "  " << std::left << std::setw(24) << (std::string(label) + ":") << "[ " << value
        << "  ---> ]";
    return row.str();
}

/// @brief Joins list entries with ", " for a text input.
/// @param values Entries.
/// @return Comma-separated text.
/// @throws None.
std::string join_comma_list(const std::vector<std::string> &values)
{
    std::string text;
    for (const std::string &value : values)
    {
        if (!text.empty())
        {
            text += ", ";
        }
        text += value;
    }
    return text;
}

/// @brief Splits comma- or space-separated text into trimmed, non-empty entries.
/// @param text Input text.
/// @return Entries in order.
/// @throws None.
std::vector<std::string> split_comma_list(std::string_view text)
{
    std::vector<std::string> values;
    std::string current;
    for (const char ch : text)
    {
        if (ch == ',' || std::isspace(static_cast<unsigned char>(ch)) != 0)
        {
            if (!current.empty())
            {
                values.push_back(std::move(current));
                current.clear();
            }
            continue;
        }
        current.push_back(ch);
    }
    if (!current.empty())
    {
        values.push_back(std::move(current));
    }
    return values;
}

/// @brief Renders a value row: the label and the value, or "(empty text)" when unset.
/// @param setting Row setting.
/// @param focused Whether the row has focus.
/// @return Row element.
/// @throws None.
ftxui::Element render_value_row(const ValueSetting &setting, bool focused)
{
    using namespace ftxui;
    // Values start in the same column as the "[ value ]" of selector rows.
    std::string label = "  " + setting.label + ":";
    label.resize(std::max<std::size_t>(label.size() + 1, 28), ' ');
    const std::string &value = *setting.value;
    Element value_element;
    if (!value.empty())
    {
        value_element = text(setting.secret ? describe_password_hash(value) : value) |
                        color(focused ? Color::Black : Color::CyanLight) | bold;
    }
    else if (!setting.empty_text.empty())
    {
        value_element = text("(" + setting.empty_text + ")") |
                        color(focused ? Color::GrayDark : Color::GrayLight) | italic;
    }
    else
    {
        value_element = text("(not set)") | color(focused ? Color::Red : Color::RedLight) | bold;
    }
    Elements parts = {text(label), value_element};
    if (setting.status)
    {
        if (const std::string status = setting.status(); !status.empty())
        {
            Color status_color =
                status.find("⚠") != std::string::npos ? Color::Yellow : Color::GrayLight;
            if (focused)
            {
                status_color = Color::Black;
            }
            parts.push_back(text("  " + status) | color(status_color));
        }
    }
    parts.push_back(filler());
    Element row = hbox(std::move(parts)) | color(focused ? Color::Black : Color::White) |
                  bgcolor(focused ? kMcCyan : kMcBlue) | xflex;
    if (focused)
    {
        row |= bold;
    }
    return row;
}

} // namespace alfs::tui::detail
