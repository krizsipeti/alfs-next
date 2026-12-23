#include "CustomPackageSupport.hpp"

#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/CustomLock.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/SourceFetch.hpp"

#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

namespace alfs::cli
{

std::filesystem::path custom_packages_file(const core::OptionValues &options,
                                           const core::DistroConfig &config)
{
    std::filesystem::path file = options.text("file").empty()
                                     ? std::filesystem::path(config.custom_file)
                                     : std::filesystem::path(options.text("file"));
    if (file.empty())
        throw std::runtime_error("No custom packages file: set [books].custom_file in the "
                                 "configuration or pass --file");
    return file;
}

std::filesystem::path custom_source_cache(const core::OptionValues &options,
                                          const core::DistroConfig &config)
{
    return options.given("source-cache-dir")
               ? std::filesystem::path(options.text("source-cache-dir"))
               : std::filesystem::path(config.source_cache_dir);
}

runner::SourceFetchOptions custom_fetch_options(const core::DistroConfig &config)
{
    runner::SourceFetchOptions fetch;
    fetch.mirrors = config.mirrors;
    fetch.retries = config.download_retries;
    fetch.connect_timeout = config.download_timeout;
    fetch.should_stop = []
    {
        return runner::build_stop_requested();
    };
    return fetch;
}

runner::SourceFetchHooks custom_fetch_hooks()
{
    runner::SourceFetchHooks hooks;
    hooks.attempt_started = [](const std::string &url)
    {
        std::cout << "[CUSTOM]   downloading " << url << "\n" << std::flush;
    };
    hooks.log = [](const std::string &line)
    {
        std::cout << line << "\n" << std::flush;
    };
    return hooks;
}

std::string locked_release_detail(const core::CustomRelease &release)
{
    const std::string checked =
        release.upstream_checksum.empty()
            ? std::string(" (computed here)")
            : " (upstream " +
                  release.upstream_checksum.substr(0, release.upstream_checksum.find(':')) +
                  " checked)";
    return release.version + ", SHA-256 " + release.sha256.substr(0, kShortDigest) + checked;
}

} // namespace alfs::cli
