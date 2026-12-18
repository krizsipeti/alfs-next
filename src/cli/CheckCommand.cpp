#include "alfs/core/CommandCatalog.hpp"
#include "alfs/parser/HostRequirements.hpp"
#include "alfs/runner/EventStream.hpp"

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "CommandSupport.hpp"
#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Runs the LFS or MLFS book's `version-check.sh` on the host.
/// @param options Parsed options (see `core::check_command_spec`).
/// @return Exit code 0 when the host meets the requirements.
/// @throws std::runtime_error If the check fails or the book cannot be read.
int run_check(const core::OptionValues &options)
{
    const core::DistroConfig config = load_config_option(options);
    const bool lfs = options.text("book") == "lfs";
    const std::string book_name = lfs ? "LFS" : "MLFS";
    std::cout << "Checking host requirements using the " << book_name << " book...\n";
    runner::EventStream &events = runner::EventStream::process();
    const std::string id = "host-requirements/" + book_name;
    events.step(id, book_name + " version-check.sh", "running", "");
    const auto result = parser::HostRequirements::run(lfs ? config.lfs_dir : config.mlfs_dir);
    std::cout << result.output;
    events.step(id, book_name + " version-check.sh", result.passed ? "ok" : "failed", "");
    if (!result.passed)
    {
        throw std::runtime_error(book_name + " host requirements check failed.");
    }
    return 0;
}
} // namespace

Command register_check_command(CLI::App &app)
{
    auto options = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::check_command_spec(), options);
    return {.subcommand = command, .run = [options] { return run_check(*options); }};
}

} // namespace alfs::cli
