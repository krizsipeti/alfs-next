#include "alfs/core/CommandCatalog.hpp"

#include <string>
#include <utility>
#include <vector>

#include "CatalogOptions.hpp"

namespace alfs::core
{

namespace
{
using namespace catalog_detail;

/// @brief Describes the `--file` option that names the custom packages file.
/// @return Advanced Path option without a default (the configuration's `[books].custom_file`).
/// @throws None.
OptionSpec custom_file_option()
{
    return path_option("file", 'f', "",
                       "Custom packages file (default: [books].custom_file of the configuration)",
                       true);
}

/// @brief Builds the description of `custom-update`.
/// @return Options of `custom-update`.
/// @throws None.
CommandSpec make_custom_update_spec()
{
    OptionSpec packages;
    packages.name = "packages";
    packages.type = OptionType::List;
    packages.help = "IDs of the tracked custom packages to update (default: all of them)";
    packages.value_name = "ID";
    packages.positional = true;
    OptionSpec check = flag_option(
        "check", "Only report newer upstream releases; download nothing and keep the lock");
    OptionSpec refresh = flag_option(
        "refresh", "Download the locked releases again and record their checksums anew", true);
    refresh.excludes = {"check"};
    OptionSpec cache = source_cache_dir_option();
    cache.help = "Also keep the downloaded sources in this directory for build and prefetch "
                 "(overrides [build].source_cache_dir)";
    return {.name = "custom-update",
            .summary = "Look up the newest upstream releases of the tracked custom packages and "
                       "record them in the lock",
            .options = {packages, check, refresh, custom_file_option(), cache,
                        config_option("Configuration naming the custom packages file")}};
}
} // namespace

const CommandSpec &custom_update_command_spec()
{
    static const CommandSpec spec = make_custom_update_spec();
    return spec;
}

} // namespace alfs::core
