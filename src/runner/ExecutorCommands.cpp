#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/OptionalFlagRules.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/ShellText.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/runner/Executor.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <ranges>
#include <regex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ExecutorDetail.hpp"

namespace alfs::runner
{

namespace
{
/// @brief Finds the end of one simple shell command, honoring continuations.
///
/// @param command Shell command block.
/// @param start Offset of the command word.
/// @return Offset of the next unquoted newline, `;`, `|`, or `&&`, or the length.
/// @throws None.
std::size_t find_simple_command_end(std::string_view command, std::size_t start)
{
    bool single_quoted = false;
    bool double_quoted = false;
    for (std::size_t index = start; index < command.size(); ++index)
    {
        const char character = command[index];
        if (character == '\\' && !single_quoted)
        {
            ++index;
            if (index < command.size() && command[index] == '\r' && index + 1 < command.size() &&
                command[index + 1] == '\n')
                ++index;
            continue;
        }
        if (character == '\'' && !double_quoted)
        {
            single_quoted = !single_quoted;
            continue;
        }
        if (character == '"' && !single_quoted)
        {
            double_quoted = !double_quoted;
            continue;
        }
        if (!single_quoted && !double_quoted &&
            (character == '\n' || character == ';' || character == '|' ||
             (character == '&' && index + 1 < command.size() && command[index + 1] == '&')))
            return index;
    }
    return command.size();
}

/// @brief Replaces network downloads in a grouped "Downloading" step.
///
/// @details Grouped BLFS/GLFS pages (Xorg libraries, applications,
/// fonts, KDE Frameworks, ...) download their tarballs with `wget`
/// into a subdirectory such as `/sources/lib`. Build steps run without
/// network access and the executor has already verified every
/// artifact into the sources directory, so the download command is
/// replaced by one that links (or copies) the verified files into that
/// subdirectory. Commands without `wget`/`curl` are returned unchanged.
///
/// @param command Original download-step command.
/// @param node Package whose verified artifacts should be staged.
/// @return Offline-safe command text.
/// @throws None.
std::string stage_grouped_downloads_offline(const std::string &command,
                                            const core::PackageNode &node)
{
    static const std::regex network_tool(R"((^|[\s|;&(])(wget|curl)\s)");
    if (!std::regex_search(command, network_tool))
        return command;

    static const std::regex directory_pattern(
        R"(mkdir(?:\s+-[[:alpha:]]+)*\s+([[:alnum:]_.-]+)\s*&&\s*cd\s+\1\b)");
    std::smatch match;
    std::string directory;
    if (std::regex_search(command, match, directory_pattern))
        directory = match[1].str();

    std::vector<std::string> filenames;
    for (const core::SourceArtifact &artifact : node.artifacts)
    {
        if (!artifact.filename.empty() &&
            std::find(filenames.begin(), filenames.end(), artifact.filename) == filenames.end())
            filenames.push_back(artifact.filename);
    }

    std::string staged = "# [alfs] Offline build: sources were verified by the executor; "
                         "the book's download command is replaced.\n";
    if (directory.empty() || filenames.empty())
        return staged + ":";

    staged += "mkdir -p " + detail::shell_quote(directory) + " &&\ncd " +
              detail::shell_quote(directory) + " &&\nfor _alfs_src in";
    for (const std::string &filename : filenames)
        staged += " " + detail::shell_quote(filename);
    staged += "; do\n"
              "  [ -e \"$_alfs_src\" ] || ln \"../$_alfs_src\" \"$_alfs_src\" 2>/dev/null ||"
              " cp \"../$_alfs_src\" \"$_alfs_src\" || exit 1\n"
              "done";
    return staged;
}

/// @brief EXIT trap that saves a step's exported variables and functions.
///
/// @details Exported shell functions (e.g. the Xorg pages' `as_root`) must
/// survive into later resume units as well, so `declare -fx` is appended.
constexpr std::string_view kEnvStateTrap =
    "trap '_alfs_rc=$?; export -p | while IFS= read -r _alfs_line; do "
    "case \"$_alfs_line\" in "
    "\"declare -\"*BASHOPTS=*|\"declare -\"*EUID=*|\"declare -\"*PPID=*|"
    "\"declare -\"*SHELLOPTS=*|\"declare -\"*UID=*|"
    "\"declare -\"*\" PWD=\"*|\"declare -\"*\" OLDPWD=\"*|\"declare -\"*\" SHLVL=\"*|"
    "\"export BASHOPTS=\"*|\"export EUID=\"*|\"export PPID=\"*|"
    "\"export SHELLOPTS=\"*|\"export UID=\"*) ;; "
    "*) printf \"%s\\n\" \"$_alfs_line\" ;; "
    "esac; done > \"$_alfs_env_state\"; "
    "declare -fx >> \"$_alfs_env_state\" 2>/dev/null; "
    "exit \"$_alfs_rc\"' EXIT\n";

/// @brief Tells whether `command[pos, pos + length)` is a whole shell word.
///
/// @param command Shell command text.
/// @param pos Start of the candidate word.
/// @param length Length of the candidate word.
/// @return True when shell separators (or the string ends) surround the word.
/// @throws None.
bool is_command_word(const std::string &command, std::size_t pos, std::size_t length)
{
    const bool left_boundary =
        pos == 0 || std::string(" \t\r\n;&|(").find(command[pos - 1]) != std::string::npos;
    const std::size_t word_end = pos + length;
    const bool right_boundary =
        word_end == command.size() ||
        std::string(" \t\r\n;&|)").find(command[word_end]) != std::string::npos;
    return left_boundary && right_boundary;
}

/// @brief Finds a command word in shell code, not in comments, quotes, or here-documents.
/// @param command Shell command text.
/// @param kinds classify_shell_text() of @p command.
/// @param word Command word (`meson setup`, `cmake`).
/// @return Offsets of every occurrence in command position, in order.
/// @throws std::bad_alloc If the result cannot be stored.
std::vector<std::size_t> command_word_positions(const std::string &command,
                                                const std::vector<core::ShellTextKind> &kinds,
                                                std::string_view word)
{
    std::vector<std::size_t> positions;
    for (std::size_t pos = command.find(word); pos != std::string::npos;
         pos = command.find(word, pos + word.size()))
    {
        if (is_command_word(command, pos, word.size()) &&
            core::is_command_position(command, kinds, pos))
        {
            positions.push_back(pos);
        }
    }
    return positions;
}

/// @brief Adds `--wrap-mode=nodownload` to every `meson setup` without a wrap mode.
/// @details Only real commands are changed: text in comments, quotes, and
/// here-document bodies stays as written.
/// @param command Shell command text.
/// @return Command that never lets meson download subprojects.
/// @throws None.
std::string disable_meson_downloads(std::string command)
{
    const std::vector<core::ShellTextKind> kinds = core::classify_shell_text(command);
    const std::vector<std::size_t> positions = command_word_positions(command, kinds, "meson setup");
    // From the end, so earlier offsets stay valid.
    for (const std::size_t pos : std::views::reverse(positions))
    {
        const std::size_t limit = find_simple_command_end(command, pos);
        const std::string meson_segment = command.substr(pos, limit - pos);
        if (meson_segment.find("--wrap-mode") == std::string::npos &&
            meson_segment.find("wrap_mode=") == std::string::npos)
        {
            command.insert(pos + 11, " --wrap-mode=nodownload");
        }
    }
    return command;
}

/// @brief Adds `-DFETCHCONTENT_FULLY_DISCONNECTED=ON` to every configuring `cmake` call.
/// @details Whether a call configures is decided by `core::is_cmake_configure_call`, the
/// same rule the optional-flag rules use (so `cmake --preset NAME` gets the flag too).
/// Comments, quotes, here-document bodies, and words that are not run as a
/// command (`which cmake`) stay as written.
/// @param command Shell command text.
/// @return Command that never lets CMake's FetchContent download.
/// @throws None.
std::string disable_cmake_downloads(std::string command)
{
    const std::vector<core::ShellTextKind> kinds = core::classify_shell_text(command);
    const std::vector<std::size_t> positions = command_word_positions(command, kinds, "cmake");
    for (const std::size_t pos : std::views::reverse(positions))
    {
        const std::size_t limit = find_simple_command_end(command, pos);
        const std::string segment = command.substr(pos, limit - pos);
        if (segment.find("-DFETCHCONTENT_FULLY_DISCONNECTED") == std::string::npos &&
            core::is_cmake_configure_call(command, pos + 5))
        {
            command.insert(pos + 5, " -DFETCHCONTENT_FULLY_DISCONNECTED=ON");
        }
    }
    return command;
}

/// @brief Tells whether a command segment sets meson option @p name itself.
/// @param segment One `meson setup` call.
/// @param name Option name.
/// @return True for `-D<name>=` and `-D <name>=`.
/// @throws None.
bool sets_meson_option(std::string_view segment, std::string_view name)
{
    const std::string assignment = std::string(name) + "=";
    for (std::size_t pos = segment.find(assignment); pos != std::string_view::npos;
         pos = segment.find(assignment, pos + 1))
    {
        std::size_t before = pos;
        while (before > 0 && (segment[before - 1] == ' ' || segment[before - 1] == '\t'))
            --before;
        if (before >= 2 && segment.substr(before - 2, 2) == "-D")
            return true;
    }
    return false;
}

/// @brief Applies offline-safe meson/cmake flags to a chroot build command.
///
/// @param step Build step owning the command.
/// @param node Package node containing execution context.
/// @param command Original command text.
/// @return Command with offline flags injected when applicable.
/// @throws None.
std::string apply_offline_build_wrapping(const core::BuildStep &step, const core::PackageNode &node,
                                         std::string command)
{
    if (node.needs_network || step.role != core::CommandRole::Build ||
        node.context == core::ExecContext::HostCrossUser)
    {
        return command;
    }
    return disable_cmake_downloads(disable_meson_downloads(std::move(command)));
}
} // namespace

namespace detail
{
/// @brief Tells whether a source file is an archive the build extracts itself.
/// @param filename Artifact file name.
/// @return True for tar archives (any supported compression) and zip files.
/// @throws None.
bool is_archive_filename(const std::string &filename)
{
    return filename.ends_with(".tar.xz") || filename.ends_with(".tar.gz") ||
           filename.ends_with(".tar.bz2") || filename.ends_with(".tar.zst") ||
           filename.ends_with(".tar.lz") || filename.ends_with(".tgz") ||
           filename.ends_with(".txz") || filename.ends_with(".tar") || filename.ends_with(".zip");
}

/// @brief Removes the archive suffix from a source file name.
/// @param filename Artifact file name, such as `docbook-xml-4.5.zip`.
/// @return The name without its archive suffix, or @p filename unchanged.
/// @throws None.
std::string archive_stem(const std::string &filename)
{
    for (const std::string_view suffix :
         {".tar.xz", ".tar.gz", ".tar.bz2", ".tar.zst", ".tar.lz", ".tgz", ".txz", ".tar", ".zip"})
    {
        if (filename.ends_with(suffix))
            return filename.substr(0, filename.size() - suffix.size());
    }
    return filename;
}

/// @brief Quotes a string as one shell argument using single quotes.
///
/// @param value Argument text to quote.
/// @return A shell-safe single-quoted representation of the argument.
/// @throws None.
std::string shell_quote(std::string_view value)
{
    std::string quoted = "'";
    for (const char character : value)
    {
        if (character == '\'')
            quoted += "'\\''";
        else
            quoted.push_back(character);
    }
    quoted.push_back('\'');
    return quoted;
}

/// @brief Runs a package command from its extracted source tree and returns to sources.
///
/// @param command Package or setup command to execute.
/// @param source_dir Host path to the extracted source tree.
/// @param sources_dir Host path to the sources directory.
/// @param context Execution context controlling the in-sandbox paths.
/// @return A script that enters the source tree, runs the command, and returns to sources.
/// @throws None.
std::string command_in_source_tree(std::string_view command,
                                   const std::filesystem::path &source_dir,
                                   const std::filesystem::path &sources_dir,
                                   core::ExecContext context)
{
    const std::filesystem::path sandbox_sources_dir = context == core::ExecContext::HostCrossUser
                                                          ? sources_dir
                                                          : std::filesystem::path("/sources");
    const std::filesystem::path sandbox_source_dir = sandbox_sources_dir / source_dir.filename();
    return "cd -- " + detail::shell_quote(sandbox_source_dir.string()) + "\n" +
           std::string(command) + "\ncd -- " + detail::shell_quote(sandbox_sources_dir.string());
}

bool is_kernel_node(const core::PackageNode &node)
{
    return node.xml_id == "ch-bootable-kernel" || node.node_id == "ch-bootable-kernel" ||
           node.node_id.ends_with(":ch-bootable-kernel");
}

bool is_make_command(std::string_view command)
{
    const size_t first = command.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos)
        return false;
    const std::string_view trimmed = command.substr(first);
    return trimmed.starts_with("make") &&
           (trimmed.size() == 4 || std::isspace(static_cast<unsigned char>(trimmed[4])));
}

/// @brief Tells whether a context runs inside the target chroot.
/// @param context Execution context.
/// @return True for ChrootRoot and ChrootUnprivileged.
/// @throws None.
bool is_chroot_context(core::ExecContext context)
{
    return context == core::ExecContext::ChrootRoot ||
           context == core::ExecContext::ChrootUnprivileged;
}

/// @brief Returns the command as it runs: downloads staged offline, builds offline-wrapped.
///
/// @param step Build step owning the command.
/// @param node Package node owning the step.
/// @param command Original command text.
/// @return Command text to execute or display.
/// @throws std::runtime_error If a grouped download cannot be staged offline.
std::string disable_build_tests(std::string command, const std::vector<std::string> &meson_flags)
{
    std::vector<core::ShellTextKind> kinds = core::classify_shell_text(command);
    for (const std::size_t pos :
         std::views::reverse(command_word_positions(command, kinds, "meson setup")))
    {
        const std::size_t limit = find_simple_command_end(command, pos);
        const std::string_view segment = std::string_view(command).substr(pos, limit - pos);
        std::string added;
        for (const std::string &flag : meson_flags)
        {
            const std::string_view name =
                std::string_view(flag).substr(2, flag.find('=') - 2); // after "-D"
            if (!sets_meson_option(segment, name))
                added += " " + flag;
        }
        command.insert(pos + 11, added);
    }
    kinds = core::classify_shell_text(command);
    for (const std::size_t pos :
         std::views::reverse(command_word_positions(command, kinds, "cmake")))
    {
        const std::size_t limit = find_simple_command_end(command, pos);
        if (command.substr(pos, limit - pos).find("BUILD_TESTING") == std::string::npos &&
            core::is_cmake_configure_call(command, pos + 5))
            command.insert(pos + 5, " -DBUILD_TESTING=OFF");
    }
    return command;
}

std::string effective_command(const core::BuildStep &step, const core::PackageNode &node,
                              const std::string &command, const BuildTestSwitches &tests)
{
    if (step.resume_unit.starts_with("download:"))
        return stage_grouped_downloads_offline(command, node);
    std::string wrapped = apply_offline_build_wrapping(step, node, command);
    if (tests.off && step.role == core::CommandRole::Build && is_chroot_context(node.context))
        wrapped = disable_build_tests(std::move(wrapped), tests.meson_flags);
    return wrapped;
}

/// @brief Appends a command to a script on its own line.
/// @param script Script to extend.
/// @param command Command text.
/// @throws None.
void append_script(std::string &script, std::string_view command)
{
    if (!script.empty() && script.back() != '\n')
    {
        script.push_back('\n');
    }
    script.append(command);
}

namespace
{
/// @brief Turns off `errexit` in the calling shell, remembering whether it was on.
///
/// @details A subshell on the left of `||` (or in any other tested context)
/// runs with `set -e` ignored, so its commands would keep going after the
/// first failure. The failure-tolerant subshell is therefore run as a plain
/// command, with the caller's `errexit` turned off around it instead.
constexpr std::string_view kSuspendErrexit =
    "case $- in *e*) _alfs_af_errexit=1 ;; *) _alfs_af_errexit= ;; esac\n"
    "set +e\n";

/// @brief Restores the caller's `errexit` saved by @ref kSuspendErrexit.
constexpr std::string_view kRestoreErrexit = "if [ -n \"$_alfs_af_errexit\" ]; then set -e; fi\n"
                                             "unset _alfs_af_errexit";
} // namespace

/// @brief Runs a script in a `set -e` subshell whose failure is ignored.
/// @param script Step script.
/// @return Wrapped script.
/// @throws None.
std::string allow_failure_script(const std::string &script)
{
    std::string wrapped(kSuspendErrexit);
    wrapped += "( set -e\n";
    wrapped += script;
    wrapped += "\n)\n";
    wrapped += kRestoreErrexit;
    return wrapped;
}

/// @brief Wraps a failure-tolerant step for a shared shell session.
///
/// @details The step still runs in a `set -e` subshell so its first failing
/// command ends it without failing the package, but its exported variables
/// are written out on exit and sourced back into the parent session, so
/// later steps keep settings such as XORG_PREFIX.
///
/// @param script Step script.
/// @return Wrapped script.
/// @throws None.
std::string allow_failure_session_script(const std::string &script)
{
    std::string wrapped = "_alfs_af_env=$(mktemp \"${TMPDIR:-/tmp}/.alfs-af.XXXXXX\") || "
                          "_alfs_af_env=\n";
    wrapped += kSuspendErrexit;
    wrapped += "( set -e\n"
               "if [ -n \"$_alfs_af_env\" ]; then trap 'export -p | "
               "grep -v -E \"^(declare -[a-zA-Z-]* |export )"
               "(BASHOPTS|EUID|PPID|SHELLOPTS|UID)=\" > \"$_alfs_af_env\"; "
               "declare -fx >> \"$_alfs_af_env\" 2>/dev/null' EXIT; fi\n";
    wrapped += script;
    wrapped += "\n)\n";
    wrapped += kRestoreErrexit;
    wrapped += "\nif [ -n \"$_alfs_af_env\" ]; then "
               "[ -s \"$_alfs_af_env\" ] && . \"$_alfs_af_env\"; "
               "rm -f \"$_alfs_af_env\"; fi; unset _alfs_af_env";
    return wrapped;
}

/// @brief Makes a step restore the environment of earlier units and save its own.
///
/// @param script Step script, possibly starting with @ref detail::kChrootProfileSource.
/// @param env_state_source Lines that source the saved environment file.
/// @return Subshell script that loads and saves the environment.
/// @throws None.
std::string persist_step_environment(const std::string &script, const std::string &env_state_source)
{
    std::string body;
    if (script.starts_with(detail::kChrootProfileSource))
    {
        body = detail::kChrootProfileSource;
        detail::append_script(body, env_state_source);
        detail::append_script(body, kEnvStateTrap);
        std::string rest = script.substr(detail::kChrootProfileSource.size());
        if (!rest.empty() && rest.front() == '\n')
        {
            rest.erase(rest.begin());
        }
        if (!rest.empty())
        {
            detail::append_script(body, rest);
        }
    }
    else
    {
        body = env_state_source;
        detail::append_script(body, kEnvStateTrap);
        detail::append_script(body, script);
    }
    return "(\n" + body + "\n)";
}
} // namespace detail

} // namespace alfs::runner
