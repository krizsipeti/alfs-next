#include <CLI/CLI.hpp>

#include <memory>
#include <string>
#include <vector>

#include "cli/Commands.hpp"

/// @brief Command-line entry point: parses the arguments and runs the chosen subcommand.
///
/// @details Each subcommand lives in its own `src/cli/<Name>Command.cpp`;
/// `run_parsed_command` runs it and writes the `--events` stream.
///
/// @param argc Number of command-line arguments.
/// @param argv Command-line argument values.
/// @return The subcommand's exit code; 1 on a fatal error.
/// @throws None.
int main(int argc, char **argv)
{
    CLI::App app{"alfs-next: Modern Unified LFS/MLFS/BLFS/GLFS/SLFS Builder"};
    app.set_help_flag("-h,--help", "Print this help message and exit");
    app.require_subcommand(1);
    const std::shared_ptr<std::string> events_target = alfs::cli::register_events_option(app);
    const std::vector<alfs::cli::Command> commands = alfs::cli::register_commands(app);

    CLI11_PARSE(app, argc, argv);

    const std::vector<std::string> arguments(argv, argv + argc);
    return alfs::cli::run_parsed_command(commands, *events_target, arguments);
}
