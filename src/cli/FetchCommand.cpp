#include "alfs/parser/BookFetcher.hpp"

#include <memory>
#include <string>

#include "CommandSupport.hpp"
#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `fetch`.
struct FetchOptions
{
    std::string config_path = kDefaultConfigPath;
    bool update = false;
};

/// @brief Clones missing book repositories, optionally pulling existing ones.
/// @param options Parsed options.
/// @return Exit code 0.
/// @throws std::runtime_error If a repository cannot be cloned or updated.
int run_fetch(const FetchOptions &options)
{
    const core::DistroConfig config = load_config_if_present(options.config_path);
    parser::BookFetcher::sync_all(config, options.update);
    return 0;
}
} // namespace

Command register_fetch_command(CLI::App &app)
{
    auto options = std::make_shared<FetchOptions>();
    CLI::App *command = app.add_subcommand(
        "fetch", "Clone or update LFS/MLFS/BLFS/GLFS/SLFS XML book repositories");
    command->add_option("-c,--config", options->config_path, "Path to distro.toml");
    command->add_flag("-u,--update", options->update,
                      "Pull latest commits if repositories already exist");
    return {command, [options] { return run_fetch(*options); }};
}

} // namespace alfs::cli
