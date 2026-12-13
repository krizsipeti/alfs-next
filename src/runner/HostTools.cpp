#include "alfs/runner/HostTools.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <map>
#include <poll.h>
#include <signal.h>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

namespace alfs::runner
{
    ToolFeature parse_tool_feature(std::string_view name)
    {
        static const std::map<std::string_view, ToolFeature> kFeatures = {
            {"core", ToolFeature::Core},       {"overlay", ToolFeature::Overlay},
            {"fetch", ToolFeature::Fetch},     {"image", ToolFeature::Image},
            {"live", ToolFeature::Live}};
        const auto found = kFeatures.find(name);
        if (found == kFeatures.end())
            throw std::runtime_error("Unknown tool feature '" + std::string(name) +
                                     "'; expected core, overlay, fetch, image, or live.");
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
        }
        return "core";
    }

    const std::vector<ToolRequirement> &host_tool_requirements()
    {
        static const std::vector<ToolRequirement> kRequirements = {
            // Core: build, add, remove.
            {"Bubblewrap", {"bwrap"}, {"--version"}, "0.8.0", "", ToolFeature::Core, true,
             "build sandbox; --disable-userns needs 0.8.0"},
            {"Bash", {"bash"}, {"--version"}, "3.2", "", ToolFeature::Core, true,
             "book host-requirement script and host-side build steps"},
            // Overlay file tracking.
            {"Bubblewrap (overlays)", {"bwrap"}, {"--version"}, "0.10.0", "",
             ToolFeature::Overlay, false,
             "--overlay for precise file tracking; older versions use snapshots"},
            // Book checkouts.
            {"Git", {"git"}, {"--version"}, "2.23", "", ToolFeature::Fetch, true,
             "fetch: clone/update books (git switch)"},
            // Disk images.
            {"sfdisk (util-linux)", {"sfdisk"}, {"--version"}, "2.26", "", ToolFeature::Image,
             true, "GPT partition table"},
            {"mkfs.ext4 (e2fsprogs)", {"mkfs.ext4"}, {"-V"}, "1.43", "", ToolFeature::Image,
             true, "root filesystem populated with -d"},
            {"debugfs (e2fsprogs)", {"debugfs"}, {"-V"}, "1.43", "", ToolFeature::Image, true,
             "rootless file ownership in the image"},
            {"mkfs.vfat (dosfstools)", {"mkfs.vfat", "mkfs.fat"}, {"--help"}, "3.0", "",
             ToolFeature::Image, true, "EFI system partition (uefi/hybrid boot)"},
            {"mmd (mtools)", {"mmd"}, {"--version"}, "4.0", "", ToolFeature::Image, true,
             "EFI partition directories"},
            {"mcopy (mtools)", {"mcopy"}, {"--version"}, "4.0", "", ToolFeature::Image, true,
             "EFI partition files"},
            {"grub-mkstandalone", {"grub-mkstandalone"}, {"--version"}, "2.02", "",
             ToolFeature::Image, false,
             "EFI loader when the rootfs has none (uefi/hybrid boot)"},
            {"grub-mkimage", {"grub-mkimage"}, {"--version"}, "2.02", "", ToolFeature::Image,
             false, "BIOS core image (bios/hybrid boot)"},
            {"grub-bios-setup", {"grub-bios-setup", "grub-install"}, {"--version"}, "2.02", "",
             ToolFeature::Image, false, "BIOS boot sector (bios/hybrid boot)"},
            {"qemu-img", {"qemu-img"}, {"--version"}, "", "", ToolFeature::Image, false,
             "qcow2 output only"},
            // Live mode: the running system is the target.
            {"setpriv (util-linux)", {"setpriv"}, {"--version"}, "2.24", "", ToolFeature::Live,
             true, "unprivileged build steps without a user namespace"},
        };
        return kRequirements;
    }

    std::optional<std::string> extract_version(std::string_view text)
    {
        for (std::size_t index = 0; index < text.size(); ++index)
        {
            if (!std::isdigit(static_cast<unsigned char>(text[index])))
                continue;
            if (index > 0 && (std::isalnum(static_cast<unsigned char>(text[index - 1])) &&
                              text[index - 1] != 'v' && text[index - 1] != 'V'))
            {
                // Skip digits glued to words ("x86_64", "md5"); "v1.5" is fine.
                while (index < text.size() && std::isalnum(static_cast<unsigned char>(text[index])))
                    ++index;
                continue;
            }
            std::size_t end = index;
            bool has_dot = false;
            while (end < text.size() &&
                   (std::isdigit(static_cast<unsigned char>(text[end])) ||
                    (text[end] == '.' && end + 1 < text.size() &&
                     std::isdigit(static_cast<unsigned char>(text[end + 1])))))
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
            return std::filesystem::is_regular_file(path, error) &&
                   ::access(path.c_str(), X_OK) == 0;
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
        CommandOutput capture(const std::vector<std::string> &arguments,
                              const std::string &search_path)
        {
            CommandOutput result;
            int pipe_fds[2];
            if (::pipe(pipe_fds) != 0)
                return result;
            const pid_t child = ::fork();
            if (child < 0)
            {
                ::close(pipe_fds[0]);
                ::close(pipe_fds[1]);
                return result;
            }
            if (child == 0)
            {
                const int null_fd = ::open("/dev/null", O_RDONLY);
                if (null_fd >= 0)
                    (void)::dup2(null_fd, STDIN_FILENO);
                (void)::dup2(pipe_fds[1], STDOUT_FILENO);
                (void)::dup2(pipe_fds[1], STDERR_FILENO);
                ::close(pipe_fds[0]);
                ::close(pipe_fds[1]);
                ::setenv("PATH", search_path.c_str(), 1);
                ::setenv("LC_ALL", "C", 1);
                std::vector<char *> argv;
                std::vector<std::string> copy = arguments;
                for (std::string &argument : copy)
                    argv.push_back(argument.data());
                argv.push_back(nullptr);
                ::execv(argv.front(), argv.data());
                _exit(127);
            }
            ::close(pipe_fds[1]);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
            std::array<char, 4096> buffer{};
            bool timed_out = false;
            for (;;)
            {
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now());
                if (remaining.count() <= 0)
                {
                    timed_out = true;
                    break;
                }
                pollfd descriptor{pipe_fds[0], POLLIN, 0};
                const int ready = ::poll(&descriptor, 1, static_cast<int>(remaining.count()));
                if (ready < 0 && errno == EINTR)
                    continue;
                if (ready <= 0)
                {
                    timed_out = ready == 0;
                    break;
                }
                const ssize_t count = ::read(pipe_fds[0], buffer.data(), buffer.size());
                if (count <= 0)
                    break;
                if (result.text.size() < 65536)
                    result.text.append(buffer.data(), static_cast<std::size_t>(count));
            }
            ::close(pipe_fds[0]);
            if (timed_out)
                ::kill(child, SIGKILL);
            int status = 0;
            while (::waitpid(child, &status, 0) < 0 && errno == EINTR)
            {
            }
            if (!timed_out && WIFEXITED(status))
                result.exit_code = WEXITSTATUS(status);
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
        HostCheckResult check_tool(const ToolRequirement &requirement,
                                   const std::string &search_path,
                                   const std::filesystem::path &bubblewrap)
        {
            HostCheckResult result;
            result.label = requirement.label;
            result.feature = requirement.feature;
            result.minimum = requirement.minimum;
            const CheckStatus problem =
                requirement.required ? CheckStatus::Failed : CheckStatus::Warning;

            std::filesystem::path program;
            if (requirement.programs.front() == "bwrap")
            {
                // The sandbox's own choice: $ALFS_BWRAP, bundled, or PATH.
                std::error_code error;
                if (bubblewrap.has_parent_path() &&
                    std::filesystem::is_regular_file(bubblewrap, error))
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
            if (!requirement.expect.empty() &&
                output.text.find(requirement.expect) == std::string::npos)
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
                result.detail = "version not recognized (\"" + first_line(output.text) +
                                "\"): " + requirement.purpose;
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
                                     std::string_view minimum, bool required,
                                     const std::string &purpose)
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
            result.detail = "libarchive lacks built-in " + names +
                            " support; rebuild with -DALFS_BUNDLED_ARCHIVE=ON";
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
            const CommandOutput output = capture(
                {bwrap.string(), "--unshare-all", "--unshare-user", "--disable-userns",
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
            result.detail = "bwrap cannot create a user namespace (\"" + first_line(output.text) +
                            "\")." + user_namespace_hints(bwrap);
            return result;
        }

        /// @brief Mounts a tiny overlay in a rootless sandbox and checks the capture.
        HostCheckResult probe_overlay(const std::filesystem::path &bwrap,
                                      const std::string &search_path,
                                      const std::filesystem::path &scratch, bool rootless)
        {
            HostCheckResult result;
            result.label = "Overlay capture";
            result.feature = ToolFeature::Overlay;
            std::error_code error;
            std::filesystem::path base = scratch.empty()
                                             ? std::filesystem::temp_directory_path(error)
                                             : scratch;
            base /= "alfs-doctor-" + std::to_string(::getpid());
            std::filesystem::remove_all(base, error);
            const auto lower = base / "lower";
            const auto upper = base / "upper";
            const auto work = base / "work";
            std::filesystem::create_directories(lower, error);
            std::filesystem::create_directories(upper, error);
            std::filesystem::create_directories(work, error);
            std::vector<std::string> arguments = {bwrap.string()};
            if (rootless)
                arguments.insert(arguments.end(), {"--unshare-all", "--unshare-user",
                                                   "--disable-userns"});
            else
                arguments.insert(arguments.end(), {"--unshare-pid", "--unshare-net"});
            arguments.insert(arguments.end(),
                             {"--die-with-parent", "--ro-bind", "/", "/", "--overlay-src",
                              lower.string(), "--overlay", upper.string(), work.string(),
                              lower.string(), "--", "/bin/sh", "-c",
                              "echo probe > '" + lower.string() + "/probe'"});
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

    std::vector<HostCheckResult> run_host_checks(const HostCheckOptions &options)
    {
        std::string search_path = options.search_path;
        if (search_path.empty())
        {
            const char *path = std::getenv("PATH");
            search_path = path ? path : "/usr/local/bin:/usr/bin:/bin";
        }
        std::string release = options.kernel_release;
        if (release.empty())
        {
            struct utsname name
            {
            };
            if (::uname(&name) == 0)
                release = name.release;
        }

        const std::filesystem::path bubblewrap = options.bubblewrap.empty()
                                                     ? bubblewrap_program_path(search_path)
                                                     : options.bubblewrap;
        std::vector<HostCheckResult> results;
        const auto selected = [&](ToolFeature feature)
        { return options.features.contains(feature); };
        for (ToolFeature feature : {ToolFeature::Core, ToolFeature::Overlay, ToolFeature::Fetch,
                                    ToolFeature::Image, ToolFeature::Live})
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
            if (!options.functional || !bubblewrap.has_parent_path())
                continue;
            if (feature == ToolFeature::Core && options.rootless)
                results.push_back(probe_user_namespaces(bubblewrap, search_path));
            if (feature == ToolFeature::Overlay)
                results.push_back(probe_overlay(bubblewrap, search_path,
                                                options.scratch_directory, options.rootless));
        }
        return results;
    }

    bool host_checks_passed(const std::vector<HostCheckResult> &results)
    {
        return std::none_of(results.begin(), results.end(), [](const HostCheckResult &result)
                            { return result.status == CheckStatus::Failed; });
    }

    std::string format_host_checks(const std::vector<HostCheckResult> &results)
    {
        std::ostringstream out;
        std::optional<ToolFeature> current;
        std::size_t failed = 0;
        std::size_t warnings = 0;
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
            failed += result.status == CheckStatus::Failed;
            warnings += result.status == CheckStatus::Warning;
            std::string version = result.version.empty() ? "-" : result.version;
            if (!result.minimum.empty())
                version += " (>= " + result.minimum + ")";
            out << "  " << tag << "  " << std::left << std::setw(24) << result.label
                << std::setw(22) << version << result.found << '\n';
            if (result.status != CheckStatus::Ok)
                out << "        " << result.detail << '\n';
        }
        out << (failed == 0 ? "All required tools are available" : "Required tools are missing")
            << " (" << failed << " failed, " << warnings << " warnings).\n";
        return out.str();
    }
} // namespace alfs::runner
