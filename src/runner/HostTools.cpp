#include "alfs/runner/HostTools.hpp"

#include "alfs/core/ErrnoText.hpp"
#include "alfs/core/Subprocess.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/NamespaceJail.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <stdexcept>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

namespace alfs::runner
{
ToolFeature parse_tool_feature(std::string_view name)
{
    static const std::map<std::string_view, ToolFeature> features = {
        {"core", ToolFeature::Core},   {"overlay", ToolFeature::Overlay},
        {"fetch", ToolFeature::Fetch}, {"image", ToolFeature::Image},
        {"live", ToolFeature::Live},   {"ia32", ToolFeature::Ia32}};
    const auto found = features.find(name);
    if (found == features.end())
        throw std::runtime_error("Unknown tool feature '" + std::string(name) +
                                 "'; expected core, overlay, fetch, image, live, or ia32.");
    return found->second;
}

std::string_view tool_feature_name(ToolFeature feature)
{
    switch (feature)
    {
    case ToolFeature::Core:
        return "core";
    case ToolFeature::Overlay:
        return "overlay";
    case ToolFeature::Fetch:
        return "fetch";
    case ToolFeature::Image:
        return "image";
    case ToolFeature::Live:
        return "live";
    case ToolFeature::Ia32:
        return "ia32";
    }
    return "core";
}

const std::vector<ToolRequirement> &host_tool_requirements()
{
    static const std::vector<ToolRequirement> requirements = {
        // Core: build, add, remove.
        {"Bubblewrap",
         {"bwrap"},
         {"--version"},
         "0.8.0",
         "",
         ToolFeature::Core,
         true,
         "build sandbox; --disable-userns needs 0.8.0"},
        {"Bash",
         {"bash"},
         {"--version"},
         "3.2",
         "",
         ToolFeature::Core,
         true,
         "book host-requirement script and host-side build steps"},
        // Overlay file tracking.
        {"Bubblewrap (overlays)",
         {"bwrap"},
         {"--version"},
         "0.10.0",
         "",
         ToolFeature::Overlay,
         false,
         "--overlay for precise file tracking; older versions use snapshots"},
        // Book checkouts.
        {"Git",
         {"git"},
         {"--version"},
         "2.23",
         "",
         ToolFeature::Fetch,
         true,
         "fetch: clone/update books (git switch)"},
        // Disk images. The GPT and the FAT32 EFI system partition are
        // written by alfs-next itself (DiskImage), without sfdisk or mtools, and
        // GRUB's boot.img/core.img are embedded without grub-bios-setup.
        {"mkfs.ext4 (e2fsprogs)",
         {"mkfs.ext4"},
         {"-V"},
         "1.43",
         "",
         ToolFeature::Image,
         true,
         "root filesystem populated with -d"},
        {"debugfs (e2fsprogs)",
         {"debugfs"},
         {"-V"},
         "1.43",
         "",
         ToolFeature::Image,
         true,
         "rootless file ownership in the image"},
        {"grub-mkstandalone",
         {"grub-mkstandalone"},
         {"--version"},
         "2.02",
         "",
         ToolFeature::Image,
         false,
         "EFI loader when the rootfs has none (uefi/hybrid boot)"},
        {"grub-mkimage",
         {"grub-mkimage"},
         {"--version"},
         "2.02",
         "",
         ToolFeature::Image,
         false,
         "BIOS core image with i386-pc boot.img (bios/hybrid boot); alfs-next embeds both itself"},
        {"qemu-img",
         {"qemu-img"},
         {"--version"},
         "",
         "",
         ToolFeature::Image,
         false,
         "qcow2 output only"},
        // Live mode: the running system is the target.
        {"setpriv (util-linux)",
         {"setpriv"},
         {"--version"},
         "2.24",
         "",
         ToolFeature::Live,
         true,
         "unprivileged build steps without a user namespace"},
    };
    return requirements;
}

std::optional<std::string> extract_version(std::string_view text)
{
    for (std::size_t index = 0; index < text.size(); ++index)
    {
        if (std::isdigit(static_cast<unsigned char>(text[index])) == 0)
            continue;
        if (index > 0 && (std::isalnum(static_cast<unsigned char>(text[index - 1])) != 0 &&
                          text[index - 1] != 'v' && text[index - 1] != 'V'))
        {
            // Skip digits glued to words ("x86_64", "md5"); "v1.5" is fine.
            while (index < text.size() &&
                   std::isalnum(static_cast<unsigned char>(text[index])) != 0)
                ++index;
            continue;
        }
        std::size_t end = index;
        bool has_dot = false;
        while (end < text.size() &&
               (std::isdigit(static_cast<unsigned char>(text[end])) != 0 ||
                (text[end] == '.' && end + 1 < text.size() &&
                 std::isdigit(static_cast<unsigned char>(text[end + 1])) != 0)))
        {
            has_dot = has_dot || text[end] == '.';
            ++end;
        }
        if (has_dot)
            return std::string(text.substr(index, end - index));
        index = end;
    }
    return std::nullopt;
}

int compare_versions(std::string_view left, std::string_view right)
{
    const auto parts = [](std::string_view version)
    {
        std::vector<long> numbers;
        std::size_t start = 0;
        while (start <= version.size())
        {
            std::size_t end = version.find('.', start);
            if (end == std::string_view::npos)
                end = version.size();
            long value = 0;
            for (std::size_t index = start; index < end; ++index)
            {
                if (!std::isdigit(static_cast<unsigned char>(version[index])))
                    break;
                value = value * 10 + (version[index] - '0');
            }
            numbers.push_back(value);
            start = end + 1;
        }
        return numbers;
    };
    std::vector<long> a = parts(left);
    std::vector<long> b = parts(right);
    const std::size_t count = std::max(a.size(), b.size());
    a.resize(count, 0);
    b.resize(count, 0);
    for (std::size_t index = 0; index < count; ++index)
    {
        if (a[index] != b[index])
            return a[index] < b[index] ? -1 : 1;
    }
    return 0;
}

std::filesystem::path find_program(std::string_view program, std::string_view search_path)
{
    const auto executable = [](const std::filesystem::path &path)
    {
        std::error_code error;
        return std::filesystem::is_regular_file(path, error) && ::access(path.c_str(), X_OK) == 0;
    };
    if (program.find('/') != std::string_view::npos)
        return executable(program) ? std::filesystem::path(program) : std::filesystem::path{};
    std::size_t start = 0;
    while (start <= search_path.size())
    {
        std::size_t end = search_path.find(':', start);
        if (end == std::string_view::npos)
            end = search_path.size();
        const std::string_view directory = search_path.substr(start, end - start);
        if (!directory.empty())
        {
            const std::filesystem::path candidate =
                std::filesystem::path(directory) / std::string(program);
            if (executable(candidate))
                return candidate;
        }
        start = end + 1;
    }
    return {};
}

namespace
{
/// @brief Output and exit code of a short helper command.
struct CommandOutput
{
    int exit_code = -1;
    std::string text;
};

/// @brief Runs a command with stdin from /dev/null, capturing stdout and stderr.
/// @param arguments Program (absolute path) and arguments.
/// @param search_path PATH for the child.
/// @return Exit code (-1 on start failure or timeout) and combined output.
/// @throws None.
CommandOutput capture(const std::vector<std::string> &arguments, const std::string &search_path)
{
    core::SubprocessRequest request;
    request.argv = arguments;
    request.environment = {"PATH=" + search_path, "LC_ALL=C"};
    request.timeout = std::chrono::seconds(15);
    request.output_limit = 65536;
    const core::SubprocessResult run = core::run_subprocess(request);
    CommandOutput result;
    result.text = run.output;
    result.exit_code = run.timed_out || run.exit_code >= 128 ? -1 : run.exit_code;
    return result;
}

/// @brief Returns the first line of a text, trimmed.
/// @param text Text.
/// @return First non-empty line.
/// @throws None.
std::string first_line(std::string_view text)
{
    std::istringstream lines{std::string(text)};
    for (std::string line; std::getline(lines, line);)
    {
        const auto begin = line.find_first_not_of(" \t\r*");
        if (begin == std::string::npos)
            continue;
        const auto end = line.find_last_not_of(" \t\r");
        return line.substr(begin, end - begin + 1);
    }
    return {};
}

/// @brief Reads a small integer sysctl file.
/// @param path /proc/sys path.
/// @return Value, or no value when missing.
/// @throws None.
std::optional<long> read_sysctl(const char *path)
{
    std::ifstream input(path);
    long value = 0;
    if (input >> value)
        return value;
    return std::nullopt;
}

/// @brief Checks one tool requirement.
HostCheckResult check_tool(const ToolRequirement &requirement, const std::string &search_path,
                           const std::filesystem::path &bubblewrap)
{
    HostCheckResult result;
    result.label = requirement.label;
    result.feature = requirement.feature;
    result.minimum = requirement.minimum;
    const CheckStatus problem = requirement.required ? CheckStatus::Failed : CheckStatus::Warning;

    std::filesystem::path program;
    if (requirement.programs.front() == "bwrap")
    {
        // The sandbox's own choice: $ALFS_BWRAP, bundled, or PATH.
        std::error_code error;
        if (bubblewrap.has_parent_path() && std::filesystem::is_regular_file(bubblewrap, error))
            program = bubblewrap;
    }
    else
    {
        for (const std::string &name : requirement.programs)
        {
            program = find_program(name, search_path);
            if (!program.empty())
                break;
        }
    }
    if (program.empty())
    {
        result.status = problem;
        std::string names;
        for (const std::string &name : requirement.programs)
            names += (names.empty() ? "" : " / ") + name;
        result.detail = "not found (" + names + "): " + requirement.purpose;
        if (requirement.programs.front() == "bwrap")
            result.detail += "; build alfs-next with the third_party/bubblewrap "
                             "submodule (libexec/alfs-next/bwrap) or install bwrap";
        return result;
    }
    result.found = program.string();

    std::vector<std::string> arguments = {program.string()};
    arguments.insert(arguments.end(), requirement.version_arguments.begin(),
                     requirement.version_arguments.end());
    const CommandOutput output = capture(arguments, search_path);
    if (!requirement.expect.empty() && output.text.find(requirement.expect) == std::string::npos)
    {
        result.status = problem;
        result.detail = "is not " + requirement.expect + " (\"" + first_line(output.text) +
                        "\"): " + requirement.purpose;
        return result;
    }
    if (const auto version = extract_version(output.text))
        result.version = *version;
    if (requirement.minimum.empty())
    {
        result.detail = requirement.purpose;
        return result;
    }
    if (result.version.empty())
    {
        result.status = CheckStatus::Warning;
        result.detail =
            "version not recognized (\"" + first_line(output.text) + "\"): " + requirement.purpose;
        return result;
    }
    if (compare_versions(result.version, requirement.minimum) < 0)
    {
        result.status = problem;
        result.detail = "older than " + requirement.minimum + ": " + requirement.purpose;
        return result;
    }
    result.detail = requirement.purpose;
    if (requirement.programs.front() == "bwrap" && program == bundled_bubblewrap_path())
        result.label += " [bundled]";
    return result;
}

/// @brief Checks the running kernel against a minimum.
HostCheckResult check_kernel(const std::string &release, ToolFeature feature,
                             std::string_view minimum, bool required, const std::string &purpose)
{
    HostCheckResult result;
    result.label = "Linux kernel";
    result.feature = feature;
    result.found = release;
    result.minimum = std::string(minimum);
    result.version = extract_version(release).value_or("");
    if (result.version.empty())
    {
        result.status = CheckStatus::Warning;
        result.detail = "kernel version not recognized: " + purpose;
    }
    else if (compare_versions(result.version, minimum) < 0)
    {
        result.status = required ? CheckStatus::Failed : CheckStatus::Warning;
        result.detail = "older than " + std::string(minimum) + ": " + purpose;
    }
    else
    {
        result.detail = purpose;
    }
    return result;
}

/// @brief Reports the linked libarchive and its compressors.
HostCheckResult check_archive_library()
{
    HostCheckResult result;
    result.label = "Archive library";
    result.feature = ToolFeature::Core;
    result.found = archive_library_version();
    result.version = extract_version(result.found).value_or("");
    const std::vector<std::string> missing = missing_archive_filters();
    if (missing.empty())
    {
        result.detail = "sources, archives, and initramfs are handled in-process";
        return result;
    }
    std::string names;
    for (const std::string &name : missing)
        names += (names.empty() ? "" : ", ") + name;
    result.status = CheckStatus::Failed;
    result.detail =
        "libarchive lacks built-in " + names + " support; rebuild with -DALFS_BUNDLED_ARCHIVE=ON";
    return result;
}

/// @brief Checks that the prebuilt rootless ownership recorder is installed.
HostCheckResult check_ownership_recorder()
{
    HostCheckResult result;
    result.label = "Ownership recorder";
    result.feature = ToolFeature::Core;
    const std::filesystem::path path = ownership_recorder_path();
    if (path.empty())
    {
        result.status = CheckStatus::Warning;
        result.detail = std::string(kOwnershipRecorderName) +
                        " not found next to alfs-builder or in libexec/alfs-next "
                        "(reinstall, or set ALFS_CHOWN_SHIM); staged files would be "
                        "owned by root";
        return result;
    }
    result.found = path.string();
    result.detail = "records chown calls of rootless builds";
    return result;
}

/// @brief Tells whether Landlock keeps the steps of packages that need the network off the
///        host's abstract UNIX sockets.
///
/// @details Such steps share the host's network namespace and with it its abstract
/// UNIX sockets, which no mount hides; the sandbox scopes them from Landlock ABI
/// kAbstractSocketScopeLandlockAbi (Linux 6.12) on. Without it builds still run, so
/// this is a warning, never a failure.
///
/// @return The result, labeled "Landlock ABI".
/// @throws None.
HostCheckResult check_abstract_socket_scope()
{
    HostCheckResult result;
    result.label = "Landlock ABI";
    result.feature = ToolFeature::Core;
    result.minimum = std::to_string(kAbstractSocketScopeLandlockAbi);
    const int abi = landlock_abi_version();
    if (abi > 0)
        result.version = std::to_string(abi);
    if (abi >= kAbstractSocketScopeLandlockAbi)
    {
        result.found = "abstract sockets scoped";
        result.detail = "keeps the steps of packages that need the network off the host's "
                        "abstract UNIX sockets";
        return result;
    }
    result.status = CheckStatus::Warning;
    result.found = abi > 0 ? "no abstract socket scope" : "not available";
    result.detail = "the steps of packages that need the network can connect to the host's "
                    "abstract UNIX sockets, such as an X server's; Landlock ABI 6 (Linux 6.12) "
                    "keeps them off ('build --offline' refuses such packages)";
    return result;
}

/// @brief What to do when alfs-next was built without its 32-bit x86 files.
constexpr std::string_view kIa32BuildHint =
    "alfs-next builds it only when its C compiler links 32-bit x86 programs: install "
    "gcc-multilib (Debian, Ubuntu) or the 32-bit glibc development files, then build and "
    "install alfs-next again";

/// @brief Runs the 32-bit test program: does the kernel run 32-bit x86 programs?
/// @details The program is run directly, not in a sandbox: it is built with alfs-next,
/// makes one system call (exit), and reads nothing.
/// @param search_path PATH for the program.
/// @return Ok when the program ran and exited with 0, otherwise Failed with the reason.
/// @throws None.
HostCheckResult check_ia32_programs(const std::string &search_path)
{
    HostCheckResult result;
    result.label = "32-bit programs";
    result.feature = ToolFeature::Ia32;
    const std::filesystem::path probe = ia32_probe_path();
    if (probe.empty())
    {
        result.status = CheckStatus::Failed;
        result.detail = std::string("cannot check: ") + std::string(kIa32ProbeName) +
                        " was not found next to alfs-builder or in libexec/alfs-next (set "
                        "ALFS_IA32_PROBE); " +
                        std::string(kIa32BuildHint);
        return result;
    }
    core::SubprocessRequest request;
    request.argv = {probe.string()};
    request.environment = {"PATH=" + search_path, "LC_ALL=C"};
    request.timeout = std::chrono::seconds(15);
    request.output_limit = 4096;
    core::SubprocessResult run;
    try
    {
        run = core::run_subprocess(request);
    }
    catch (const std::exception &error)
    {
        run.start_error = error.what();
    }
    if (run.exit_code == 0)
    {
        result.found = "run";
        result.detail = "the kernel runs 32-bit x86 programs (IA32 emulation)";
        return result;
    }
    result.status = CheckStatus::Failed;
    std::string reason = run.start_error;
    if (reason.empty())
        reason = probe.string() + (run.timed_out ? std::string(" timed out")
                                                 : " exited with " + std::to_string(run.exit_code));
    result.detail = reason +
                    ": the kernel needs IA32 emulation (CONFIG_IA32_EMULATION, not turned off "
                    "with the boot parameter ia32_emulation=0) to run a 32-bit system's programs";
    return result;
}

/// @brief Checks one 32-bit preload library built with alfs-next.
/// @param label Display name.
/// @param path Result of its lookup; empty when it was not found.
/// @param file Its name below kLib32Directory.
/// @param variable Environment variable that names it.
/// @param missing Status when it is missing.
/// @param purpose What it does, shown when it was found.
/// @return The check result.
/// @throws None.
HostCheckResult check_ia32_library(std::string label, const std::filesystem::path &path,
                                   std::string_view file, std::string_view variable,
                                   CheckStatus missing, std::string purpose)
{
    HostCheckResult result;
    result.label = std::move(label);
    result.feature = ToolFeature::Ia32;
    if (path.empty())
    {
        result.status = missing;
        result.detail = std::string(kLib32Directory) + "/" + std::string(file) +
                        " was not found next to alfs-builder or in libexec/alfs-next (set " +
                        std::string(variable) + "); " + std::string(kIa32BuildHint);
        return result;
    }
    result.found = path.string();
    result.detail = std::move(purpose);
    return result;
}

/// @brief Adds the checks of a build for a 32-bit x86 system.
/// @param results Results to extend.
/// @param search_path PATH for the test program.
/// @param target_arch Plan architecture (see HostCheckOptions::target_arch).
/// @throws None.
void add_ia32_checks(std::vector<HostCheckResult> &results, const std::string &search_path,
                     std::string_view target_arch)
{
    if (!builds_ia32_systems())
    {
        HostCheckResult result;
        result.label = "32-bit x86 builds";
        result.feature = ToolFeature::Ia32;
        result.status = CheckStatus::Failed;
        result.detail = "only an x86_64 alfs-builder builds 32-bit x86 systems";
        results.push_back(std::move(result));
        return;
    }
    results.push_back(check_ia32_programs(search_path));
    results.push_back(
        check_ia32_library("Ownership recorder (32-bit)", ownership_recorder_path(TargetAbi::Ia32),
                           kOwnershipRecorderName, "ALFS_CHOWN_SHIM32", CheckStatus::Failed,
                           "records chown calls of 32-bit rootless builds"));
    // PER_LINUX32 already reports i686; any other machine name needs the shim.
    if (target_arch == "i686")
        return;
    results.push_back(check_ia32_library(
        "Machine name shim (32-bit)", machine_name_shim_path(), kMachineNameShimName,
        "ALFS_UNAME_SHIM32", target_arch.empty() ? CheckStatus::Warning : CheckStatus::Failed,
        "shows the steps of an i586 build the machine i586; needed by i586 plans only"));
}

/// @brief Explains common reasons why unprivileged user namespaces fail.
std::string user_namespace_hints(const std::filesystem::path &bwrap)
{
    std::string hints;
    if (read_sysctl("/proc/sys/kernel/unprivileged_userns_clone") == 0L)
        hints += " Enable them: sysctl kernel.unprivileged_userns_clone=1.";
    if (read_sysctl("/proc/sys/user/max_user_namespaces") == 0L)
        hints += " Raise user.max_user_namespaces (it is 0).";
    if (read_sysctl("/proc/sys/kernel/apparmor_restrict_unprivileged_userns") == 1L)
        hints += " AppArmor restricts unprivileged user namespaces: give " + bwrap.string() +
                 " an AppArmor profile with 'userns,' (distribution profiles only cover "
                 "/usr/bin/bwrap) or set kernel.apparmor_restrict_unprivileged_userns=0.";
    return hints;
}

/// @brief Starts a minimal rootless sandbox like the build does.
HostCheckResult probe_user_namespaces(const std::filesystem::path &bwrap,
                                      const std::string &search_path)
{
    HostCheckResult result;
    result.label = "Rootless sandbox";
    result.feature = ToolFeature::Core;
    const CommandOutput output =
        capture({bwrap.string(), "--unshare-all", "--unshare-user", "--disable-userns",
                 "--die-with-parent", "--ro-bind", "/", "/", "--proc", "/proc", "--dev", "/dev",
                 "--", "/bin/sh", "-c", "exit 0"},
                search_path);
    if (output.exit_code == 0)
    {
        result.found = "user namespaces work";
        result.detail = "bwrap --unshare-user --disable-userns";
        return result;
    }
    result.status = CheckStatus::Failed;
    result.detail = "bwrap cannot create a user namespace (\"" + first_line(output.text) + "\")." +
                    user_namespace_hints(bwrap);
    return result;
}

/// @brief Checks that root steps of a rootless sandbox keep their capabilities.
///
/// @details Staged root steps run as uid 0 in a user namespace with
/// `CAP_DAC_OVERRIDE` and friends (as `NamespaceJail` starts them). Ubuntu's
/// `bwrap-userns-restrict` AppArmor profile, which confines `/usr/bin/bwrap`,
/// runs the sandbox under `unpriv_bwrap`, which denies every capability: the
/// user namespace works, but root steps then fail on files root may write
/// (`/etc/gshadow: Permission denied`). Writing a mode-0 file as its owner
/// needs `CAP_DAC_OVERRIDE`, so it tells the two apart.
HostCheckResult probe_root_capabilities(const std::filesystem::path &bwrap,
                                        const std::string &search_path)
{
    HostCheckResult result;
    result.label = "Sandbox root steps";
    result.feature = ToolFeature::Core;
    const CommandOutput output =
        capture({bwrap.string(),
                 "--unshare-all",
                 "--unshare-user",
                 "--disable-userns",
                 "--die-with-parent",
                 "--ro-bind",
                 "/",
                 "/",
                 "--proc",
                 "/proc",
                 "--dev",
                 "/dev",
                 "--tmpfs",
                 "/tmp",
                 "--uid",
                 "0",
                 "--gid",
                 "0",
                 "--cap-add",
                 "CAP_DAC_OVERRIDE",
                 "--",
                 "/bin/sh",
                 "-c",
                 ": > /tmp/probe && chmod 0 /tmp/probe && echo ok > /tmp/probe"},
                search_path);
    if (output.exit_code == 0)
    {
        result.found = "capabilities work";
        result.detail = "uid 0 with CAP_DAC_OVERRIDE writes a mode-0 file";
        return result;
    }
    result.status = CheckStatus::Failed;
    result.detail =
        "root steps in the sandbox lack their capabilities (\"" + first_line(output.text) +
        "\"). An AppArmor profile confining " + bwrap.string() +
        " probably denies them (Ubuntu's bwrap-userns-restrict confines /usr/bin/bwrap): "
        "build with the bundled bwrap (-DALFS_BUNDLED_BWRAP=ON, the default) and give it a "
        "profile with 'userns,', or unload that profile.";
    return result;
}

/// @brief Mounts a tiny overlay in a rootless sandbox and checks the capture.
HostCheckResult probe_overlay(const std::filesystem::path &bwrap, const std::string &search_path,
                              const std::filesystem::path &scratch, bool rootless)
{
    HostCheckResult result;
    result.label = "Overlay capture";
    result.feature = ToolFeature::Overlay;
    std::error_code error;
    const std::filesystem::path parent =
        scratch.empty() ? std::filesystem::temp_directory_path(error) : scratch;
    // mkdtemp: an unpredictable, private directory that no other user can
    // have planted (the old alfs-doctor-<pid> name in /tmp could be).
    std::string pattern = (parent / "alfs-doctor-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr)
    {
        result.status = CheckStatus::Warning;
        result.detail = "cannot create a probe directory in " + parent.string() + ": " +
                        core::errno_text(errno) + "; file tracking falls back to snapshots";
        return result;
    }
    const std::filesystem::path base = pattern;
    const auto lower = base / "lower";
    const auto upper = base / "upper";
    const auto work = base / "work";
    std::filesystem::create_directories(lower, error);
    std::filesystem::create_directories(upper, error);
    std::filesystem::create_directories(work, error);
    std::vector<std::string> arguments = {bwrap.string()};
    if (rootless)
        arguments.insert(arguments.end(), {"--unshare-all", "--unshare-user", "--disable-userns"});
    else
        arguments.insert(arguments.end(), {"--unshare-pid", "--unshare-net"});
    arguments.insert(arguments.end(),
                     {"--die-with-parent", "--ro-bind", "/", "/", "--overlay-src", lower.string(),
                      "--overlay", upper.string(), work.string(), lower.string(), "--", "/bin/sh",
                      // The path is an argument, never part of the script.
                      "-c", "echo probe > \"$1\"", "sh", (lower / "probe").string()});
    const CommandOutput output = capture(arguments, search_path);
    const bool captured = std::filesystem::exists(upper / "probe", error);
    const bool leaked = std::filesystem::exists(lower / "probe", error);
    // The kernel leaves a mode-000 work directory behind.
    ::chmod((work / "work").c_str(), 0700);
    std::filesystem::remove_all(base, error);
    if (output.exit_code == 0 && captured && !leaked)
    {
        result.found = "overlays work";
        result.detail = "precise file tracking available";
        return result;
    }
    result.status = CheckStatus::Warning;
    result.detail = "overlay mount failed (\"" + first_line(output.text) +
                    "\"); file tracking falls back to snapshots";
    return result;
}
} // namespace

bool builds_ia32_systems()
{
    return target_abi_for_arch("i686") == TargetAbi::Ia32;
}

std::vector<HostCheckResult> run_host_checks(const HostCheckOptions &options)
{
    std::string search_path = options.search_path;
    if (search_path.empty())
    {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): alfs-builder never changes its environment.
        const char *path = std::getenv("PATH");
        search_path = path ? path : "/usr/local/bin:/usr/bin:/bin";
    }
    std::string release = options.kernel_release;
    if (release.empty())
    {
        struct utsname name{};
        if (::uname(&name) == 0)
            release = name.release;
    }

    const std::filesystem::path bubblewrap =
        options.bubblewrap.empty() ? bubblewrap_program_path(search_path) : options.bubblewrap;
    std::vector<HostCheckResult> results;
    const auto selected = [&](ToolFeature feature)
    {
        return options.features.contains(feature);
    };
    for (const ToolFeature feature : {ToolFeature::Core, ToolFeature::Overlay, ToolFeature::Fetch,
                                      ToolFeature::Image, ToolFeature::Live, ToolFeature::Ia32})
    {
        if (!selected(feature))
            continue;
        if (feature == ToolFeature::Core && options.rootless)
            results.push_back(check_kernel(release, feature, kMinimumKernel, true,
                                           "rootless sandbox (per-namespace limits for "
                                           "bwrap --disable-userns)"));
        if (feature == ToolFeature::Overlay && options.rootless)
            results.push_back(check_kernel(release, feature, kMinimumOverlayKernel, false,
                                           "overlay mounts in user namespaces"));
        for (const ToolRequirement &requirement : host_tool_requirements())
        {
            if (requirement.feature == feature)
                results.push_back(check_tool(requirement, search_path, bubblewrap));
        }
        if (feature == ToolFeature::Core)
            results.push_back(check_archive_library());
        if (feature == ToolFeature::Core && options.rootless)
            results.push_back(check_ownership_recorder());
        if (feature == ToolFeature::Core && options.network_sandbox)
            results.push_back(check_abstract_socket_scope());
        if (feature == ToolFeature::Ia32)
            add_ia32_checks(results, search_path, options.target_arch);
        if (!options.functional || !bubblewrap.has_parent_path())
            continue;
        if (feature == ToolFeature::Core && options.rootless)
        {
            results.push_back(probe_user_namespaces(bubblewrap, search_path));
            if (results.back().status != CheckStatus::Failed)
                results.push_back(probe_root_capabilities(bubblewrap, search_path));
        }
        if (feature == ToolFeature::Overlay)
            results.push_back(probe_overlay(bubblewrap, search_path, options.scratch_directory,
                                            options.rootless));
    }
    return results;
}

bool host_checks_passed(const std::vector<HostCheckResult> &results)
{
    return std::ranges::none_of(results, [](const HostCheckResult &result)
                                { return result.status == CheckStatus::Failed; });
}

std::string format_host_checks(const std::vector<HostCheckResult> &results)
{
    std::ostringstream out;
    std::optional<ToolFeature> current;
    std::size_t failed = 0;
    std::size_t warnings = 0;
    // Columns fit the longest label and version, so a long label such as
    // "Bubblewrap (overlays) [bundled]" never runs into the next column.
    const auto version_text = [](const HostCheckResult &result)
    {
        std::string version = result.version.empty() ? "-" : result.version;
        if (!result.minimum.empty())
            version += " (>= " + result.minimum + ")";
        return version;
    };
    std::size_t label_width = 22;
    std::size_t version_width = 20;
    for (const HostCheckResult &result : results)
    {
        label_width = std::max(label_width, result.label.size());
        version_width = std::max(version_width, version_text(result).size());
    }
    for (const HostCheckResult &result : results)
    {
        if (!current || *current != result.feature)
        {
            current = result.feature;
            out << "[" << tool_feature_name(result.feature) << "]\n";
        }
        const char *tag = result.status == CheckStatus::Ok        ? "OK  "
                          : result.status == CheckStatus::Warning ? "WARN"
                                                                  : "FAIL";
        failed += static_cast<std::size_t>(result.status == CheckStatus::Failed);
        warnings += static_cast<std::size_t>(result.status == CheckStatus::Warning);
        out << "  " << tag << "  " << std::left << std::setw(static_cast<int>(label_width + 2))
            << result.label << std::setw(static_cast<int>(version_width + 2))
            << version_text(result) << result.found << '\n';
        if (result.status != CheckStatus::Ok)
            out << "        " << result.detail << '\n';
    }
    out << (failed == 0 ? "All required tools are available" : "Required tools are missing") << " ("
        << failed << " failed, " << warnings << " warnings).\n";
    return out.str();
}
} // namespace alfs::runner
