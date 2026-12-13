#include <CLI/CLI.hpp>

#include <exception>
#include <iostream>
#include <vector>

#include "cli/Commands.hpp"

/// @brief Command-line entry point: parses the arguments and runs the chosen subcommand.
///
/// @details Each subcommand lives in its own `src/cli/<Name>Command.cpp`.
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
    const std::vector<alfs::cli::Command> commands = alfs::cli::register_commands(app);

    CLI11_PARSE(app, argc, argv);

    try
    {
        for (const alfs::cli::Command &command : commands)
        {
            if (command.subcommand->parsed())
            {
                return command.run();
            }
        }
    }
    catch (const std::exception &ex)
    {
        std::cerr << "Fatal error: " << ex.what() << "\n";
        return 1;
    }
    return 0;
}
