#include "alfs/runner/HostTools.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace alfs::runner;

namespace
{
/// @brief Throws when @p condition is false (works with NDEBUG builds).
/// @param condition Checked condition.
/// @param message Failure description.
/// @throws std::runtime_error If @p condition is false.
void require(bool condition, const std::string &message)
{
    if (!condition)
        throw std::runtime_error(message);
}

/// @brief Creates an executable shell script that prints @p output.
/// @param directory Directory for the fake program.
/// @param name Program name.
/// @param output Text printed on every invocation.
/// @throws std::runtime_error If the script cannot be written.
void fake_program(const fs::path &directory, const std::string &name, const std::string &output)
{
    const fs::path path = directory / name;
    std::ofstream script(path);
    if (!script)
        throw std::runtime_error("cannot write " + path.string());
    // printf is a shell builtin: the checks run with only this directory on PATH.
    script << "#!/bin/sh\nprintf '%s\\n' '" << output << "'\n";
    script.close();
    fs::permissions(path, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                              fs::perms::others_read | fs::perms::others_exec);
}

/// @brief Finds a result by label and feature.
/// @param results Check results.
/// @param label Result label.
/// @param feature Feature.
/// @return Matching result.
/// @throws std::runtime_error If missing.
const HostCheckResult &result_for(const std::vector<HostCheckResult> &results,
                                  const std::string &label, ToolFeature feature)
{
    const auto found =
        std::find_if(results.begin(), results.end(), [&](const HostCheckResult &result)
                     { return result.label == label && result.feature == feature; });
    if (found == results.end())
        throw std::runtime_error("no result for " + label);
    return *found;
}
} // namespace

/// @brief Verifies version parsing and the host tool checks with fake programs.
/// @return Zero on success.
int main()
{
    // Version strings as the real tools print them.
    const std::vector<std::pair<std::string, std::string>> samples = {
        {"bubblewrap 0.10.0", "0.10.0"},
        {"tar (GNU tar) 1.35", "1.35"},
        {"*** Zstandard CLI (64-bit) v1.5.5, by Yann Collet ***", "1.5.5"},
        {"GNU bash, version 5.2.21(1)-release (x86_64-pc-linux-gnu)", "5.2.21"},
        {"bzip2, a block-sorting file compressor.  Version 1.0.8, 13-Jul-2019.", "1.0.8"},
        {"mke2fs 1.47.0 (5-Feb-2023)", "1.47.0"},
        {"mkfs.fat 4.2 (2021-01-31)", "4.2"},
        {"sfdisk from util-linux 2.39.3", "2.39.3"},
        {"gcc (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0", "13.3.0"},
        {"6.8.0-49-generic", "6.8.0"},
        {"curl 8.5.0 (x86_64-pc-linux-gnu) libcurl/8.5.0", "8.5.0"}};
    for (const auto &[text, expected] : samples)
        require(extract_version(text).value_or("") == expected, "version of: " + text);
    require(!extract_version("no version here").has_value(), "no version without digits");

    require(compare_versions("0.10.0", "0.8.0") > 0 && compare_versions("1.31", "1.31.0") == 0 &&
                compare_versions("2.9", "2.23") < 0 && compare_versions("5.11", "5.4") > 0,
            "versions compare numerically");
    require(parse_tool_feature("image") == ToolFeature::Image &&
                tool_feature_name(ToolFeature::Overlay) == "overlay",
            "features parse");

    // Every program alfs-next runs is listed, with a purpose.
    std::vector<std::string> programs;
    for (const ToolRequirement &requirement : host_tool_requirements())
    {
        require(!requirement.purpose.empty() && !requirement.programs.empty(),
                "requirements explain themselves");
        programs.insert(programs.end(), requirement.programs.begin(), requirement.programs.end());
    }
    for (const char *program : {"bwrap", "bash", "git", "mkfs.ext4", "debugfs", "grub-mkstandalone",
                                "grub-mkimage", "qemu-img", "setpriv"})
        require(std::find(programs.begin(), programs.end(), program) != programs.end(),
                std::string("missing requirement for ") + program);
    // The GPT, the ESP, and the GRUB BIOS embedding are written in-process.
    for (const char *program :
         {"sfdisk", "mkfs.vfat", "mkfs.fat", "mmd", "mcopy", "grub-bios-setup", "grub-install"})
        require(std::find(programs.begin(), programs.end(), program) == programs.end(),
                std::string("no longer required: ") + program);

    const fs::path bin =
        fs::temp_directory_path() /
        ("alfs-next-tools-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(bin);
    fake_program(bin, "bwrap", "bubblewrap 0.9.0");
    fake_program(bin, "tar", "BusyBox v1.36.1 (2024-01-01) multi-call binary.");
    fake_program(bin, "xz", "xz (XZ Utils) 5.4.5");
    fake_program(bin, "gzip", "gzip 1.12");
    fake_program(bin, "zstd", "*** Zstandard CLI (64-bit) v1.5.5, by Yann Collet ***");
    fake_program(bin, "bash", "GNU bash, version 5.2.21(1)-release");
    fake_program(bin, "git", "git version 2.20.1");
    require(find_program("xz", bin.string()) == bin / "xz", "programs are found on PATH");
    require(find_program("bzip2", bin.string()).empty(), "missing programs are reported");

    HostCheckOptions options;
    options.functional = false;
    options.search_path = bin.string();
    options.kernel_release = "4.4.0-legacy";
    options.bubblewrap = bin / "bwrap"; // not the bundled one, if it was built
    options.features = {ToolFeature::Core, ToolFeature::Overlay, ToolFeature::Fetch};
    const std::vector<HostCheckResult> results = run_host_checks(options);

    require(result_for(results, "Linux kernel", ToolFeature::Core).status == CheckStatus::Failed,
            "kernels older than 4.9 cannot run the rootless sandbox");
    require(result_for(results, "Linux kernel", ToolFeature::Overlay).status ==
                CheckStatus::Warning,
            "an old kernel only disables overlay tracking");
    const HostCheckResult &bwrap = result_for(results, "Bubblewrap", ToolFeature::Core);
    require(bwrap.status == CheckStatus::Ok && bwrap.version == "0.9.0" &&
                bwrap.found == (bin / "bwrap").string(),
            "bwrap 0.9.0 is enough for the sandbox");
    require(result_for(results, "Bubblewrap (overlays)", ToolFeature::Overlay).status ==
                CheckStatus::Warning,
            "bwrap 0.9.0 lacks --overlay");
    // Archives and compression are handled in-process by the bundled
    // libarchive: the host needs none of these programs.
    for (const char *program : {"tar", "xz", "gzip", "bzip2", "zstd"})
        require(std::find(programs.begin(), programs.end(), program) == programs.end(),
                std::string("no host requirement for ") + program);
    require(result_for(results, "Bash", ToolFeature::Core).status == CheckStatus::Ok,
            "bash 5.2 is fine");
    // Downloads use the linked libcurl and the ownership recorder is built
    // with alfs-builder: neither curl nor a C compiler is a host requirement.
    for (const char *program : {"curl", "cc", "gcc", "clang"})
        require(std::find(programs.begin(), programs.end(), program) == programs.end(),
                std::string("no host requirement for ") + program);
    const HostCheckResult &archive_library =
        result_for(results, "Archive library", ToolFeature::Core);
    require(archive_library.status == CheckStatus::Ok &&
                archive_library.found.find("libzstd") != std::string::npos &&
                archive_library.found.find("liblzma") != std::string::npos,
            "the linked libarchive brings its own compressors");
    const HostCheckResult &recorder = result_for(results, "Ownership recorder", ToolFeature::Core);
    require(recorder.status == CheckStatus::Ok &&
                fs::path(recorder.found).filename() == "libalfs_chown_shim.so",
            "the prebuilt ownership recorder is found in the build tree");
    require(result_for(results, "Git", ToolFeature::Fetch).status == CheckStatus::Failed,
            "git older than 2.23 cannot switch branches");
    require(!host_checks_passed(results), "failures fail the check");
    const std::string report = format_host_checks(results);
    require(report.find("[core]") != std::string::npos &&
                report.find("FAIL  Git") != std::string::npos &&
                report.find("older than 2.23") != std::string::npos,
            "the report names the problems");

    // The overlay probe passes its path as an argument: a scratch directory
    // with a quote in its name gives the same answer as a plain one, and the
    // probe leaves nothing behind.
    {
        const fs::path scratch_root = bin.parent_path() / (bin.filename().string() + "-scratch");
        const fs::path plain = scratch_root / "plain";
        const fs::path quoted = scratch_root / "it's here";
        fs::create_directories(plain);
        fs::create_directories(quoted);
        HostCheckOptions probe;
        probe.features = {ToolFeature::Overlay};
        const auto probe_in = [&](const fs::path &scratch)
        {
            probe.scratch_directory = scratch;
            for (const HostCheckResult &result : run_host_checks(probe))
                if (result.label == "Overlay capture")
                    return std::optional<HostCheckResult>(result);
            return std::optional<HostCheckResult>();
        };
        const auto plain_result = probe_in(plain);
        const auto quoted_result = probe_in(quoted);
        require(plain_result.has_value() == quoted_result.has_value(),
                "both probes run or neither does");
        if (plain_result)
            require(plain_result->status == quoted_result->status &&
                        plain_result->found == quoted_result->found,
                    "a quote in the scratch path does not change the overlay probe");
        require(fs::is_empty(plain) && fs::is_empty(quoted), "the probe removes its directory");
        fs::remove_all(scratch_root);
    }

    // Live mode has no user-namespace requirements but needs setpriv.
    HostCheckOptions live = options;
    live.rootless = false;
    live.features = {ToolFeature::Core, ToolFeature::Live};
    const auto live_results = run_host_checks(live);
    require(std::none_of(live_results.begin(), live_results.end(), [](const HostCheckResult &result)
                         { return result.label == "Linux kernel"; }),
            "live mode does not need the rootless kernel features");
    require(result_for(live_results, "setpriv (util-linux)", ToolFeature::Live).status ==
                CheckStatus::Failed,
            "live mode needs setpriv");

    fs::remove_all(bin);
    std::cout << "Host tools test passed!\n";
    return 0;
}
