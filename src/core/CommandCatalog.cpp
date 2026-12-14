#include "alfs/core/CommandCatalog.hpp"

#include <string>
#include <utility>
#include <vector>

namespace alfs::core
{

namespace
{
/// @brief Describes the `-c,--config` option shared by commands that read `distro.toml`.
/// @param help Help text of the option.
/// @return Advanced Path option defaulting to the menu's configuration file.
/// @throws None.
OptionSpec config_option(std::string help)
{
    OptionSpec option;
    option.name = "config";
    option.short_flag = 'c';
    option.type = OptionType::Path;
    option.default_value = "distro.toml";
    option.help = std::move(help);
    option.value_name = "PATH";
    option.config_key = std::string(kConfigFileKey);
    option.advanced = true;
    return option;
}

/// @brief Describes a Flag option.
/// @param name Long name.
/// @param help Help text.
/// @param advanced Whether the menu folds the option away.
/// @return Flag option.
/// @throws None.
OptionSpec flag_option(std::string name, std::string help, bool advanced = false)
{
    OptionSpec option;
    option.name = std::move(name);
    option.type = OptionType::Flag;
    option.help = std::move(help);
    option.advanced = advanced;
    return option;
}

/// @brief Builds the description of `doctor`.
/// @return Options of `doctor`.
/// @throws None.
CommandSpec make_doctor_spec()
{
    OptionSpec feature;
    feature.name = "feature";
    feature.type = OptionType::List;
    feature.default_value = "core,overlay,fetch";
    feature.choices = {"core", "overlay", "fetch", "image", "live"};
    feature.help = "Feature to check";
    feature.value_name = "FEATURE";
    return {
        .name = "doctor",
        .summary = "Check the host programs, versions, and kernel features alfs-next needs",
        .options = {
            feature, flag_option("all", "Check every feature"),
            flag_option("live",
                        "Check for live mode (running system, root) instead of rootless builds"),
            flag_option("no-probe", "Only look for programs; do not start test sandboxes", true)}};
}

/// @brief Builds the description of `fetch`.
/// @return Options of `fetch`.
/// @throws None.
CommandSpec make_fetch_spec()
{
    OptionSpec update = flag_option("update", "Pull latest commits if repositories already exist");
    update.short_flag = 'u';
    return {.name = "fetch",
            .summary = "Clone or update LFS/MLFS/BLFS/GLFS/SLFS XML book repositories",
            .options = {config_option("Path to distro.toml"), update}};
}

/// @brief Builds the description of `check`.
/// @return Options of `check`.
/// @throws None.
CommandSpec make_check_spec()
{
    OptionSpec book;
    book.name = "book";
    book.type = OptionType::Choice;
    book.choices = {"lfs", "mlfs"};
    book.help = "Book to check";
    book.value_name = "BOOK";
    book.config_key = std::string(kBaseBookKey);
    book.required = true;
    return {.name = "check",
            .summary = "Run only the LFS or MLFS host requirements script",
            .options = {book, config_option("Configuration containing the book directory")}};
}
/// @brief Describes a Path option.
/// @param name Long name.
/// @param short_flag Short flag, or `'\0'`.
/// @param default_value Command-line default.
/// @param help Help text.
/// @param advanced Whether the menu folds the option away.
/// @return Path option.
/// @throws None.
OptionSpec path_option(std::string name, char short_flag, std::string default_value,
                       std::string help, bool advanced)
{
    OptionSpec option;
    option.name = std::move(name);
    option.short_flag = short_flag;
    option.type = OptionType::Path;
    option.default_value = std::move(default_value);
    option.help = std::move(help);
    option.value_name = "PATH";
    option.advanced = advanced;
    return option;
}

/// @brief Builds the description of `plan`.
/// @return Options of `plan`.
/// @throws None.
CommandSpec make_plan_spec()
{
    OptionSpec config = config_option("Input distro.toml");
    return {.name = "plan",
            .summary = "Resolve multi-book XML into a content-addressed build-plan directory",
            .options = {
                path_option("out", 'o', std::string(kDefaultPlanDirectory),
                            "Output build-plan directory", false),
                config,
                path_option("rules", 'r', "rules/cycle_breakers.toml",
                            "Cycle breaker TOML rules (placeholders.toml and "
                            "optional_flags.toml are read next to it)",
                            true),
                path_option("optional-flags", '\0', "",
                            "Optional dependency flags TOML (default: optional_flags.toml "
                            "next to the cycle breaker rules)",
                            true),
                flag_option("fetch-books", "Clone missing XML books before resolving plan", true)}};
}
} // namespace

const CommandSpec &plan_command_spec()
{
    static const CommandSpec spec = make_plan_spec();
    return spec;
}

const CommandSpec &doctor_command_spec()
{
    static const CommandSpec spec = make_doctor_spec();
    return spec;
}

const CommandSpec &fetch_command_spec()
{
    static const CommandSpec spec = make_fetch_spec();
    return spec;
}

const CommandSpec &check_command_spec()
{
    static const CommandSpec spec = make_check_spec();
    return spec;
}

std::vector<const CommandSpec *> command_catalog()
{
    return {&fetch_command_spec(), &check_command_spec(), &doctor_command_spec(),
            &plan_command_spec()};
}

const CommandSpec *find_command_spec(std::string_view name)
{
    for (const CommandSpec *spec : command_catalog())
    {
        if (spec->name == name)
        {
            return spec;
        }
    }
    return nullptr;
}

std::optional<std::string> config_option_default(const OptionSpec &option,
                                                 const DistroConfig &config,
                                                 const std::string &config_path)
{
    if (option.config_key == kConfigFileKey)
    {
        return config_path;
    }
    if (option.config_key == kBaseBookKey)
    {
        const bool multilib = config.profile == "glfs" || config.profile.ends_with("mlfs");
        return std::string(multilib ? "mlfs" : "lfs");
    }
    return std::nullopt;
}

} // namespace alfs::core
