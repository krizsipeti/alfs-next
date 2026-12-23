#include "Commands.hpp"

#include "alfs/runner/EventStream.hpp"

#include <cstdio>
#include <exception>
#include <iostream>

namespace alfs::cli
{

std::vector<Command> register_commands(CLI::App &app)
{
    // The order defines the subcommand listing in `alfs-builder --help`.
    return {
        register_fetch_command(app),         register_custom_add_command(app),
        register_custom_update_command(app), register_menu_command(app),
        register_check_command(app),         register_doctor_command(app),
        register_plan_command(app),          register_build_command(app),
        register_status_command(app),        register_installed_command(app),
        register_add_command(app),           register_remove_command(app),
        register_report_command(app),        register_kernel_options_command(app),
        register_files_command(app),         register_owner_command(app),
        register_pack_command(app),          register_prefetch_command(app),
        register_image_command(app),         register_deploy_command(app),
    };
}

std::shared_ptr<std::string> register_events_option(CLI::App &app)
{
    auto target = std::make_shared<std::string>();
    app.add_option("--events", *target,
                   "Write machine-readable JSON-lines events to a file or to fd:N "
                   "(give it before the subcommand)")
        ->type_name("PATH|fd:N");
    return target;
}

int run_parsed_command(const std::vector<Command> &commands, const std::string &events_target,
                       const std::vector<std::string> &argv)
{
    runner::EventStream &events = runner::EventStream::process();
    try
    {
        if (!events_target.empty())
        {
            // A reader such as the menu shows the output live; a pipe would buffer it.
            static_cast<void>(std::setvbuf(stdout, nullptr, _IOLBF, 0));
            events.open(events_target);
        }
        for (const Command &command : commands)
        {
            if (command.subcommand->parsed())
            {
                events.started(command.subcommand->get_name(), argv);
                const int exit_code = command.run();
                events.finished(exit_code);
                return exit_code;
            }
        }
    }
    catch (const std::exception &ex)
    {
        std::cerr << "Fatal error: " << ex.what() << "\n";
        events.message("error", ex.what());
        events.finished(1);
        return 1;
    }
    return 0;
}

} // namespace alfs::cli
