#pragma once
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{
/// @brief What a host tool is needed for.
enum class ToolFeature
{
    /// @brief build/add/remove: sandbox, source unpacking, archives.
    Core,
    /// @brief Overlay file tracking (track_method auto/overlay).
    Overlay,
    /// @brief fetch: book repositories.
    Fetch,
    /// @brief image: bootable disk images.
    Image,
    /// @brief add/remove --live on the running system.
    Live,
    /// @brief build/add of a plan for a 32-bit x86 system (i686, i586) on an x86_64 host:
    ///        the kernel runs 32-bit programs, and the 32-bit preload libraries were built.
    Ia32
};

/// @brief Parses a feature name (core, overlay, fetch, image, live, ia32).
/// @param name Feature name.
/// @return Parsed feature.
/// @throws std::runtime_error For an unknown name.
[[nodiscard]] ToolFeature parse_tool_feature(std::string_view name);

/// @brief Returns the lower-case feature name.
/// @param feature Feature.
/// @return Name used on the command line.
/// @throws None.
[[nodiscard]] std::string_view tool_feature_name(ToolFeature feature);

/// @brief One external program alfs-next runs.
struct ToolRequirement
{
    /// @brief Display name ("GNU tar").
    std::string label;
    /// @brief Program names; the first one found on PATH is used.
    std::vector<std::string> programs;
    /// @brief Arguments that print the version (stdin is /dev/null).
    std::vector<std::string> version_arguments;
    /// @brief Minimum version, empty when any version works.
    std::string minimum;
    /// @brief Text the version output must contain (e.g. "GNU tar"), or empty.
    std::string expect;
    /// @brief Feature the tool belongs to.
    ToolFeature feature = ToolFeature::Core;
    /// @brief False for recommended tools (a problem is only a warning).
    bool required = true;
    /// @brief Why alfs-next needs it.
    std::string purpose;
};

/// @brief Returns every external program alfs-next uses, with minimum versions.
/// @return Requirement table in display order.
/// @throws None.
[[nodiscard]] const std::vector<ToolRequirement> &host_tool_requirements();

/// @brief Outcome of one check.
enum class CheckStatus
{
    Ok,
    Warning,
    Failed
};

/// @brief Result of one host check.
struct HostCheckResult
{
    std::string label;
    ToolFeature feature = ToolFeature::Core;
    CheckStatus status = CheckStatus::Ok;
    /// @brief Program path or probed value ("/usr/bin/bwrap", "6.8.0").
    std::string found;
    /// @brief Detected version, if any.
    std::string version;
    /// @brief Minimum version, if any.
    std::string minimum;
    /// @brief Explanation for warnings and failures, or the purpose.
    std::string detail;
};

/// @brief Extracts the first dotted version number ("1.35", "0.10.0").
/// @param text Version output.
/// @return Version, or no value when the text contains none.
/// @throws None.
[[nodiscard]] std::optional<std::string> extract_version(std::string_view text);

/// @brief Compares dotted versions numerically ("0.10.0" > "0.8.1").
/// @param left First version.
/// @param right Second version.
/// @return Negative, zero, or positive like strcmp.
/// @throws None.
[[nodiscard]] int compare_versions(std::string_view left, std::string_view right);

/// @brief Finds an executable on a PATH-style search list.
/// @param program Program name (a path containing '/' is checked directly).
/// @param search_path Colon-separated directories.
/// @return Executable path, or an empty path.
/// @throws None.
[[nodiscard]] std::filesystem::path find_program(std::string_view program,
                                                 std::string_view search_path);

/// @brief Selects and configures the host checks.
struct HostCheckOptions
{
    /// @brief Features to check.
    std::set<ToolFeature> features = {ToolFeature::Core, ToolFeature::Overlay, ToolFeature::Fetch};
    /// @brief Also run bwrap to test user namespaces and overlays.
    bool functional = true;
    /// @brief Rootless sandbox (staged targets) rather than live mode.
    bool rootless = true;
    /// @brief PATH used to look up programs (empty: the process PATH).
    std::string search_path;
    /// @brief Kernel release to check (empty: uname()).
    std::string kernel_release;
    /// @brief Bubblewrap to check (empty: the sandbox's choice, see
    ///        bubblewrap_program_path()).
    std::filesystem::path bubblewrap;
    /// @brief Directory for the overlay probe (empty: the system temp directory).
    std::filesystem::path scratch_directory;
    /// @brief `target_arch` of the plan the ToolFeature::Ia32 checks are for: `i686` needs
    ///        no machine name shim, another 32-bit x86 architecture fails without it; empty
    ///        (`doctor`): a missing shim is only a warning.
    std::string target_arch;
    /// @brief With ToolFeature::Core, also report whether Landlock keeps the steps of
    ///        packages that need the network off the host's abstract UNIX sockets
    ///        (`doctor`); without it that is a warning. The build pre-flight leaves it out:
    ///        most plans have no such package, and the build warns when one starts.
    bool network_sandbox = false;
};

/// @brief Minimum kernel for the rootless sandbox (bwrap --disable-userns).
inline constexpr std::string_view kMinimumKernel = "4.9";
/// @brief Minimum kernel for overlay mounts inside user namespaces.
inline constexpr std::string_view kMinimumOverlayKernel = "5.11";

/// @brief Tells whether this alfs-builder can build 32-bit x86 systems at all.
/// @return True when it is an x86_64 program (target_abi_for_arch() gives TargetAbi::Ia32
///         for `i686`); the host checks of ToolFeature::Ia32 then tell whether this host can.
/// @throws None.
[[nodiscard]] bool builds_ia32_systems();

/// @brief Runs the selected checks.
/// @param options Selection and environment.
/// @return One result per check, grouped by feature.
/// @throws None.
[[nodiscard]] std::vector<HostCheckResult> run_host_checks(const HostCheckOptions &options);

/// @brief Tells whether no check failed.
/// @param results Check results.
/// @return True when every result is Ok or Warning.
/// @throws None.
[[nodiscard]] bool host_checks_passed(const std::vector<HostCheckResult> &results);

/// @brief Formats results as a readable report.
/// @param results Check results.
/// @return Multi-line report ending with a summary line.
/// @throws None.
[[nodiscard]] std::string format_host_checks(const std::vector<HostCheckResult> &results);
} // namespace alfs::runner
