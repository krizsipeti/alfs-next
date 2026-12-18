#include "alfs/parser/BookRefs.hpp"

#include "alfs/core/Config.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <initializer_list>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ; // NOLINT(readability-redundant-declaration): not declared by every libc.

namespace alfs::parser
{
namespace
{
/// @brief Exit status and captured output of one Git command.
struct GitResult
{
    int status = -1;
    std::string output;
};

/// @brief Builds the environment of a Git child: the parent's, without terminal prompts.
/// @return `NAME=value` strings.
/// @throws None.
std::vector<std::string> git_environment()
{
    std::vector<std::string> variables;
    for (char **entry = environ; entry != nullptr && *entry != nullptr; ++entry)
    {
        const std::string_view variable(*entry);
        if (!variable.starts_with("GIT_TERMINAL_PROMPT="))
        {
            variables.emplace_back(variable);
        }
    }
    variables.emplace_back("GIT_TERMINAL_PROMPT=0");
    return variables;
}

/// @brief Turns strings into the null-terminated pointer array `posix_spawn` takes.
/// @param strings Strings that outlive the array.
/// @return Pointers ending with nullptr.
/// @throws None.
std::vector<char *> pointer_array(std::vector<std::string> &strings)
{
    std::vector<char *> pointers;
    pointers.reserve(strings.size() + 1);
    for (std::string &value : strings)
    {
        pointers.push_back(value.data());
    }
    pointers.push_back(nullptr);
    return pointers;
}

/// @brief Reads a pipe to its end, then waits for the child.
/// @param fd Read end of the pipe; closed here.
/// @param pid Child process.
/// @return Exit status and output.
/// @throws std::runtime_error If waiting fails.
GitResult collect_child(int fd, pid_t pid)
{
    GitResult result;
    std::array<char, 4096> buffer{};
    ssize_t count = 0;
    while ((count = read(fd, buffer.data(), buffer.size())) != 0)
    {
        if (count < 0 && errno == EINTR)
        {
            continue;
        }
        if (count < 0)
        {
            break;
        }
        result.output.append(buffer.data(), static_cast<std::size_t>(count));
    }
    close(fd);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
    {
        if (errno != EINTR)
        {
            throw std::runtime_error("Unable to wait for git.");
        }
    }
    result.status = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
    return result;
}

/// @brief Runs `git -C <dir> <args>` in its own session, with no terminal and no prompts.
///
/// @details posix_spawn keeps this safe from the configurator's fetch thread.
///
/// @param dir Checkout directory.
/// @param args Git arguments after `-C <dir>`.
/// @param keep_errors Whether standard error joins the captured output.
/// @return Exit status and standard output.
/// @throws std::runtime_error If Git cannot be started.
GitResult run_git(const std::filesystem::path &dir, const std::vector<std::string> &args,
                  bool keep_errors = false)
{
    std::vector<std::string> arguments = {"git", "-C", dir.string()};
    arguments.insert(arguments.end(), args.begin(), args.end());
    std::vector<std::string> environment = git_environment();
    std::vector<char *> argv = pointer_array(arguments);
    std::vector<char *> envp = pointer_array(environment);
    std::array<int, 2> fds = {-1, -1};
    if (pipe2(fds.data(), O_CLOEXEC) != 0)
    {
        throw std::runtime_error("Unable to create a pipe for git.");
    }
    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attributes{};
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    if (keep_errors)
    {
        posix_spawn_file_actions_adddup2(&actions, fds[1], STDERR_FILENO);
    }
    else
    {
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSID);
    pid_t pid = -1;
    const int error = posix_spawnp(&pid, "git", &actions, &attributes, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    close(fds[1]);
    if (error != 0)
    {
        close(fds[0]);
        throw std::runtime_error("Unable to start git.");
    }
    return collect_child(fds[0], pid);
}

/// @brief Runs `git -C <dir> <args>` for arguments written at the call site.
///
/// @details Takes the arguments as views, so a call with string literals
/// builds no temporary `std::vector<std::string>`: destroying one, inlined
/// into the caller, made GCC 15 report a false `-Wfree-nonheap-object`.
/// @param dir Checkout directory.
/// @param args Git arguments after `-C <dir>`.
/// @param keep_errors Whether standard error joins the captured output.
/// @return Exit status and standard output.
/// @throws std::runtime_error If Git cannot be started.
GitResult run_git(const std::filesystem::path &dir, std::initializer_list<std::string_view> args,
                  bool keep_errors = false)
{
    const std::vector<std::string> arguments(args.begin(), args.end());
    return run_git(dir, arguments, keep_errors);
}

/// @brief Splits text at a separator character.
/// @param text Text.
/// @param separator Separator.
/// @return Fields, empty ones included.
/// @throws None.
std::vector<std::string> split(std::string_view text, char separator)
{
    std::vector<std::string> fields;
    std::size_t start = 0;
    while (true)
    {
        const std::size_t end = text.find(separator, start);
        fields.emplace_back(text.substr(start, end - start));
        if (end == std::string_view::npos)
        {
            return fields;
        }
        start = end + 1;
    }
}

/// @brief Splits Git output into its lines, without empty ones.
/// @param output Output.
/// @return Lines.
/// @throws None.
std::vector<std::string> output_lines(std::string_view output)
{
    std::vector<std::string> lines = split(output, '\n');
    std::erase_if(lines, [](const std::string &line) { return line.empty(); });
    return lines;
}

/// @brief Resolves a name Git may see to a full commit hash.
/// @param dir Checkout directory.
/// @param name Ref name already checked by the caller.
/// @return Hash, or an empty string when the name is unknown.
/// @throws std::runtime_error If Git cannot be started.
std::string commit_hash(const std::filesystem::path &dir, const std::string &name)
{
    const GitResult result = run_git(dir, {"rev-parse", "--verify", "--quiet", name + "^{commit}"});
    const std::vector<std::string> lines = output_lines(result.output);
    return result.status == 0 && !lines.empty() ? lines.front() : std::string();
}

/// @brief Format of `git log` lines read by commit_from_line(); fields split by 0x1f.
constexpr std::string_view kLogFormat = "--format=%H%x1f%cs%x1f%s";

/// @brief Parses a `kLogFormat` line.
/// @param line Line.
/// @return The commit named by its short hash, or nothing for a malformed line.
/// @throws None.
std::optional<RevisionRef> commit_from_line(std::string_view line)
{
    const std::vector<std::string> fields = split(line, '\x1f');
    if (fields.size() < 3 || fields[0].empty())
    {
        return std::nullopt;
    }
    return RevisionRef{
        .name = fields[0].substr(0, 7), .hash = fields[0], .date = fields[1], .subject = fields[2]};
}

/// @brief Reads one commit by its full hash.
/// @param dir Checkout directory.
/// @param hash Full hash from Git.
/// @return The commit, or nothing when Git fails.
/// @throws std::runtime_error If Git cannot be started.
std::optional<RevisionRef> read_commit(const std::filesystem::path &dir, const std::string &hash)
{
    const GitResult result = run_git(dir, {"log", "-1", std::string(kLogFormat), hash, "--"});
    const std::vector<std::string> lines = output_lines(result.output);
    if (result.status != 0 || lines.empty())
    {
        return std::nullopt;
    }
    return commit_from_line(lines.front());
}

/// @brief Lower-cases ASCII letters.
/// @param text Text.
/// @return Lower-case copy.
/// @throws None.
std::string lower(std::string_view text)
{
    std::string result(text);
    std::ranges::transform(result, result.begin(), [](unsigned char character)
                           { return static_cast<char>(std::tolower(character)); });
    return result;
}
} // namespace

bool has_book_checkout(const std::filesystem::path &dir)
{
    std::error_code error;
    return !dir.empty() && std::filesystem::exists(dir / ".git", error);
}

std::optional<RevisionRef> read_head_commit(const std::filesystem::path &dir)
{
    if (!has_book_checkout(dir))
    {
        return std::nullopt;
    }
    const std::string hash = commit_hash(dir, "HEAD");
    return hash.empty() ? std::nullopt : read_commit(dir, hash);
}

std::vector<RevisionRef> list_branches(const std::filesystem::path &dir)
{
    if (!has_book_checkout(dir))
    {
        return {};
    }
    const GitResult result =
        run_git(dir, {"for-each-ref", "--sort=-committerdate",
                      "--format=%(refname)%1f%(objectname)%1f%(committerdate:short)%1f%(subject)",
                      "refs/heads", "refs/remotes/origin"});
    std::vector<RevisionRef> branches;
    std::set<std::string> seen;
    for (const std::string &line : output_lines(result.output))
    {
        const std::vector<std::string> fields = split(line, '\x1f');
        if (fields.size() < 4)
        {
            continue;
        }
        std::string name = fields[0];
        for (const std::string_view prefix : {"refs/heads/", "refs/remotes/origin/"})
        {
            if (name.starts_with(prefix))
            {
                name.erase(0, prefix.size());
            }
        }
        if (name != "HEAD" && seen.insert(name).second)
        {
            branches.push_back(
                {.name = name, .hash = fields[1], .date = fields[2], .subject = fields[3]});
        }
    }
    return branches;
}

std::vector<RevisionRef> list_tags(const std::filesystem::path &dir)
{
    if (!has_book_checkout(dir))
    {
        return {};
    }
    // Annotated tags point to a tag object; %(*...) reads the commit behind it.
    const GitResult result = run_git(
        dir, {"for-each-ref", "--sort=-creatordate",
              "--format=%(refname:strip=2)%1f%(objecttype)%1f%(objectname)%1f%(*objecttype)%1f"
              "%(*objectname)%1f%(creatordate:short)%1f%(subject)%1f%(*subject)",
              "refs/tags"});
    std::vector<RevisionRef> tags;
    for (const std::string &line : output_lines(result.output))
    {
        const std::vector<std::string> fields = split(line, '\x1f');
        if (fields.size() < 8)
        {
            continue;
        }
        const bool annotated = fields[1] == "tag";
        if ((annotated ? fields[3] : fields[1]) != "commit")
        {
            continue;
        }
        tags.push_back({.name = fields[0],
                        .hash = annotated ? fields[4] : fields[2],
                        .date = fields[5],
                        .subject = annotated ? fields[7] : fields[6]});
    }
    return tags;
}

std::vector<RevisionRef> list_commits(const std::filesystem::path &dir, std::string_view branch,
                                      std::size_t count)
{
    if (!has_book_checkout(dir) || count == 0)
    {
        return {};
    }
    std::vector<std::string> tips;
    if (!branch.empty() && core::is_valid_book_revision(branch))
    {
        tips.push_back("refs/remotes/origin/" + std::string(branch));
        tips.push_back("refs/heads/" + std::string(branch));
    }
    tips.insert(tips.end(), {"refs/remotes/origin/HEAD", "HEAD"});
    std::string tip;
    for (const std::string &candidate : tips)
    {
        if (tip = commit_hash(dir, candidate); !tip.empty())
        {
            break;
        }
    }
    if (tip.empty())
    {
        return {};
    }
    const GitResult result =
        run_git(dir, {"log", "-n", std::to_string(count), std::string(kLogFormat), tip, "--"});
    std::vector<RevisionRef> commits;
    for (const std::string &line : output_lines(result.output))
    {
        if (std::optional<RevisionRef> commit = commit_from_line(line))
        {
            commits.push_back(std::move(*commit));
        }
    }
    return commits;
}

std::optional<RevisionRef> resolve_book_revision(const std::filesystem::path &dir,
                                                 std::string_view value)
{
    // The check keeps option-like names away from Git.
    if (value.empty() || !core::is_valid_book_revision(value) || !has_book_checkout(dir))
    {
        return std::nullopt;
    }
    for (const std::string &candidate :
         {"refs/remotes/origin/" + std::string(value), std::string(value)})
    {
        if (const std::string hash = commit_hash(dir, candidate); !hash.empty())
        {
            std::optional<RevisionRef> commit = read_commit(dir, hash);
            if (commit)
            {
                commit->name = std::string(value);
            }
            return commit;
        }
    }
    return std::nullopt;
}

void fetch_book_refs(const std::filesystem::path &dir)
{
    if (!has_book_checkout(dir))
    {
        throw std::runtime_error("No checkout in " + dir.string() + "; run 'alfs-builder fetch'.");
    }
    // A stalled connection gives up after 30 seconds below 1 KiB/s.
    std::vector<std::string> args = {
        "-c",    "http.lowSpeedLimit=1024", "-c", "http.lowSpeedTime=30", "fetch", "--quiet",
        "--tags"};
    const GitResult shallow = run_git(dir, {"rev-parse", "--is-shallow-repository"});
    if (shallow.output.starts_with("true"))
    {
        args.push_back("--depth=" + std::to_string(kRevisionPageSize));
    }
    args.insert(args.end(), {"origin", "+refs/heads/*:refs/remotes/origin/*"});
    const GitResult result = run_git(dir, args, true);
    if (result.status != 0)
    {
        const std::vector<std::string> lines = output_lines(result.output);
        throw std::runtime_error("Fetching " + dir.string() + " failed" +
                                 (lines.empty() ? std::string(".") : ": " + lines.back()));
    }
}

std::vector<RevisionRef> filter_revision_refs(const std::vector<RevisionRef> &refs,
                                              std::string_view query)
{
    const std::string needle = lower(query);
    if (needle.empty())
    {
        return refs;
    }
    std::vector<RevisionRef> matches;
    for (const RevisionRef &ref : refs)
    {
        if (lower(ref.name).find(needle) != std::string::npos ||
            lower(ref.hash).starts_with(needle) ||
            lower(ref.subject).find(needle) != std::string::npos)
        {
            matches.push_back(ref);
        }
    }
    return matches;
}

std::string describe_revision(const RevisionRef &ref)
{
    std::string text = ref.hash.substr(0, 7) + " (" + ref.date + ")";
    if (!ref.subject.empty())
    {
        text += " " + ref.subject;
    }
    return text;
}

std::string describe_pin_status(const std::filesystem::path &dir, std::string_view value)
{
    if (value.empty())
    {
        return {};
    }
    if (!has_book_checkout(dir))
    {
        return "⚠ not fetched, run fetch";
    }
    const std::optional<RevisionRef> pinned = resolve_book_revision(dir, value);
    if (!pinned)
    {
        return "⚠ not in the local checkout, run fetch";
    }
    std::string text = "→ " + pinned->hash.substr(0, 7) + " (" + pinned->date + ")";
    if (commit_hash(dir, "HEAD") != pinned->hash)
    {
        text += "  ⚠ checkout differs, run fetch";
    }
    return text;
}

bool is_release_name(std::string_view name, std::string_view prefix)
{
    if (!name.starts_with(prefix))
    {
        return false;
    }
    const std::vector<std::string> parts = split(name.substr(prefix.size()), '.');
    return parts.size() >= 2 &&
           std::ranges::all_of(parts,
                               [](const std::string &part)
                               {
                                   return !part.empty() &&
                                          std::ranges::all_of(part, [](unsigned char character)
                                                              { return std::isdigit(character); });
                               });
}
} // namespace alfs::parser
