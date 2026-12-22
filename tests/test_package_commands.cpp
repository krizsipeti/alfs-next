#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/PackageRemoval.hpp"
#include "alfs/tui/CommandForm.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

/// @brief Finds the index of an option of a spec.
/// @param spec Command description.
/// @param name Option name.
/// @return Index in `spec.options`.
/// @throws std::runtime_error If the spec has no such option.
std::size_t index_of(const alfs::core::CommandSpec &spec, const std::string &name)
{
    const auto found = std::ranges::find(spec.options, name, &alfs::core::OptionSpec::name);
    require(found != spec.options.end(), spec.name + " has --" + name);
    return static_cast<std::size_t>(found - spec.options.begin());
}

/// @brief Lists the options the menu shows before "Advanced options".
/// @param spec Command description.
/// @return Option names in order.
/// @throws None.
std::vector<std::string> common_options(const alfs::core::CommandSpec &spec)
{
    std::vector<std::string> names;
    for (const alfs::core::OptionSpec &option : spec.options)
    {
        if (!option.advanced)
        {
            names.push_back(option.name);
        }
    }
    return names;
}

/// @brief Checks the five package specs: common options, pickers, links, and preview flags.
/// @throws std::runtime_error If a spec is wrong.
void test_specs()
{
    using alfs::core::CommandSpec;
    const CommandSpec &installed = alfs::core::installed_command_spec();
    const CommandSpec &files = alfs::core::files_command_spec();
    const CommandSpec &owner = alfs::core::owner_command_spec();
    const CommandSpec &add = alfs::core::add_command_spec();
    const CommandSpec &remove = alfs::core::remove_command_spec();
    require(common_options(installed) ==
                std::vector<std::string>{"rootfs", "explicit-only", "upgradable"},
            "common installed options");
    require(common_options(files) == std::vector<std::string>{"node_id", "rootfs"} &&
                common_options(owner) == std::vector<std::string>{"path", "rootfs"},
            "common files and owner options");
    require(common_options(remove) == std::vector<std::string>{"packages", "rootfs", "live",
                                                               "recursive", "autoremove", "force",
                                                               "dry-run"},
            "common remove options");
    require(common_options(add).front() == "packages" && add.options.size() == 36,
            "add keeps all its options");
    require(add.options[index_of(add, "offline")].type == alfs::core::OptionType::Flag &&
                add.options[index_of(add, "accept-system-config")].type ==
                    alfs::core::OptionType::Flag,
            "add has the --offline and --accept-system-config flags");
    require(files.options.front().picker == alfs::core::kInstalledPackagePicker &&
                remove.options.front().picker == alfs::core::kInstalledPackagePicker,
            "installed-package pickers");
    require(remove.preview_flag == "dry-run" && add.preview_flag == "dry-run" &&
                add.confirm_flag == "yes" && installed.preview_flag.empty(),
            "preview and confirmation flags");
    require(remove.options[index_of(remove, "live")].dangerous &&
                remove.options[index_of(remove, "force")].dangerous &&
                remove.options[index_of(remove, "live")].excludes ==
                    std::vector<std::string>{"rootfs"},
            "dangerous remove options");
    require(installed.options[index_of(installed, "plan")].needs ==
                    std::vector<std::string>{"upgradable"} &&
                add.options[index_of(add, "yes")].needs == std::vector<std::string>{"register"},
            "needs links");
    for (const char *name : {"installed", "files", "owner", "add", "remove"})
    {
        require(alfs::core::find_command_spec(name) != nullptr, std::string(name) + " is listed");
    }
}

/// @brief Checks that an option whose `needs` are not set is left off the command line.
/// @throws std::runtime_error If the arguments are wrong.
void test_needs_in_arguments()
{
    const alfs::core::CommandSpec &spec = alfs::core::installed_command_spec();
    std::vector<std::string> texts(spec.options.size());
    for (std::size_t index = 0; index < spec.options.size(); ++index)
    {
        texts[index] = spec.options[index].default_value;
    }
    texts[index_of(spec, "plan")] = "build-plan";
    require(!alfs::core::option_needs_met(spec, index_of(spec, "plan"), texts),
            "--plan needs --upgradable");
    require(alfs::core::build_command_arguments(spec, texts).empty(),
            "--plan is left out without --upgradable");
    texts[index_of(spec, "upgradable")] = "true";
    require(alfs::core::build_command_arguments(spec, texts) ==
                std::vector<std::string>{"--upgradable", "--plan", "build-plan"},
            "--plan is written with --upgradable");
    require(alfs::core::option_is_set(spec.options[index_of(spec, "upgradable")], "true") &&
                !alfs::core::option_is_set(spec.options[index_of(spec, "rootfs")], "/mnt/lfs"),
            "a default is not set");
}

/// @brief Checks `CommandForm::applies` and the `excludes` check of `validation_error`.
/// @throws std::runtime_error If the form accepts a conflict.
void test_form_links()
{
    const alfs::core::DistroConfig config;
    const alfs::core::CommandSpec &spec = alfs::core::remove_command_spec();
    alfs::tui::CommandForm form(spec, config, "distro.toml");
    require(!form.set_value(index_of(spec, "packages"), "t:a"), "set the packages");
    require(!form.validation_error(), "a plain remove is valid");
    require(!form.set_value(index_of(spec, "live"), "true"), "set --live");
    require(!form.validation_error(), "--live with the default rootfs is valid");
    require(!form.set_value(index_of(spec, "rootfs"), "/srv/target"), "set --rootfs");
    require(form.validation_error() == "--live cannot be used with --rootfs",
            "--live excludes --rootfs");

    const alfs::core::CommandSpec &add = alfs::core::add_command_spec();
    alfs::tui::CommandForm add_form(add, config, "distro.toml");
    require(!add_form.applies(index_of(add, "yes")), "--yes needs --register");
    require(!add_form.set_value(index_of(add, "register"), "true"), "set --register");
    require(add_form.applies(index_of(add, "yes")), "--yes applies with --register");
}

/// @brief Creates a scratch target with three installed packages; `t:b` needs `t:a`.
/// @return Directory holding `rootfs`.
/// @throws std::filesystem::filesystem_error If it cannot be created.
std::filesystem::path make_target()
{
    const std::filesystem::path directory = alfs::test::make_temp_dir("alfs-package-commands");
    std::filesystem::remove_all(directory);
    const std::filesystem::path rootfs = directory / "rootfs";
    alfs::runner::InstalledDatabase database;
    for (const std::string name : {"a", "b", "c"})
    {
        const std::string id = "t:" + name;
        alfs::runner::InstalledPackageRecord record;
        record.node_id = id;
        record.name = name + "-1.0";
        record.version = "1.0";
        record.book = "blfs";
        record.explicit_install = name == "c";
        record.dependencies_recorded = true;
        if (name == "b")
        {
            record.dependencies = {"t:a"};
        }
        database.packages.emplace(id, record);
        const std::filesystem::path file = rootfs / "usr/bin" / name;
        std::filesystem::create_directories(file.parent_path());
        std::ofstream(file) << name;
        alfs::runner::PackageManifest manifest{.node_id = id, .node_hash = "h", .files = {}};
        manifest.files.push_back({.path = "/usr/bin/" + name,
                                  .type = "file",
                                  .size = 1,
                                  .mode = 0755,
                                  .sha256 = alfs::runner::compute_file_sha256(file)});
        alfs::runner::save_package_manifest(manifest,
                                            alfs::runner::package_manifest_path(rootfs, id));
    }
    alfs::runner::save_installed_database(rootfs, database);
    return directory;
}

/// @brief Runs `alfs-builder --events` in a directory.
/// @param directory Working directory.
/// @param arguments Subcommand and options.
/// @return Exit status of the shell and the `summary` event, if any.
/// @throws std::runtime_error If the events cannot be parsed.
std::pair<int, std::optional<nlohmann::json>> run_events(const std::filesystem::path &directory,
                                                         const std::string &arguments)
{
    std::filesystem::remove(directory / "events.jsonl");
    const std::string command = "cd '" + directory.string() +
                                "' && '" ALFS_BUILDER_PATH "' --events events.jsonl " + arguments +
                                " > out.txt 2>&1";
    // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
    const int status = std::system(command.c_str());
    std::optional<nlohmann::json> summary;
    std::ifstream input(directory / "events.jsonl");
    for (std::string text; std::getline(input, text);)
    {
        nlohmann::json event = nlohmann::json::parse(text);
        if (event.value("event", "") == "summary")
        {
            summary = std::move(event);
        }
    }
    return {status, summary};
}

/// @brief Returns the value of a summary item.
/// @param summary `summary` event.
/// @param label Item label.
/// @return The value, or an empty string.
/// @throws None.
std::string item_of(const nlohmann::json &summary, const std::string &label)
{
    for (const nlohmann::json &item : summary.value("items", nlohmann::json::array()))
    {
        if (item.value("label", "") == label)
        {
            return item.value("value", "");
        }
    }
    return "";
}

/// @brief Checks the summaries of `installed`, `files`, `owner`, and `remove` on a target.
/// @throws std::runtime_error If an event or the target is wrong.
void test_command_events()
{
    const std::filesystem::path directory = make_target();
    auto [status, summary] = run_events(directory, "installed --rootfs rootfs");
    require(status == 0 && summary && summary->value("title", "") == "3 installed package(s)" &&
                item_of(*summary, "t:c") == "1.0, explicit",
            "installed lists the database");
    std::tie(status, summary) = run_events(directory, "installed --plan x");
    require(status != 0, "--plan needs --upgradable on the command line too");
    std::tie(status, summary) = run_events(directory, "files t:a --rootfs rootfs");
    require(status == 0 && summary && item_of(*summary, "Files") == "1", "files counts");
    std::tie(status, summary) = run_events(directory, "owner /usr/bin/b --rootfs rootfs");
    require(status == 0 && summary && item_of(*summary, "t:b") == "file", "owner names t:b");

    std::tie(status, summary) = run_events(directory, "remove t:a --rootfs rootfs --dry-run -r");
    require(status == 0 && summary && summary->value("title", "") == "Removal preview" &&
                item_of(*summary, "Dependents") == "t:b" &&
                std::filesystem::exists(directory / "rootfs/usr/bin/a"),
            "a preview names the dependents and removes nothing");
    std::tie(status, summary) = run_events(directory, "remove t:a --rootfs rootfs -r");
    require(status == 0 && summary && item_of(*summary, "Removed") == "2 package(s)" &&
                !std::filesystem::exists(directory / "rootfs/usr/bin/a") &&
                std::filesystem::exists(directory / "rootfs/usr/bin/c"),
            "remove takes t:a and t:b");
    std::filesystem::remove_all(directory);
}

/// @brief Retries the original CLI request after every still-pending removal interruption.
/// @throws std::runtime_error If the CLI does not recover the interrupted package and continue.
void test_remove_cli_retries_after_recovery()
{
    // JournalRemoved is the commit point; all earlier failpoints leave a transaction to replay.
    const std::vector<alfs::runner::RemovalUpdate> interruption_points = {
        alfs::runner::RemovalUpdate::JournalCreated, alfs::runner::RemovalUpdate::FilesRemoved,
        alfs::runner::RemovalUpdate::ManifestRemoved,
        alfs::runner::RemovalUpdate::InstalledDatabaseUpdated,
        alfs::runner::RemovalUpdate::CheckpointUpdated};
    for (const alfs::runner::RemovalUpdate interruption_point : interruption_points)
    {
        const std::filesystem::path directory = make_target();
        const std::filesystem::path rootfs = directory / "rootfs";
        const std::filesystem::path logs = directory / "logs";
        alfs::runner::RemovalOptions options;
        options.rootfs_dir = rootfs;
        options.log_dir = logs;
        const alfs::runner::InstalledDatabase database =
            alfs::runner::load_installed_database(rootfs);
        const alfs::runner::RemovalPlan plan =
            alfs::runner::plan_package_removal(database, {"t:b", "t:c"}, options);
        bool injected = false;
        options.after_update_for_testing =
            [interruption_point, &injected](alfs::runner::RemovalUpdate update)
        {
            if (update == interruption_point)
            {
                injected = true;
                throw std::runtime_error("injected removal interruption");
            }
        };
        try
        {
            (void)alfs::runner::execute_package_removal(plan, options);
        }
        catch (const std::runtime_error &error)
        {
            require(injected && std::string(error.what()) == "injected removal interruption",
                    "Only the selected failpoint should interrupt the removal");
        }
        require(injected, "The removal should be interrupted at each selected durable update");
        require(std::filesystem::exists(rootfs / "var/lib/alfs/pending-removal.json"),
                "Each selected interruption should leave a pending journal");

        const auto [status, summary] =
            run_events(directory, "remove t:b t:c --rootfs rootfs --logs logs");
        if (status != 0)
        {
            std::ifstream output_file(directory / "out.txt");
            const std::string output((std::istreambuf_iterator<char>(output_file)), {});
            throw std::runtime_error("Retrying the original remove command failed:\n" + output);
        }
        const std::string summarized_packages = summary ? item_of(*summary, "Packages") : "";
        require(summary && summary->value("title", "") == "Removed packages" &&
                    summarized_packages.find("t:b") != std::string::npos &&
                    summarized_packages.find("t:c") != std::string::npos &&
                    item_of(*summary, "Removed") == "2 package(s)",
                "The CLI summary should count the recovered package and the remaining request");
        require(!std::filesystem::exists(rootfs / "var/lib/alfs/pending-removal.json"),
                "The CLI retry should finish recovery and remove the next package");
        require(std::filesystem::exists(rootfs / "usr/bin/a") &&
                    !std::filesystem::exists(rootfs / "usr/bin/b") &&
                    !std::filesystem::exists(rootfs / "usr/bin/c"),
                "The retry should preserve unrelated packages and remove both requested ones");
        const alfs::runner::InstalledDatabase remaining =
            alfs::runner::load_installed_database(rootfs);
        require(remaining.packages.size() == 1 && remaining.packages.contains("t:a"),
                "The retry should record both removals and preserve the other database entry");
        std::filesystem::remove_all(directory);
    }
}
} // namespace

/// @brief Runs the installed, files, owner, add, and remove command tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("specs", test_specs);
    cases.run("needs_in_arguments", test_needs_in_arguments);
    cases.run("form_links", test_form_links);
    cases.run("command_events", test_command_events);
    cases.run("remove_cli_retries_after_recovery", test_remove_cli_retries_after_recovery);
    return cases.finish();
}
