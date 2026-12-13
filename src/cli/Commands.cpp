#include "Commands.hpp"

namespace alfs::cli
{

std::vector<Command> register_commands(CLI::App &app)
{
    // The order defines the subcommand listing in `alfs-builder --help`.
    return {
        register_fetch_command(app),    register_menu_command(app),
        register_check_command(app),    register_doctor_command(app),
        register_plan_command(app),     register_build_command(app),
        register_status_command(app),   register_installed_command(app),
        register_add_command(app),      register_remove_command(app),
        register_report_command(app),   register_files_command(app),
        register_owner_command(app),    register_pack_command(app),
        register_prefetch_command(app), register_image_command(app),
    };
}

} // namespace alfs::cli
