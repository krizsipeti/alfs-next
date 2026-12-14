#include "alfs/core/CommandCatalog.hpp"
#include "alfs/parser/BookFetcher.hpp"

#include <memory>

#include "CommandSupport.hpp"
#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Clones missing book repositories, optionally pulling existing ones.
/// @param options Parsed options (see `core::fetch_command_spec`).
/// @return Exit code 0.
/// @throws std::runtime_error If a repository cannot be cloned or updated.
int run_fetch(const core::OptionValues &options)
{
    const core::DistroConfig config = load_config_if_present(options.text("config"));
    parser::BookFetcher::sync_all(config, options.flag("update"));
    return 0;
}
} // namespace

Command register_fetch_command(CLI::App &app)
{
    auto options = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::fetch_command_spec(), options);
    return {command, [options] { return run_fetch(*options); }};
}

} // namespace alfs::cli
