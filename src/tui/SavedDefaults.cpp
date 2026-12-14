#include "alfs/tui/SavedDefaults.hpp"

#include "alfs/core/CommandCatalog.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace alfs::tui
{

namespace
{
/// @brief Name of the saved defaults file inside the history directory.
constexpr const char *kDefaultsFile = "defaults.json";
} // namespace

std::vector<DefaultChange> plan_default_changes(const CommandForm &form)
{
    std::vector<DefaultChange> changes;
    const std::vector<core::OptionSpec> &options = form.spec().options;
    for (std::size_t index = 0; index < options.size(); ++index)
    {
        if (!form.changed(index))
        {
            continue;
        }
        const std::optional<std::string> setting =
            core::config_setting_label(options[index].config_key);
        changes.push_back({.option = options[index].name,
                           .value = form.value(index),
                           .config_key = setting ? options[index].config_key : std::string{},
                           .setting = setting.value_or(std::string{})});
    }
    return changes;
}

SavedDefaults load_saved_defaults(const std::filesystem::path &directory)
{
    std::ifstream input(directory / kDefaultsFile);
    if (!input)
    {
        return {};
    }
    try
    {
        return nlohmann::json::parse(input).get<SavedDefaults>();
    }
    catch (const nlohmann::json::exception &)
    {
        return {};
    }
}

void merge_saved_defaults(SavedDefaults &saved, const CommandForm &form,
                          const std::vector<DefaultChange> &changes)
{
    std::map<std::string, std::string> &command = saved[form.spec().name];
    for (const DefaultChange &change : changes)
    {
        if (!change.config_key.empty())
        {
            continue;
        }
        const auto option =
            std::ranges::find(form.spec().options, change.option, &core::OptionSpec::name);
        if (option != form.spec().options.end() && change.value == option->default_value)
        {
            command.erase(change.option);
        }
        else
        {
            command[change.option] = change.value;
        }
    }
    if (command.empty())
    {
        saved.erase(form.spec().name);
    }
}

void save_saved_defaults(const std::filesystem::path &directory, const SavedDefaults &saved)
{
    std::filesystem::create_directories(directory);
    std::ofstream(directory / kDefaultsFile, std::ios::trunc)
        << nlohmann::json(saved).dump(2) << '\n';
}

} // namespace alfs::tui
