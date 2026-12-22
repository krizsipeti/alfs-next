#include "alfs/tui/CpuPresetChoices.hpp"
#include "alfs/tui/CpuPresetPicker.hpp"

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

namespace
{
/// @brief Inner width of the dialog from which the details stand beside the list.
constexpr int kSideBySideWidth = 96;

/// @brief Rows PageUp and PageDown move the highlight.
constexpr int kPickerPageRows = 10;

/// @brief Widest label column of the details.
constexpr std::size_t kMaxDetailLabel = 13;

/// @brief Rows of the dialog that are not the list or the details: the border (2), the
///        title, the filter, three separators, the status, and the key hints.
constexpr int kPickerChromeRows = 9;

/// @brief Size of the picker dialog for the current terminal.
struct PickerSize
{
    /// @brief Outer width and height of the dialog.
    int width = 0;
    int height = 0;
    /// @brief Width inside the border.
    int inner_width = 0;
    /// @brief Rows left for the list and the details.
    int body_height = 0;
    /// @brief Whether the details stand beside the list instead of below it.
    bool side_by_side = false;
};

/// @brief Computes the dialog size: almost the whole screen.
/// @return Dialog size.
/// @throws None.
PickerSize picker_size()
{
    const Dimensions terminal = Terminal::Size();
    PickerSize size;
    size.width = std::max(40, terminal.dimx - 4);
    size.height = std::max(12, terminal.dimy - 2);
    size.inner_width = size.width - 2;
    size.body_height = std::max(2, size.height - kPickerChromeRows);
    size.side_by_side = size.inner_width >= kSideBySideWidth;
    return size;
}

/// @brief Returns the colour of a details line.
/// @param tone How the line is shown.
/// @return Foreground colour.
/// @throws None.
Color detail_color(CpuDetailTone tone)
{
    switch (tone)
    {
    case CpuDetailTone::Title:
        return Color::Yellow;
    case CpuDetailTone::Dim:
        return Color::GrayLight;
    case CpuDetailTone::Good:
        return Color::GreenLight;
    case CpuDetailTone::Warning:
        return Color::Yellow;
    case CpuDetailTone::Normal:
        break;
    }
    return kMcLightCyan;
}

/// @brief Renders the details of the highlighted row, wrapped to a width.
///
/// @details Lines before the first labelled one (the name and the ID line) use the whole
/// width; the others have a label column, empty for continuation lines.
///
/// @param lines Details from cpu_preset_details().
/// @param width Columns available.
/// @return One element per screen row.
/// @throws None.
Elements render_detail_lines(const std::vector<CpuDetailLine> &lines, int width)
{
    std::size_t label_width = 0;
    for (const CpuDetailLine &line : lines)
        label_width = std::max(label_width, line.label.size());
    label_width = std::min(label_width, kMaxDetailLabel) + 2;
    Elements rows;
    bool header = true;
    for (const CpuDetailLine &line : lines)
    {
        header = header && line.label.empty();
        const int text_width =
            header ? width - 2 : std::max(10, width - 2 - static_cast<int>(label_width));
        const std::vector<std::string> wrapped = wrap_text_rows(line.text, text_width);
        for (std::size_t index = 0; index < wrapped.size(); ++index)
        {
            Element row_text = text(wrapped[index]) | color(detail_color(line.tone));
            if (line.tone == CpuDetailTone::Title)
                row_text |= bold;
            if (header)
            {
                rows.push_back(hbox({text(" "), row_text}));
                continue;
            }
            std::string label = index == 0 ? line.label : std::string();
            label.resize(label_width, ' ');
            rows.push_back(hbox({text(" " + label) | color(Color::GrayLight), row_text}));
        }
    }
    return rows;
}

/// @brief Renders one row of the picker list.
/// @param row Row from CpuPresetPicker::rows().
/// @param highlighted Whether the row is highlighted.
/// @return Row element; the highlighted one carries the focus, so the list scrolls to it.
/// @throws None.
Element render_picker_row(const CpuPickerRow &row, bool highlighted)
{
    switch (row.kind)
    {
    case CpuPickerRowKind::Vendor:
        return hbox({text(" " + row.text) | color(Color::Yellow) | bold, filler()});
    case CpuPickerRowKind::Family:
        return hbox({text("   " + row.text) | color(kMcLightCyan), filler()});
    case CpuPickerRowKind::Note:
        return hbox({text(" " + row.text) | color(Color::GrayLight) | italic, filler()});
    case CpuPickerRowKind::Generic:
    case CpuPickerRowKind::Preset:
        break;
    }
    // The name and the mark shrink in proportion to their lengths; the architectures and
    // [current] always stay visible, and the filler keeps the architectures in one column.
    Elements parts;
    if (row.kind == CpuPickerRowKind::Generic)
        parts = {text(" "), text(row.text) | italic | xflex_shrink};
    else
        parts = {text("     " + (row.year.empty() ? std::string(4, ' ') : row.year) + "  "),
                 text(row.text) | xflex_shrink};
    if (!row.mark.empty())
        parts.push_back(text("  " + row.mark) | color(Color::GreenLight) | xflex_shrink);
    parts.push_back(filler());
    if (!row.archs.empty())
        parts.push_back(text("  " + row.archs) | color(kMcLightCyan));
    if (row.current)
        parts.push_back(text("  [current]") | color(Color::Yellow));
    parts.push_back(text(" "));
    const Element line = hbox(std::move(parts));
    if (highlighted)
        return line | color(Color::Black) | bgcolor(kMcCyan) | bold | focus;
    return line | color(Color::White);
}

/// @brief Lays out the picker's list and the details of its highlighted row.
///
/// @details From an inner width of kSideBySideWidth columns the details stand beside the
/// list. On narrower screens they stand below it, taking the rows a short list leaves but
/// at most what they need and, with a long list, half of the rows; with @p details_only
/// they fill the body instead.
///
/// @param layout Dialog size.
/// @param list Rendered list, scrolled to the highlight.
/// @param list_rows Rows of the list.
/// @param details Details of the highlighted row.
/// @param details_only Whether the details fill the body (Tab on a narrow screen).
/// @return Body of the dialog.
/// @throws None.
Element picker_body(const PickerSize &layout, Element list, int list_rows,
                    const std::vector<CpuDetailLine> &details, bool details_only)
{
    if (layout.side_by_side)
    {
        const int list_width = layout.inner_width * 11 / 20;
        const int details_width = layout.inner_width - list_width - 1;
        return hbox({std::move(list) | size(WIDTH, EQUAL, list_width),
                     separator() | color(kMcBorder),
                     vbox(render_detail_lines(details, details_width)) | yframe |
                         size(WIDTH, EQUAL, details_width)});
    }
    if (details_only)
        return vbox(render_detail_lines(details, layout.inner_width)) | yframe;
    Elements detail_rows = render_detail_lines(details, layout.inner_width);
    const int available = layout.body_height - 1; // the separator
    const int detail_height = std::max(1, std::min(static_cast<int>(detail_rows.size()),
                                                   std::max(available / 2, available - list_rows)));
    return vbox({std::move(list), separator() | color(kMcBorder),
                 vbox(std::move(detail_rows)) | yframe | size(HEIGHT, EQUAL, detail_height)});
}

/// @brief Returns the key hints of the picker.
///
/// @details Narrow screens drop Up/Down and Home/End from the hints (they still work), so
/// Tab fits.
///
/// @param side_by_side Whether the details stand beside the list.
/// @param details_only Whether the details fill the body.
/// @return Hint row text.
/// @throws None.
std::string picker_key_hints(bool side_by_side, bool details_only)
{
    std::string keys = " Enter Pick  |  Esc Cancel  |  ";
    if (side_by_side)
        keys += "Up/Down PgUp/PgDn Home/End Move";
    else
        keys += std::string(details_only ? "Tab List" : "Tab Details") + "  |  PgUp/PgDn Page";
    return keys + "  |  type to filter ";
}
} // namespace

/// @brief Creates the Target CPU row, which opens the grouped picker on Enter.
///
/// @return Focusable row showing the target CPU and its status.
/// @throws None.
Component ConfigMenu::Session::make_target_cpu_row()
{
    auto setting = std::make_shared<ValueSetting>(ValueSetting{
        .label = "Target CPU",
        .value = &target_cpu_,
        .empty_text = "generic",
        .status = [this]
        { return target_cpu_status(cpu_presets_.catalog, target_cpu_, target_arch_); }});
    const Component row =
        Renderer([setting](bool focused) { return render_value_row(*setting, focused); });
    return CatchEvent(row,
                      [this, row](const Event &event)
                      {
                          if (event != Event::Return)
                              return false;
                          open_cpu_picker(row);
                          return true;
                      });
}

/// @brief Opens the Target CPU picker with the current CPU highlighted.
///
/// @details The host's processor flags are read from /proc/cpuinfo the first time.
///
/// @param trigger Row that gets the focus back when the picker closes.
/// @throws None.
void ConfigMenu::Session::open_cpu_picker(const Component &trigger)
{
    if (!host_cpu_flags_)
        host_cpu_flags_ = read_host_cpu_flags();
    cpu_picker_.emplace(cpu_presets_.catalog.presets(), cpu_presets_.replaced_ids, target_cpu_);
    cpu_picker_filter_.clear();
    cpu_picker_details_only_ = false;
    cpu_picker_trigger_ = trigger;
    show_cpu_picker_ = true;
    cpu_picker_filter_input_->TakeFocus();
}

/// @brief Stores the highlighted CPU and follows it with the architecture and the flags.
///
/// @throws None.
void ConfigMenu::Session::apply_cpu_pick()
{
    const std::optional<std::string> value =
        cpu_picker_ ? cpu_picker_->highlighted_value() : std::nullopt;
    if (!value)
        return;
    target_cpu_ = *value;
    close_cpu_picker();
    apply_target_cpu();
}

/// @brief Closes the picker and returns the focus to the Target CPU row.
///
/// @throws None.
void ConfigMenu::Session::close_cpu_picker()
{
    show_cpu_picker_ = false;
    cpu_picker_details_only_ = false;
    cpu_picker_.reset();
    const Component trigger = cpu_picker_trigger_;
    cpu_picker_trigger_ = nullptr;
    if (trigger)
        trigger->TakeFocus();
}

/// @brief Handles every key while the picker is open.
///
/// @details Arrows, page keys, Home, End, and the mouse wheel move the highlight, Enter
/// picks, Esc closes (or leaves the full details), Tab shows the details over the whole
/// dialog when they stand below the list, and other keys edit the filter.
///
/// @param event Key or mouse event.
/// @return True: the dialog consumes every event.
/// @throws None.
bool ConfigMenu::Session::handle_cpu_picker(const Event &event)
{
    if (!cpu_picker_)
    {
        close_cpu_picker();
        return true;
    }
    if (event == Event::Escape)
    {
        if (cpu_picker_details_only_)
            cpu_picker_details_only_ = false;
        else
            close_cpu_picker();
        return true;
    }
    if (event == Event::Return)
    {
        apply_cpu_pick();
        return true;
    }
    if (event == Event::Tab || event == Event::TabReverse)
    {
        cpu_picker_details_only_ = !cpu_picker_details_only_ && !picker_size().side_by_side;
        return true;
    }
    if (move_cpu_picker(event) || event == Event::F10 || event.is_mouse())
        return true;
    if (!cpu_picker_filter_input_->Focused())
        cpu_picker_filter_input_->TakeFocus();
    cpu_picker_filter_input_->OnEvent(event);
    if (cpu_picker_)
        cpu_picker_->set_filter(cpu_picker_filter_);
    return true;
}

/// @brief Moves the picker highlight for arrow, page, Home, End, and mouse wheel events.
///
/// @param event Key or mouse event.
/// @return True when the event moved the highlight; false for other events and while the
///         picker is closed.
/// @throws None.
bool ConfigMenu::Session::move_cpu_picker(const Event &event)
{
    if (!cpu_picker_)
        return false;
    if (event == Event::Home || event == Event::End)
    {
        cpu_picker_->highlight_edge(event == Event::End);
        return true;
    }
    int steps = 0;
    if (event == Event::ArrowUp)
        steps = -1;
    else if (event == Event::ArrowDown)
        steps = 1;
    else if (event == Event::PageUp)
        steps = -kPickerPageRows;
    else if (event == Event::PageDown)
        steps = kPickerPageRows;
    else if (event.is_mouse())
    {
        Event copy = event; // Event::mouse() is not const
        if (copy.mouse().button == Mouse::WheelUp)
            steps = -1;
        else if (copy.mouse().button == Mouse::WheelDown)
            steps = 1;
    }
    if (steps == 0)
        return false;
    cpu_picker_->move_highlight(steps);
    return true;
}

/// @brief Collects the edited settings the details of the highlighted CPU depend on.
///
/// @return Profile, architecture, optimization preset, custom flags, and the host's
///         processor flags.
/// @throws None.
CpuDetailContext ConfigMenu::Session::cpu_detail_context() const
{
    return {.profile = edited_profile(),
            .target_arch = target_arch_,
            .optimize_preset = std::string(selected_optimization_preset()),
            .custom_flags = {.cflags = optimization_cflags_,
                             .cxxflags = optimization_cxxflags_,
                             .ldflags = optimization_ldflags_,
                             .rustflags = optimization_rustflags_},
            .host_flags = host_cpu_flags_.value_or(std::set<std::string>{})};
}

/// @brief Renders the status line of the picker: how many presets match, and why the
///        user's presets are missing when their files could not be read.
///
/// @return Status row; empty while the picker is closed.
/// @throws None.
Element ConfigMenu::Session::render_cpu_picker_status() const
{
    if (!cpu_picker_)
        return emptyElement();
    const std::vector<core::CpuPreset> &presets = cpu_picker_->presets();
    const auto user_presets =
        std::ranges::count(presets, core::CpuPresetOrigin::User, &core::CpuPreset::origin);
    std::string status = cpu_picker_->filter().empty()
                             ? std::to_string(presets.size()) + " presets"
                             : std::to_string(cpu_picker_->match_count()) + " of " +
                                   std::to_string(presets.size()) + " presets match";
    if (user_presets > 0)
        status += ", " + std::to_string(user_presets) + " from your files";
    Elements parts = {text(" " + status) | color(Color::GrayLight)};
    if (!cpu_presets_.error.empty())
        parts.push_back(text("  ⚠ your preset files were not read: " + cpu_presets_.error) |
                        color(Color::Yellow));
    parts.push_back(filler());
    return hbox(std::move(parts));
}

/// @brief Overlays the Target CPU picker: the filter, the grouped list, and the details of
///        the highlighted row (laid out by picker_body()).
///
/// @param base_ui Configurator screen without dialogs.
/// @return Screen with the dialog.
/// @throws None.
Element ConfigMenu::Session::render_cpu_picker(Element base_ui)
{
    if (!cpu_picker_)
        return base_ui;
    const PickerSize layout = picker_size();
    Elements entries;
    const std::optional<std::size_t> highlighted = cpu_picker_->highlighted_row();
    for (std::size_t index = 0; index < cpu_picker_->rows().size(); ++index)
        entries.push_back(render_picker_row(cpu_picker_->rows()[index], highlighted == index));
    std::vector<CpuDetailLine> details;
    if (cpu_picker_->highlighted_value())
    {
        const core::CpuPreset *cpu = cpu_picker_->highlighted_preset();
        details = cpu_preset_details(cpu, cpu != nullptr && cpu_picker_->replaces_shipped(*cpu),
                                     cpu_detail_context());
    }
    Element body = picker_body(layout, vbox(std::move(entries)) | vscroll_indicator | yframe | flex,
                               static_cast<int>(cpu_picker_->rows().size()), details,
                               cpu_picker_details_only_);
    const std::string title =
        " SELECT TARGET CPU - now " + (target_cpu_.empty() ? "generic" : target_cpu_);
    Elements rows = {
        hbox({text(title + " ") | bgcolor(kMcCyan) | color(Color::Black) | bold, filler()}),
        separator() | color(kMcBorder) | bgcolor(kMcBlue),
        hbox(
            {text(" Filter: ") | color(Color::Yellow), cpu_picker_filter_input_->Render() | flex}) |
            bgcolor(kMcInputRecessed),
        separator() | color(kMcBorder) | bgcolor(kMcBlue),
        std::move(body) | flex,
        separator() | color(kMcBorder) | bgcolor(kMcBlue),
        render_cpu_picker_status(),
        text(picker_key_hints(layout.side_by_side, cpu_picker_details_only_)) |
            color(Color::Yellow)};
    const Element dialog = vbox(std::move(rows)) | borderStyled(LIGHT, kMcBorder) |
                           bgcolor(kMcBlue) | size(WIDTH, EQUAL, layout.width) |
                           size(HEIGHT, EQUAL, layout.height) | center;
    return dbox({std::move(base_ui), dialog | clear_under}) | flex;
}
} // namespace alfs::tui
