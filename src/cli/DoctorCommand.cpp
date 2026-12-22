#include "alfs/core/CommandCatalog.hpp"
#include "alfs/runner/BuildTreePlacement.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/HostResources.hpp"
#include "alfs/runner/HostTools.hpp"

#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Names a check status for the event stream.
/// @param status Check outcome.
/// @return `ok`, `warning`, or `failed`.
/// @throws None.
std::string_view check_status_name(runner::CheckStatus status)
{
    switch (status)
    {
    case runner::CheckStatus::Ok:
        return "ok";
    case runner::CheckStatus::Warning:
        return "warning";
    default:
        return "failed";
    }
}

/// @brief Builds the host-check options from the parsed `doctor` options.
/// @param options Parsed options (see `core::doctor_command_spec`).
/// @return Check options.
/// @throws std::runtime_error If a feature name is invalid.
runner::HostCheckOptions make_check_options(const core::OptionValues &options)
{
    const bool live = options.flag("live");
    runner::HostCheckOptions check_options;
    check_options.rootless = !live;
    check_options.functional = !options.flag("no-probe");
    // Unlike the build pre-flight, doctor reports what packages that need the network rely on.
    check_options.network_sandbox = true;
    if (options.flag("all"))
    {
        check_options.features = {runner::ToolFeature::Core, runner::ToolFeature::Overlay,
                                  runner::ToolFeature::Fetch, runner::ToolFeature::Image,
                                  runner::ToolFeature::Live};
        // Every feature this alfs-builder offers: 32-bit x86 systems only from x86_64.
        if (runner::builds_ia32_systems())
            check_options.features.insert(runner::ToolFeature::Ia32);
    }
    else if (const std::vector<std::string> features = options.list("feature"); !features.empty())
    {
        check_options.features.clear();
        for (const std::string &feature : features)
        {
            check_options.features.insert(runner::parse_tool_feature(feature));
        }
    }
    if (live)
    {
        check_options.features.insert(runner::ToolFeature::Live);
    }
    return check_options;
}

/// @brief Measures how fast each examined directory takes the writes of a build.
///
/// @details Writes 32 MiB and 256 small files into the directory (or the existing
/// directory it is in) and removes them; the results are `benchmark/...` step
/// events, always `ok`.
///
/// @param storage Examined directories.
/// @return Report lines for the console.
/// @throws None.
std::string benchmark_storage(const std::vector<runner::StorageInfo> &storage)
{
    runner::EventStream &events = runner::EventStream::process();
    std::string report = "Storage speed (build writes):\n";
    for (const runner::StorageInfo &info : storage)
    {
        const std::optional<runner::StorageSpeed> speed =
            runner::measure_storage_speed(info.probed);
        const std::string detail =
            speed ? runner::format_storage_speed(*speed) : "not writable by this user";
        events.step("benchmark/" + info.path.string(), info.path.string(), "ok", detail);
        report += "  " + info.path.string() + ": " + detail + "\n";
    }
    return report;
}

/// @brief Examines the processors, memory, and the directories a build would use.
///
/// @details Each directory of `--path` (default `/mnt/lfs`) and `/dev/shm` is
/// examined. The results are informational `step` events (`hardware/...`, always
/// `ok`): a warning about a directory the build may not use must not fail
/// `doctor` or the build pre-flight.
///
/// @param options Parsed options.
/// @return The report printed after the host checks.
/// @throws None.
std::string examine_hardware(const core::OptionValues &options)
{
    const runner::CpuResources cpu = runner::probe_cpu();
    const runner::MemoryStatus memory = runner::probe_memory();
    std::vector<std::string> paths = options.list("path");
    if (paths.empty())
        paths.emplace_back("/mnt/lfs");
    if (std::filesystem::is_directory("/dev/shm"))
        paths.emplace_back("/dev/shm");
    std::vector<runner::StorageInfo> storage;
    storage.reserve(paths.size());
    for (const std::string &path : paths)
        storage.push_back(runner::probe_storage(path));

    runner::EventStream &events = runner::EventStream::process();
    events.step("hardware/cpu", "CPU", "ok",
                std::to_string(cpu.usable) + " usable of " + std::to_string(cpu.online));
    events.step("hardware/memory", "Memory", "ok",
                std::to_string(memory.usable_kb() / 1024) + " MiB available of " +
                    std::to_string(memory.total_kb / 1024));
    for (const runner::StorageInfo &info : storage)
    {
        std::string detail = std::string(runner::storage_kind_name(info.kind)) + ", " +
                             info.mount.filesystem + ", " + std::to_string(info.free_mb) +
                             " MiB free";
        for (const std::string &warning : info.warnings)
            detail.append("; ").append(warning);
        events.step("hardware/" + info.path.string(), info.path.string(), "ok", detail);
    }
    std::string report = runner::format_host_resources(cpu, memory, storage);
    if (options.flag("benchmark"))
        report += benchmark_storage(storage);
    return report;
}

/// @brief Checks host programs, versions, and kernel features, examines the hardware, and prints
///        the results.
///
/// @details Each result is also written as a `step` event to the `--events` stream.
///
/// @param options Parsed options.
/// @return 0 when every required check passed, otherwise 1.
/// @throws std::runtime_error If a feature name is invalid.
int run_doctor(const core::OptionValues &options)
{
    const auto results = runner::run_host_checks(make_check_options(options));
    runner::EventStream &events = runner::EventStream::process();
    for (const runner::HostCheckResult &result : results)
    {
        const std::string id =
            std::string(runner::tool_feature_name(result.feature)) + "/" + result.label;
        events.step(id, result.label, check_status_name(result.status), result.detail);
    }
    std::cout << runner::format_host_checks(results) << '\n' << examine_hardware(options);
    return runner::host_checks_passed(results) ? 0 : 1;
}
} // namespace

Command register_doctor_command(CLI::App &app)
{
    auto options = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::doctor_command_spec(), options);
    return {.subcommand = command, .run = [options] { return run_doctor(*options); }};
}

} // namespace alfs::cli
