// "Save as default" of the Commands tab: changed option values become the form defaults, in
// distro.toml where the option takes its default from there, otherwise in the menu's own file.

#include "alfs/tui/RunHistory.hpp"
#include "alfs/tui/SavedDefaults.hpp"

#include <exception>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "CommandsPage.hpp"

namespace alfs::tui
{

/// @brief Applies the saved defaults of `.alfs-menu/defaults.json` to every form.
/// @throws None. An unreadable file applies nothing.
void CommandsPage::apply_saved_defaults()
{
    const SavedDefaults saved = load_saved_defaults(run_history_directory(config_path_));
    for (CommandForm &entry : forms_)
    {
        const auto found = saved.find(entry.spec().name);
        entry.set_saved_defaults(found == saved.end() ? std::map<std::string, std::string>{}
                                                      : found->second,
                                 config_, config_path_);
    }
}

/// @brief Asks whether to save the form's changed values as defaults, listing each one.
/// @throws None. A form without changes only shows a message.
void CommandsPage::ask_save_defaults()
{
    pending_defaults_ = plan_default_changes(form());
    if (pending_defaults_.empty())
    {
        message_ = "Nothing to save: every option shows its default.";
        return;
    }
    prompt_ = RunPrompt::SaveDefaults;
}

/// @brief Describes what "Save as default" writes, one change per line.
/// @return Text for the question's body.
/// @throws None.
std::string CommandsPage::describe_default_changes() const
{
    const std::string store = (run_history_directory(config_path_) / "defaults.json").string();
    std::string text;
    for (const DefaultChange &change : pending_defaults_)
    {
        const std::string value = change.value.empty() ? "(not set)" : change.value;
        text += " --" + change.option + " " + value + "  ->  " +
                (change.setting.empty() ? store + " (" + form().spec().name + ")"
                                        : config_path_ + " " + change.setting) +
                "\n";
    }
    return text;
}

/// @brief Writes the pending defaults and makes them the form defaults of every form.
/// @throws None. A failure is shown in `message_`; nothing is half-applied to the forms.
void CommandsPage::save_defaults()
{
    std::vector<std::pair<std::string, std::string>> settings;
    for (const DefaultChange &change : pending_defaults_)
    {
        if (!change.config_key.empty())
        {
            settings.emplace_back(change.config_key, change.value);
        }
    }
    try
    {
        if (!settings.empty())
        {
            const std::optional<std::string> error =
                host_.save_defaults ? host_.save_defaults(settings)
                                    : std::optional<std::string>("no configuration to write");
            if (error)
            {
                message_ = "Cannot save the defaults: " + *error;
                return;
            }
        }
        const std::filesystem::path directory = run_history_directory(config_path_);
        SavedDefaults saved = load_saved_defaults(directory);
        merge_saved_defaults(saved, form(), pending_defaults_);
        save_saved_defaults(directory, saved);
    }
    catch (const std::exception &error)
    {
        message_ = "Cannot save the defaults: " + std::string(error.what());
        return;
    }
    for (CommandForm &entry : forms_)
    {
        entry.refresh_defaults(config_, config_path_);
    }
    apply_saved_defaults();
    plan_freshness_.reset();
    message_ = "Saved " + std::to_string(pending_defaults_.size()) + " default(s).";
}

} // namespace alfs::tui
