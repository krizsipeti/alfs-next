#include "alfs/parser/HostRequirements.hpp"

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "CommandSupport.hpp"
#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `check`.
struct CheckOptions
{
    std::string config_path = kDefaultConfigPath;
    std::string book;
};

/// @brief Runs the LFS or MLFS book's `version-check.sh` on the host.
/// @param options Parsed options.
/// @return Exit code 0 when the host meets the requirements.
/// @throws std::runtime_error If the check fails or the book cannot be read.
int run_check(const CheckOptions &options)
{
    const core::DistroConfig config = load_config_if_present(options.config_path);
    const bool lfs = options.book == "lfs";
    const std::string book_name = lfs ? "LFS" : "MLFS";
    std::cout << "Checking host requirements using the " << book_name << " book...\n";
    const auto result = parser::HostRequirements::run(lfs ? config.lfs_dir : config.mlfs_dir);
    std::cout << result.output;
    if (!result.passed)
    {
        throw std::runtime_error(book_name + " host requirements check failed.");
    }
    return 0;
}
} // namespace

Command register_check_command(CLI::App &app)
{
    auto options = std::make_shared<CheckOptions>();
    CLI::App *command =
        app.add_subcommand("check", "Run only the LFS or MLFS host requirements script");
    command->add_option("--book", options->book, "Book to check (lfs or mlfs)")
        ->required()
        ->check(CLI::IsMember(std::vector<std::string>{"lfs", "mlfs"}));
    command->add_option("-c,--config", options->config_path,
                        "Configuration containing the book directory");
    return {command, [options] { return run_check(*options); }};
}

} // namespace alfs::cli
