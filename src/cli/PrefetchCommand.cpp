#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Paths.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/BuildProgress.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/SourcePrefetcher.hpp"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "CommandSupport.hpp"
#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Value key of the hidden, deprecated `prefetch --cache-dir` (see
/// add_deprecated_cache_dir).
constexpr std::string_view kDeprecatedCacheDir = "cache-dir";

/// @brief Prints a one-line summary of a prefetch run and the failed artifacts, and writes them
///        as a `summary` event.
/// @param summary Counters collected while staging the plan's artifacts.
/// @param options Options of the run, for the sources directory and the mode.
/// @throws None.
void print_prefetch_summary(const runner::PrefetchSummary &summary,
                            const runner::PrefetchOptions &options)
{
    std::cout << "[PREFETCH] Total: " << summary.total_unique
              << ", Valid: " << summary.already_valid << ", Cache: " << summary.copied_from_cache
              << ", Downloaded: " << summary.downloaded << ", Failed: " << summary.failed << '\n';
    std::vector<std::string> warnings;
    for (const std::string &filename : summary.failed_artifacts)
    {
        std::cerr << "[PREFETCH] Failed artifact: " << filename << '\n';
        warnings.push_back("Failed: " + filename);
    }
    std::cout << std::flush;
    runner::EventStream::process().summary(
        options.verify_only ? "Verified source artifacts" : "Prefetched source artifacts",
        {{"Sources", options.sources_dir.string()},
         {"Artifacts", std::to_string(summary.total_unique)},
         {"Already valid", std::to_string(summary.already_valid)},
         {"From the cache", std::to_string(summary.copied_from_cache)},
         {"Downloaded", std::to_string(summary.downloaded)},
         {"Failed", std::to_string(summary.failed)}},
        warnings);
}

/// @brief Builds the prefetch options from the parsed values and `distro.toml`.
/// @param values Values of the options described by `core::prefetch_command_spec()`.
/// @return Options; `on_artifact` writes a `progress` event per artifact.
/// @throws std::runtime_error If the configuration cannot be read.
runner::PrefetchOptions prefetch_options_of(const core::OptionValues &values)
{
    const core::DistroConfig config = load_config_option(values);
    runner::PrefetchOptions options;
    // Like build: <rootfs>/sources unless --sources names another directory.
    options.sources_dir = values.given("sources")
                              ? core::normal_path(values.text("sources"))
                              : core::normal_path(values.text("rootfs")) / "sources";
    if (values.given("source-cache-dir") && values.given(std::string(kDeprecatedCacheDir)))
    {
        throw std::runtime_error("--cache-dir is the old name of --source-cache-dir; give only "
                                 "--source-cache-dir.");
    }
    const std::string cache_option = values.given(std::string(kDeprecatedCacheDir))
                                         ? std::string(kDeprecatedCacheDir)
                                         : std::string("source-cache-dir");
    options.source_cache_dir = values.given(cache_option)
                                   ? std::filesystem::path(values.text(cache_option))
                                   : std::filesystem::path(config.source_cache_dir);
    options.mirrors = config.mirrors;
    options.download_retries = config.download_retries;
    options.download_timeout = config.download_timeout;
    options.verify_only = values.flag("verify-only");
    options.quiet = false;
    const int jobs = values.integer("jobs", 0);
    if (jobs > 0)
    {
        options.parallel_jobs = static_cast<std::size_t>(jobs);
    }
    const auto start = std::chrono::steady_clock::now();
    options.on_artifact =
        [start](std::size_t done, std::size_t total, const std::string &filename, bool succeeded)
    {
        runner::ProgressSnapshot progress;
        progress.done = done;
        progress.total = total;
        progress.node_id = filename;
        progress.step = succeeded ? "prefetch" : "failed";
        progress.elapsed_seconds = std::chrono::duration_cast<std::chrono::seconds>(
                                       std::chrono::steady_clock::now() - start)
                                       .count();
        runner::EventStream::process().progress(progress);
    };
    return options;
}

/// @brief Downloads and checksum-verifies every source artifact of a plan.
/// @param values Parsed option values.
/// @return Exit code 0.
/// @throws std::runtime_error If any artifact could not be provided.
int run_prefetch(const core::OptionValues &values)
{
    const runner::PrefetchOptions options = prefetch_options_of(values);
    const auto plan = core::load_build_plan(values.text("plan"));
    const runner::SourcePrefetcher prefetcher(options);
    // Ctrl+C ends running downloads and removes their partial files.
    runner::install_build_signal_handlers();
    const runner::PrefetchSummary summary = prefetcher.prefetch_plan(plan);
    print_prefetch_summary(summary, options);
    if (summary.failed > 0)
    {
        throw std::runtime_error(std::to_string(summary.failed) +
                                 " source artifact(s) could not be prefetched.");
    }
    return 0;
}

/// @brief Registers the hidden, deprecated `--cache-dir` alias of `--source-cache-dir`.
///
/// @details `prefetch --cache-dir` used to name the prefetched source cache,
/// while `build --cache-dir` names the download cache (`[build].cache_dir`).
/// Scripts that use the old name keep working, with a warning on stderr; the
/// alias is not part of the command's `CommandSpec`, so neither `--help` nor
/// the menu shows it.
///
/// @param command The `prefetch` subcommand.
/// @param values Receives the value under `kDeprecatedCacheDir`.
/// @throws CLI::Error If the option cannot be registered.
void add_deprecated_cache_dir(CLI::App &command, const std::shared_ptr<core::OptionValues> &values)
{
    CLI::Option *alias = command.add_option_function<std::string>(
        "--cache-dir",
        [values](const std::string &given)
        {
            std::cerr << "[WARN] prefetch --cache-dir is deprecated; use --source-cache-dir.\n";
            values->set_given(std::string(kDeprecatedCacheDir), {given});
        },
        "Deprecated name of --source-cache-dir");
    // Hidden: no group. Not linked with excludes(), which --help would show for
    // --source-cache-dir; prefetch_options_of() rejects both together.
    alias->group("");
}
} // namespace

Command register_prefetch_command(CLI::App &app)
{
    auto values = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::prefetch_command_spec(), values);
    add_deprecated_cache_dir(*command, values);
    return {.subcommand = command, .run = [values] { return run_prefetch(*values); }};
}

} // namespace alfs::cli
