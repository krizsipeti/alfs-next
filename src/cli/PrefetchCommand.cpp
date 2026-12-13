#include "alfs/core/BuildPlan.hpp"
#include "alfs/runner/SourcePrefetcher.hpp"

#include <cstddef>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "CommandSupport.hpp"
#include "Commands.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Parsed options of `prefetch`.
struct PrefetchCommandOptions
{
    std::string config_path = kDefaultConfigPath;
    std::string plan_dir = "build-plan";
    std::string sources_dir;
    std::string cache_dir;
    std::size_t jobs = 0;
    bool verify_only = false;
    CLI::Option *sources_option = nullptr;
    CLI::Option *cache_option = nullptr;
};

/// @brief Prints a one-line summary of a prefetch run and the failed artifacts.
/// @param summary Counters collected while staging the plan's artifacts.
/// @throws None.
void print_prefetch_summary(const runner::PrefetchSummary &summary)
{
    std::cout << "[PREFETCH] Total: " << summary.total_unique
              << ", Valid: " << summary.already_valid << ", Cache: " << summary.copied_from_cache
              << ", Downloaded: " << summary.downloaded << ", Failed: " << summary.failed << '\n';
    for (const std::string &filename : summary.failed_artifacts)
    {
        std::cerr << "[PREFETCH] Failed artifact: " << filename << '\n';
    }
    std::cout << std::flush;
}

/// @brief Downloads and checksum-verifies every source artifact of a plan.
/// @param options Parsed options.
/// @return Exit code 0.
/// @throws std::runtime_error If any artifact could not be provided.
int run_prefetch(const PrefetchCommandOptions &options)
{
    const core::DistroConfig config = load_config_if_present(options.config_path);
    runner::PrefetchOptions prefetch_options;
    if (options.sources_option->count() > 0)
    {
        prefetch_options.sources_dir = options.sources_dir;
    }
    prefetch_options.source_cache_dir = options.cache_option->count() > 0
                                            ? std::filesystem::path(options.cache_dir)
                                            : std::filesystem::path(config.source_cache_dir);
    prefetch_options.mirrors = config.mirrors;
    prefetch_options.download_retries = config.download_retries;
    prefetch_options.download_timeout = config.download_timeout;
    prefetch_options.verify_only = options.verify_only;
    prefetch_options.quiet = false;
    if (options.jobs > 0)
    {
        prefetch_options.parallel_jobs = options.jobs;
    }

    const auto plan = core::load_build_plan(options.plan_dir);
    const runner::SourcePrefetcher prefetcher(prefetch_options);
    const runner::PrefetchSummary summary = prefetcher.prefetch_plan(plan);
    print_prefetch_summary(summary);
    if (summary.failed > 0)
    {
        throw std::runtime_error(std::to_string(summary.failed) +
                                 " source artifact(s) could not be prefetched.");
    }
    return 0;
}
} // namespace

Command register_prefetch_command(CLI::App &app)
{
    auto options = std::make_shared<PrefetchCommandOptions>();
    CLI::App *command = app.add_subcommand(
        "prefetch", "Download and checksum-verify every plan source artifact in parallel");
    options->sources_option = command->add_option("-s,--sources", options->sources_dir,
                                                  "Directory that receives the source artifacts");
    options->cache_option =
        command->add_option("--cache-dir", options->cache_dir,
                            "Optional local source cache checked before downloading");
    command->add_option("-p,--plan", options->plan_dir, "Input build-plan directory");
    command->add_option("-c,--config", options->config_path,
                        "Optional configuration for source and mirror defaults");
    command->add_option("-j,--jobs", options->jobs, "Parallel prefetch workers (1-16, default 4)")
        ->check(CLI::PositiveNumber);
    command->add_flag("--verify-only", options->verify_only,
                      "Verify local sources and cache without downloading");
    return {command, [options] { return run_prefetch(*options); }};
}

} // namespace alfs::cli
