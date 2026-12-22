#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/SourcePrefetcher.hpp"
#include "alfs/tui/CommandForm.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

/// @brief Creates an empty scratch directory.
/// @param name Directory name below the temporary directory.
/// @return Directory path.
/// @throws std::filesystem::filesystem_error If it cannot be created.
std::filesystem::path scratch_directory(const std::string &name)
{
    const std::filesystem::path directory = alfs::test::make_temp_dir(name);
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    return directory;
}

/// @brief Writes a text file, creating its directory.
/// @param path File path.
/// @param text Content.
/// @throws std::filesystem::filesystem_error If the directory cannot be created.
void write_file(const std::filesystem::path &path, const std::string &text)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path) << text;
}

/// @brief Finds an option of a spec.
/// @param spec Command description.
/// @param name Option name.
/// @return The option.
/// @throws std::runtime_error If the spec has no such option.
const alfs::core::OptionSpec &option_of(const alfs::core::CommandSpec &spec,
                                        const std::string &name)
{
    const auto found = std::ranges::find(spec.options, name, &alfs::core::OptionSpec::name);
    require(found != spec.options.end(), spec.name + " has --" + name);
    return *found;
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

/// @brief Checks the `prefetch`, `image`, and `pack` specs and their `distro.toml` defaults.
/// @throws std::runtime_error If a spec or default is wrong.
void test_specs_and_defaults()
{
    const alfs::core::CommandSpec &prefetch = alfs::core::prefetch_command_spec();
    const alfs::core::CommandSpec &image = alfs::core::image_command_spec();
    const alfs::core::CommandSpec &pack = alfs::core::pack_command_spec();
    require(common_options(prefetch) == std::vector<std::string>{"plan", "rootfs", "sources",
                                                                 "source-cache-dir", "jobs",
                                                                 "verify-only"},
            "common prefetch options");
    require(common_options(image) ==
                std::vector<std::string>{"plan", "rootfs", "output", "format", "boot", "dry-run"},
            "common image options");
    require(common_options(pack) == std::vector<std::string>{"plan", "rootfs", "format", "out"},
            "common pack options");
    require(option_of(image, "output").overwrites && option_of(pack, "format").required, "markers");
    for (const char *name : {"prefetch", "image", "pack"})
    {
        require(alfs::core::find_command_spec(name) != nullptr, std::string(name) + " is listed");
    }

    alfs::core::DistroConfig config;
    config.image_output = "out/disk.qcow2";
    config.image_boot_mode = "uefi";
    config.image_esp_size_mb = 512;
    config.package_format = "none";
    const auto default_of = [&config](const alfs::core::CommandSpec &spec, const std::string &name)
    {
        return alfs::core::config_option_default(option_of(spec, name), config, "distro.toml");
    };
    require(default_of(image, "output") == "out/disk.qcow2" &&
                default_of(image, "boot") == "uefi" && default_of(image, "esp-size") == "512" &&
                !default_of(image, "format"),
            "image defaults; the format follows the output suffix");
    require(!default_of(pack, "format") && !default_of(prefetch, "source-cache-dir"),
            "no default for the format none or an empty cache");
    config.package_format = "deb";
    config.source_cache_dir = "/var/cache/src";
    require(default_of(pack, "format") == "deb" &&
                default_of(prefetch, "source-cache-dir") == "/var/cache/src",
            "pack and prefetch defaults");
}

/// @brief Checks `CommandForm::existing_output`.
/// @throws std::runtime_error If the question is asked at the wrong time.
void test_existing_output()
{
    const std::filesystem::path directory = scratch_directory("alfs-existing-output");
    const alfs::core::DistroConfig config;
    alfs::tui::CommandForm form(alfs::core::image_command_spec(), config, "distro.toml");
    const auto index = [&form](const std::string &name)
    {
        const auto &options = form.spec().options;
        return static_cast<std::size_t>(
            std::ranges::find(options, name, &alfs::core::OptionSpec::name) - options.begin());
    };
    const std::string output = (directory / "disk.img").string();
    require(!form.set_value(index("output"), output), "set the output");
    require(!form.existing_output(), "a missing file is not replaced");
    write_file(output, "old");
    require(form.existing_output() == output, "an existing file is reported");
    require(!form.set_value(index("dry-run"), "true"), "set dry-run");
    require(!form.existing_output(), "a dry run writes nothing");
    std::filesystem::remove_all(directory);
}

/// @brief Creates a plan of two packages with one source artifact each.
/// @param cache Directory that receives the artifacts.
/// @return Plan.
/// @throws None.
alfs::core::BuildPlan make_plan(const std::filesystem::path &cache)
{
    alfs::core::BuildPlan plan;
    plan.target_arch = "x86_64";
    plan.distro_name = "test";
    for (const std::string id : {"t:a", "t:b"})
    {
        alfs::core::PackageNode node;
        node.node_id = id;
        node.name = id.substr(2) + "-1.0";
        node.version = "1.0";
        node.context = alfs::core::ExecContext::HostCrossUser;
        node.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
        const std::string filename = id.substr(2) + "-1.0.tar";
        write_file(cache / filename, "source of " + id);
        node.artifacts.push_back({.url = "https://invalid.example/" + filename,
                                  .filename = filename,
                                  .hash_algo = "",
                                  .checksum = "",
                                  .is_patch = false});
        plan.execution_order.push_back(id);
        plan.nodes.emplace(id, std::move(node));
    }
    return plan;
}

/// @brief Checks that `SourcePrefetcher` reports every artifact through `on_artifact`.
/// @throws std::runtime_error If a call is missing.
void test_prefetch_callback()
{
    const std::filesystem::path directory = scratch_directory("alfs-prefetch-callback");
    alfs::runner::PrefetchOptions options;
    options.sources_dir = directory / "sources";
    options.source_cache_dir = directory / "cache";
    options.quiet = true;
    std::mutex mutex;
    std::vector<std::pair<std::size_t, std::string>> calls;
    options.on_artifact =
        [&](std::size_t done, std::size_t total, const std::string &filename, bool succeeded)
    {
        const std::scoped_lock lock(mutex);
        require(total == 2 && succeeded, "both artifacts come from the cache");
        calls.emplace_back(done, filename);
    };
    const alfs::runner::SourcePrefetcher prefetcher(options);
    const alfs::runner::PrefetchSummary summary =
        prefetcher.prefetch_plan(make_plan(directory / "cache"));
    require(summary.copied_from_cache == 2 && calls.size() == 2 && calls.back().first == 2,
            "on_artifact counts the artifacts done");
    std::filesystem::remove_all(directory);
}

/// @brief Runs `alfs-builder --events` in a directory.
/// @param directory Working directory.
/// @param arguments Subcommand and options.
/// @return Every event written.
/// @throws std::runtime_error If the command fails.
std::vector<nlohmann::json> run_events(const std::filesystem::path &directory,
                                       const std::string &arguments)
{
    std::filesystem::remove(directory / "events.jsonl");
    const std::string command = "cd '" + directory.string() +
                                "' && '" ALFS_BUILDER_PATH "' --events events.jsonl " + arguments +
                                " > out.txt 2>&1";
    // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
    require(std::system(command.c_str()) == 0, arguments + " succeeds");
    std::vector<nlohmann::json> events;
    std::ifstream input(directory / "events.jsonl");
    for (std::string text; std::getline(input, text);)
    {
        events.push_back(nlohmann::json::parse(text));
    }
    return events;
}

/// @brief Returns the value of a `summary` item.
/// @param events Events of a run.
/// @param label Item label.
/// @return The value, or nothing without a summary or item.
/// @throws None.
std::optional<std::string> summary_item(const std::vector<nlohmann::json> &events,
                                        const std::string &label)
{
    for (const nlohmann::json &event : events)
    {
        if (event.value("event", "") != "summary")
        {
            continue;
        }
        for (const nlohmann::json &item : event.value("items", nlohmann::json::array()))
        {
            if (item.value("label", "") == label)
            {
                return item.value("value", "");
            }
        }
    }
    return std::nullopt;
}

/// @brief Counts the events of a type.
/// @param events Events of a run.
/// @param type Event type.
/// @return Number of matching events.
/// @throws None.
std::size_t count_of(const std::vector<nlohmann::json> &events, const std::string &type)
{
    return static_cast<std::size_t>(std::ranges::count_if(
        events, [&type](const nlohmann::json &event) { return event.value("event", "") == type; }));
}

/// @brief Checks the events of `prefetch`, `pack`, and `image --dry-run` on a saved plan.
/// @throws std::runtime_error If an event is missing or wrong.
void test_command_events()
{
    const std::filesystem::path directory = scratch_directory("alfs-output-commands");
    alfs::core::save_build_plan(make_plan(directory / "cache"), directory / "plan");
    const std::vector<nlohmann::json> prefetch =
        run_events(directory, "prefetch --plan plan --sources sources --source-cache-dir cache");
    require(count_of(prefetch, "progress") == 2 && summary_item(prefetch, "From the cache") == "2",
            "prefetch writes progress and a summary");

    const std::filesystem::path rootfs = directory / "rootfs";
    write_file(rootfs / "usr/bin/a", "binary");
    alfs::runner::PackageManifest manifest{.node_id = "t:a", .node_hash = "h", .files = {}};
    manifest.files.push_back({.path = "/usr/bin/a",
                              .type = "file",
                              .size = 6,
                              .mode = 0755,
                              .sha256 = alfs::runner::compute_file_sha256(rootfs / "usr/bin/a")});
    alfs::runner::save_package_manifest(manifest,
                                        alfs::runner::package_manifest_path(rootfs, "t:a"));
    const std::vector<nlohmann::json> pack =
        run_events(directory, "pack --plan plan --rootfs rootfs --format tar.zst --out pkgs");
    require(count_of(pack, "progress") == 2 && summary_item(pack, "Packages") == "1" &&
                std::filesystem::is_directory(directory / "pkgs") &&
                !std::filesystem::is_empty(directory / "pkgs"),
            "pack exports the package with a manifest");

    write_file(rootfs / "boot/vmlinuz-6.1", "kernel");
    const std::vector<nlohmann::json> image =
        run_events(directory, "image --plan plan --rootfs rootfs --dry-run -o disk.img");
    require(summary_item(image, "Output") == "disk.img" && count_of(image, "step") == 0,
            "a dry run writes only the summary");
    require(!std::filesystem::exists(directory / "disk.img"), "and no image");
    std::filesystem::remove_all(directory);
}

/// @brief Checks that `needs_network` leaves `meson setup` and `cmake` without offline flags.
/// @throws std::runtime_error If offline download-disabling flags are injected when network is
/// enabled.
void test_needs_network_preserves_meson_and_cmake_downloads()
{
    const std::filesystem::path directory = scratch_directory("alfs-needs-network-commands");
    alfs::core::BuildPlan plan;
    plan.target_arch = "x86_64";
    plan.distro_name = "test";
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script =
        "#!/bin/bash\n"
        "# A script to list version numbers of critical development tools\n"
        "LC_ALL=C\n"
        "ver_check() { printf 'OK: %s\\n' \"$1\"; }\n"
        "ver_kernel() { printf 'OK: Linux Kernel\\n'; }\n"
        "ver_check Coreutils sort 8.1\n"
        "ver_check Bash bash 3.2\n";

    alfs::core::PackageNode online_node;
    online_node.node_id = "blfs:mesa";
    online_node.name = "Mesa";
    online_node.context = alfs::core::ExecContext::ChrootRoot;
    online_node.needs_network = true;
    online_node.steps.push_back({alfs::core::CommandRole::Build,
                                 {"meson setup .. --prefix=/usr && cmake -B build -S ."},
                                 false});
    plan.execution_order.push_back(online_node.node_id);
    plan.nodes.emplace(online_node.node_id, std::move(online_node));

    const std::filesystem::path plan_path = directory / "plan.json";
    alfs::core::save_build_plan(plan, plan_path);

    const std::string command = "cd '" + directory.string() +
                                "' && '" ALFS_BUILDER_PATH
                                "' build --plan plan.json --rootfs rootfs --dry-run > out.txt 2>&1";
    // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
    const int rc = std::system(command.c_str());

    std::ifstream out(directory / "out.txt");
    const std::string output((std::istreambuf_iterator<char>(out)),
                             std::istreambuf_iterator<char>());
    require(rc == 0, "dry-run build succeeds: " + output);
    require(output.find("meson setup .. --prefix=/usr") != std::string::npos,
            "meson setup runs without --wrap-mode=nodownload when needs_network is true");
    require(output.find("--wrap-mode=nodownload") == std::string::npos &&
                output.find("-DFETCHCONTENT_FULLY_DISCONNECTED=ON") == std::string::npos,
            "offline flags are omitted when needs_network is true");
    std::filesystem::remove_all(directory);
}

/// @brief Checks that `build --offline` refuses a `needs_network` plan and accepts an offline one.
/// @throws std::runtime_error If the refusal, the acceptance, or the spec is wrong.
void test_offline_rejects_needs_network_plan()
{
    const std::filesystem::path directory = scratch_directory("alfs-offline-reject");
    // Saves a one-package plan (with the host requirements `validate_plan` wants) whose
    // only node carries the book's build-Internet marker or not.
    const auto save_plan = [&](bool needs_network) -> std::filesystem::path
    {
        alfs::core::BuildPlan plan;
        plan.target_arch = "x86_64";
        plan.distro_name = "test";
        plan.host_requirements_book = "lfs";
        plan.host_requirements_script =
            "#!/bin/bash\n"
            "# A script to list version numbers of critical development tools\n"
            "LC_ALL=C\n"
            "ver_check() { printf 'OK: %s\\n' \"$1\"; }\n"
            "ver_kernel() { printf 'OK: Linux Kernel\\n'; }\n"
            "ver_check Coreutils sort 8.1\n"
            "ver_check Bash bash 3.2\n";

        alfs::core::PackageNode node;
        node.node_id = "blfs:mesa";
        node.name = "Mesa";
        node.context = alfs::core::ExecContext::ChrootRoot;
        node.needs_network = needs_network;
        node.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
        plan.execution_order.push_back(node.node_id);
        plan.nodes.emplace(node.node_id, std::move(node));
        const std::filesystem::path plan_path =
            directory / (needs_network ? "online-plan.json" : "offline-plan.json");
        alfs::core::save_build_plan(plan, plan_path);
        return plan_path;
    };
    const auto run_build = [&](const std::filesystem::path &plan_path,
                               const char *flag) -> std::pair<int, std::string>
    {
        const std::string command =
            "cd '" + directory.string() + "' && '" ALFS_BUILDER_PATH "' build --plan '" +
            plan_path.string() + "' --rootfs rootfs --dry-run " + flag + " > out.txt 2>&1";
        // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
        const int rc = std::system(command.c_str());
        std::ifstream out(directory / "out.txt");
        return {rc, std::string((std::istreambuf_iterator<char>(out)),
                                std::istreambuf_iterator<char>())};
    };

    const auto [online_rc, online_output] = run_build(save_plan(true), "--offline");
    require(online_rc != 0,
            "build --offline refuses a plan with a needs_network package: " + online_output);
    require(online_output.find("--offline refuses this plan") != std::string::npos &&
                online_output.find("need network access while building") != std::string::npos &&
                online_output.find("blfs:mesa") != std::string::npos,
            "the refusal names --offline and the offending package: " + online_output);

    const auto [plain_rc, plain_output] = run_build(save_plan(true), "");
    require(plain_rc == 0, "without --offline the same plan builds: " + plain_output);

    const auto [offline_rc, offline_output] = run_build(save_plan(false), "--offline");
    require(offline_rc == 0,
            "--offline accepts a plan without needs_network packages: " + offline_output);

    const alfs::core::CommandSpec &build_spec = alfs::core::build_command_spec();
    require(option_of(build_spec, "offline").type == alfs::core::OptionType::Flag,
            "--offline is a flag of build");
    std::filesystem::remove_all(directory);
}
} // namespace

/// @brief Runs the prefetch, image, and pack command tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("specs_and_defaults", test_specs_and_defaults);
    cases.run("existing_output", test_existing_output);
    cases.run("prefetch_callback", test_prefetch_callback);
    cases.run("command_events", test_command_events);
    cases.run("needs_network_preserves_meson_and_cmake_downloads",
              test_needs_network_preserves_meson_and_cmake_downloads);
    cases.run("offline_rejects_needs_network_plan", test_offline_rejects_needs_network_plan);
    return cases.finish();
}
