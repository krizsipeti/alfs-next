#include "alfs/core/Accounts.hpp"

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <exception>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

/// @brief Creates the one-line text field of the text dialog.
///
/// @throws None.
void ConfigMenu::Session::build_text_modal()
{
    InputOption option = mc_input_option();
    option.multiline = false;
    option.cursor_position = &text_modal_cursor_;
    // Enter is handled by handle_text_modal before the field sees it.
    text_modal_input_ = Input(&text_modal_buffer_, "", option);
    option.password = true;
    text_modal_secret_input_ = Input(&text_modal_buffer_, "", option);
}

/// @brief Returns the field of the open text dialog: masked for password rows.
///
/// @return The plain or the masked input.
/// @throws None.
Component ConfigMenu::Session::text_modal_field() const
{
    return text_modal_setting_ && text_modal_setting_->secret ? text_modal_secret_input_
                                                              : text_modal_input_;
}

/// @brief Wipes the typed password text of the dialog.
///
/// @throws None.
void ConfigMenu::Session::wipe_text_modal_secret()
{
    explicit_bzero(text_modal_buffer_.data(), text_modal_buffer_.size());
    text_modal_buffer_.clear();
    explicit_bzero(text_modal_first_secret_.data(), text_modal_first_secret_.size());
    text_modal_first_secret_.clear();
    text_modal_cursor_ = 0;
}

/// @brief Handles Enter in a password dialog: asks again, compares, and stores the hash.
///
/// @details An empty first entry clears the password. A mismatch starts over.
///
/// @param setting Password row.
/// @throws None.
void ConfigMenu::Session::apply_secret_text_modal(const std::shared_ptr<ValueSetting> &setting)
{
    if (!text_modal_repeat_)
    {
        if (text_modal_buffer_.empty())
        {
            setting->value->clear();
            if (setting->on_change)
            {
                setting->on_change();
            }
            close_text_modal();
            return;
        }
        text_modal_first_secret_ = text_modal_buffer_;
        explicit_bzero(text_modal_buffer_.data(), text_modal_buffer_.size());
        text_modal_buffer_.clear();
        text_modal_cursor_ = 0;
        text_modal_repeat_ = true;
        text_modal_error_.clear();
        return;
    }
    if (text_modal_buffer_ != text_modal_first_secret_)
    {
        wipe_text_modal_secret();
        text_modal_repeat_ = false;
        text_modal_error_ = "The passwords differ; type the password again.";
        return;
    }
    try
    {
        *setting->value = core::hash_password(text_modal_buffer_);
    }
    catch (const std::exception &error)
    {
        wipe_text_modal_secret();
        text_modal_repeat_ = false;
        text_modal_error_ = error.what();
        return;
    }
    if (setting->on_change)
    {
        setting->on_change();
    }
    close_text_modal();
}

/// @brief Creates a value row that opens its choice or text dialog on Enter.
///
/// @param setting Row description; `setting.value` must outlive the session.
/// @return Focusable row.
/// @throws None.
Component ConfigMenu::Session::make_value_setting(ValueSetting setting)
{
    auto shared = std::make_shared<ValueSetting>(std::move(setting));
    const Component row =
        Renderer([shared](bool focused) { return render_value_row(*shared, focused); });
    return CatchEvent(row,
                      [this, shared, row](const Event &event)
                      {
                          if (event != Event::Return)
                          {
                              return false;
                          }
                          open_value_setting(shared, row);
                          return true;
                      });
}

/// @brief Opens the choice list of a value row, or its text dialog when it has no presets.
///
/// @param setting Row setting.
/// @param trigger Row that gets the focus back when the dialog closes.
/// @throws None.
void ConfigMenu::Session::open_value_setting(const std::shared_ptr<ValueSetting> &setting,
                                             const Component &trigger)
{
    if (setting->choices.empty())
    {
        open_text_modal(setting, trigger);
        return;
    }
    std::vector<ValueChoice> choices = value_choices(*setting);
    selection_modal_title_ = setting->title;
    selection_modal_entries_ = format_value_choices(*setting, choices);
    selected_selection_modal_entry_ = initial_choice_index(*setting, choices);
    selection_modal_trigger_ = trigger;
    selection_modal_apply_ = [this, setting, trigger, choices = std::move(choices)](int index)
    {
        apply_value_choice(setting, trigger, choices, index);
    };
    show_selection_modal_ = true;
    selection_modal_events_->TakeFocus();
}

/// @brief Stores the picked preset, or opens the text dialog for "Custom value...".
///
/// @param setting Row setting.
/// @param trigger Row that gets the focus back when the dialog closes.
/// @param choices Entries listed in the dialog, without the custom row.
/// @param index Picked row; `choices.size()` is the custom row.
/// @throws None.
void ConfigMenu::Session::apply_value_choice(const std::shared_ptr<ValueSetting> &setting,
                                             const Component &trigger,
                                             const std::vector<ValueChoice> &choices, int index)
{
    if (index < 0 || std::cmp_greater(index, choices.size()))
    {
        return;
    }
    close_selection_modal();
    if (std::cmp_equal(index, choices.size()))
    {
        if (setting->allow_custom)
        {
            open_text_modal(setting, trigger);
        }
        return;
    }
    *setting->value = choices[static_cast<std::size_t>(index)].value;
    if (setting->on_change)
    {
        setting->on_change();
    }
}

/// @brief Opens the one-line text dialog with the row's current value.
///
/// @param setting Row setting.
/// @param trigger Row that gets the focus back when the dialog closes.
/// @throws None.
void ConfigMenu::Session::open_text_modal(const std::shared_ptr<ValueSetting> &setting,
                                          const Component &trigger)
{
    text_modal_setting_ = setting;
    text_modal_trigger_ = trigger;
    text_modal_repeat_ = false;
    // A password row never shows the stored hash; it starts empty.
    text_modal_buffer_ = setting->secret ? std::string() : *setting->value;
    text_modal_cursor_ = static_cast<int>(text_modal_buffer_.size());
    text_modal_error_.clear();
    text_modal_preview_ready_ = false;
    show_text_modal_ = true;
    text_modal_field()->TakeFocus();
}

/// @brief Stores the typed value when it is valid, otherwise shows the error.
///
/// @throws None.
void ConfigMenu::Session::apply_text_modal()
{
    const std::shared_ptr<ValueSetting> setting = text_modal_setting_;
    if (!setting)
    {
        close_text_modal();
        return;
    }
    if (setting->secret)
    {
        apply_secret_text_modal(setting);
        return;
    }
    const std::string value = trim_blanks(text_modal_buffer_);
    if (std::string error = check_value(*setting, value); !error.empty())
    {
        text_modal_error_ = std::move(error);
        return;
    }
    *setting->value = value;
    if (setting->on_change)
    {
        setting->on_change();
    }
    close_text_modal();
}

/// @brief Closes the text dialog and returns the focus to its row.
///
/// @throws None.
void ConfigMenu::Session::close_text_modal()
{
    show_text_modal_ = false;
    if (text_modal_setting_ && text_modal_setting_->secret)
    {
        wipe_text_modal_secret();
    }
    text_modal_repeat_ = false;
    text_modal_setting_.reset();
    const Component trigger = text_modal_trigger_;
    text_modal_trigger_ = nullptr;
    if (trigger)
    {
        trigger->TakeFocus();
    }
}

/// @brief Handles Enter and Esc in the text dialog; other keys edit the text.
///
/// @param event Key event.
/// @return True when consumed.
/// @throws None.
bool ConfigMenu::Session::handle_text_modal(const Event &event)
{
    if (event == Event::Return)
    {
        apply_text_modal();
        return true;
    }
    if (event == Event::Escape)
    {
        close_text_modal();
        return true;
    }
    if (event == Event::F10 || event == Event::Tab || event == Event::TabReverse ||
        event == Event::ArrowUp || event == Event::ArrowDown)
    {
        // Keep the focus in the field while the dialog is open.
        return true;
    }
    const Component field = text_modal_field();
    if (!field->Focused())
    {
        field->TakeFocus();
    }
    return field->OnEvent(event);
}

/// @brief Overlays the text dialog of a value row.
///
/// @param base_ui Configurator screen without dialogs.
/// @return Screen with the dialog.
/// @throws None.
Element ConfigMenu::Session::render_text_dialog(Element base_ui)
{
    const auto terminal_size = Terminal::Size();
    const ValueSetting *setting = text_modal_setting_.get();
    std::string title = setting != nullptr ? setting->title : std::string();
    if (setting != nullptr && setting->secret)
    {
        title += text_modal_repeat_ ? " (type it again)" : " (typed text is hidden)";
    }
    Elements rows = {
        hbox({text(" " + title + " ") | bgcolor(kMcCyan) | color(Color::Black) | bold, filler()}),
        separator() | color(kMcBorder) | bgcolor(kMcBlue)};
    if (setting != nullptr && !setting->hint.empty())
    {
        rows.push_back(paragraph(" " + setting->hint) | color(kMcLightCyan));
    }
    rows.push_back(hbox({text(" > ") | color(Color::Yellow), text_modal_field()->Render() | flex}) |
                   bgcolor(kMcInputRecessed));
    if (setting != nullptr && setting->preview)
    {
        // Cached per typed text: the preview may ask Git.
        if (text_modal_preview_input_ != text_modal_buffer_ || !text_modal_preview_ready_)
        {
            text_modal_preview_input_ = text_modal_buffer_;
            text_modal_preview_ = setting->preview(trim_blanks(text_modal_buffer_));
            text_modal_preview_ready_ = true;
        }
        if (!text_modal_preview_.empty())
        {
            rows.push_back(text(" " + text_modal_preview_) | color(Color::GreenLight));
        }
    }
    if (!text_modal_error_.empty())
    {
        rows.push_back(text(" " + text_modal_error_) | color(Color::RedLight) | bold);
    }
    rows.push_back(separator() | color(kMcBorder) | bgcolor(kMcBlue));
    std::string keys = " Enter Apply  |  Esc Cancel";
    if (setting != nullptr && !setting->empty_text.empty())
    {
        keys += "  |  empty = " + setting->empty_text;
    }
    rows.push_back(text(keys + " ") | color(Color::Yellow));
    const Element dialog = vbox(std::move(rows)) | borderStyled(LIGHT, kMcBorder) |
                           bgcolor(kMcBlue) |
                           size(WIDTH, EQUAL, std::clamp(terminal_size.dimx - 10, 30, 76)) | center;
    return dbox({std::move(base_ui), dialog | clear_under}) | flex;
}
} // namespace alfs::tui
