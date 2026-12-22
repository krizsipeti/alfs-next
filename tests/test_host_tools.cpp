#include "alfs/runner/HostTools.hpp"
#include "alfs/runner/NamespaceJail.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "TestElfFile.hpp"
#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace fs = std::filesystem;
using namespace alfs::runner;

namespace
{
using alfs::test::require;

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
                                  std::string_view label, ToolFeature feature)
{
    const auto found =
        std::ranges::find_if(results, [&](const HostCheckResult &result)
                             { return result.label == label && result.feature == feature; });
    if (found == results.end())
        throw std::runtime_error("no result for " + std::string(label));
    return *found;
}

/// @brief Checks the `ia32` feature: its name, the 32-bit test program, and the 32-bit
///        preload libraries, with fake ones and with the ones built with alfs-next.
/// @param bin Directory of fake programs, used as PATH.
/// @throws std::runtime_error If a check fails.
void check_ia32_feature(const fs::path &bin)
{
    require(parse_tool_feature("ia32") == ToolFeature::Ia32 &&
                tool_feature_name(ToolFeature::Ia32) == "ia32",
            "the ia32 feature has a name");
    HostCheckOptions options;
    options.features = {ToolFeature::Ia32};
    options.search_path = bin.string();
    if (!builds_ia32_systems())
    {
        const auto results = run_host_checks(options);
        require(results.size() == 1 && results.front().status == CheckStatus::Failed,
                "only an x86_64 alfs-builder builds 32-bit x86 systems");
        return;
    }
    const alfs::test::TempDir directory("alfs-host-tools-ia32");
    fake_program(directory.path(), "probe-ok", "");
    {
        std::ofstream failing(directory / "probe-fails");
        failing << "#!/bin/sh\nexit 3\n";
    }
    fs::permissions(directory / "probe-fails", fs::perms::owner_all);
    alfs::test::write_elf_library_header(directory / "chown32.so", true);
    alfs::test::write_elf_library_header(directory / "uname32.so", true);
    alfs::test::write_elf_library_header(directory / "uname64.so", false);
    // The libraries and the program alfs-next built, if any, before the overrides.
    const fs::path built_machine_shim = machine_name_shim_path();
    const fs::path built_probe = ia32_probe_path();

    ::setenv("ALFS_IA32_PROBE", (directory / "probe-ok").c_str(), 1);
    ::setenv("ALFS_CHOWN_SHIM32", (directory / "chown32.so").c_str(), 1);
    ::setenv("ALFS_UNAME_SHIM32", (directory / "uname32.so").c_str(), 1);
    auto results = run_host_checks(options);
    require(results.size() == 3 &&
                std::ranges::all_of(results, [](const HostCheckResult &result)
                                    { return result.status == CheckStatus::Ok; }),
            "the test program runs and both 32-bit libraries are found");
    require(result_for(results, "Ownership recorder (32-bit)", ToolFeature::Ia32).found ==
                    (directory / "chown32.so").string() &&
                result_for(results, "Machine name shim (32-bit)", ToolFeature::Ia32).found ==
                    (directory / "uname32.so").string(),
            "the overrides name the libraries");
    options.target_arch = "i686";
    results = run_host_checks(options);
    require(results.size() == 2 &&
                std::ranges::none_of(results, [](const HostCheckResult &result)
                                     { return result.label == "Machine name shim (32-bit)"; }),
            "an i686 plan needs no machine name shim");

    // A 64-bit library is passed over: the shim alfs-next built is found, or none.
    ::setenv("ALFS_UNAME_SHIM32", (directory / "uname64.so").c_str(), 1);
    for (const std::string_view arch : {"", "i586"})
    {
        options.target_arch = arch;
        const HostCheckResult shim =
            result_for(run_host_checks(options), "Machine name shim (32-bit)", ToolFeature::Ia32);
        if (!built_machine_shim.empty())
            require(shim.status == CheckStatus::Ok && shim.found == built_machine_shim.string(),
                    "a 64-bit machine name shim is passed over for the built one");
        else
            require(shim.status == (arch.empty() ? CheckStatus::Warning : CheckStatus::Failed),
                    "a missing machine name shim fails an i586 plan and only warns in doctor");
    }

    ::setenv("ALFS_IA32_PROBE", (directory / "probe-fails").c_str(), 1);
    options.target_arch.clear();
    const HostCheckResult failed =
        result_for(run_host_checks(options), "32-bit programs", ToolFeature::Ia32);
    require(failed.status == CheckStatus::Failed &&
                failed.detail.find("exited with 3") != std::string::npos &&
                failed.detail.find("IA32 emulation") != std::string::npos,
            "a test program that fails names IA32 emulation: " + failed.detail);

    ::unsetenv("ALFS_IA32_PROBE");
    ::unsetenv("ALFS_CHOWN_SHIM32");
    ::unsetenv("ALFS_UNAME_SHIM32");
    if (built_probe.empty())
    {
        alfs::test::skip_check("alfs-ia32-probe, which a C compiler that builds freestanding "
                               "32-bit x86 programs builds");
        return;
    }
    const HostCheckResult real =
        result_for(run_host_checks(options), "32-bit programs", ToolFeature::Ia32);
    if (real.status != CheckStatus::Ok)
    {
        alfs::test::skip_check("a kernel that runs 32-bit x86 programs: " + real.detail);
        return;
    }
    require(real.found == "run", "the built test program runs");
}

/// @brief Verifies version parsing and the host tool checks with fake programs.
/// @throws std::runtime_error If a check fails.
void test_host_checks()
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
        require(std::ranges::find(programs, program) != programs.end(),
                std::string("missing requirement for ") + program);
    // The GPT, the ESP, and the GRUB BIOS embedding are written in-process.
    for (const char *program :
         {"sfdisk", "mkfs.vfat", "mkfs.fat", "mmd", "mcopy", "grub-bios-setup", "grub-install"})
        require(std::ranges::find(programs, program) == programs.end(),
                std::string("no longer required: ") + program);

    const fs::path bin = alfs::test::make_temp_dir("alfs-next-tools");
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
        require(std::ranges::find(programs, program) == programs.end(),
                std::string("no host requirement for ") + program);
    require(result_for(results, "Bash", ToolFeature::Core).status == CheckStatus::Ok,
            "bash 5.2 is fine");
    // Downloads use the linked libcurl and the ownership recorder is built
    // with alfs-builder: neither curl nor a C compiler is a host requirement.
    for (const char *program : {"curl", "cc", "gcc", "clang"})
        require(std::ranges::find(programs, program) == programs.end(),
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
    require(std::ranges::none_of(live_results, [](const HostCheckResult &result)
                                 { return result.label == "Linux kernel"; }),
            "live mode does not need the rootless kernel features");
    require(result_for(live_results, "setpriv (util-linux)", ToolFeature::Live).status ==
                CheckStatus::Failed,
            "live mode needs setpriv");

    check_ia32_feature(bin);
    fs::remove_all(bin);
}

/// @brief Checks the doctor note on the Landlock scope of the steps that use the network.
///
/// @details Only `doctor` asks for it (HostCheckOptions::network_sandbox), and a
/// kernel without Landlock ABI 6 is a warning, never a failure.
/// @throws std::runtime_error If a check fails.
void test_landlock_note()
{
    HostCheckOptions options;
    options.functional = false;
    options.features = {ToolFeature::Core};
    require(std::ranges::none_of(run_host_checks(options), [](const HostCheckResult &result)
                                 { return result.label == "Landlock ABI"; }),
            "the build pre-flight leaves the Landlock scope out");
    options.network_sandbox = true;
    const std::vector<HostCheckResult> results = run_host_checks(options);
    const HostCheckResult &landlock = result_for(results, "Landlock ABI", ToolFeature::Core);
    const int abi = landlock_abi_version();
    const bool scoped = abi >= kAbstractSocketScopeLandlockAbi;
    require(landlock.status == (scoped ? CheckStatus::Ok : CheckStatus::Warning) &&
                landlock.minimum == std::to_string(kAbstractSocketScopeLandlockAbi) &&
                landlock.version == (abi > 0 ? std::to_string(abi) : std::string()),
            "the note shows the kernel's Landlock ABI and warns below ABI 6");
    require(format_host_checks(results).find(std::string(scoped ? "OK  " : "WARN") +
                                             "  Landlock ABI") != std::string::npos,
            "doctor prints the note");
}
} // namespace

/// @brief Runs the host tool cases.
///
/// @param argc Argument count.
/// @param argv Case filters (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("host checks", test_host_checks);
    cases.run("landlock note", test_landlock_note);
    return cases.finish();
}
