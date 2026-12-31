/// @file test_plan_golden.cpp
/// @brief Plans the miniature books of tests/golden with `alfs-builder plan` and compares each
///        plan with its golden file in tests/golden/expected.
///
/// @details A parser or resolver change that changes a plan fails here with the changed lines.
/// When the change is intended, `ALFS_UPDATE_GOLDEN=1` rewrites the golden files, and the
/// review of their diff shows what the change does to the plans.

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SafeFile.hpp"
#include "alfs/core/Subprocess.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
namespace fs = std::filesystem;
using alfs::test::require;

/// @brief Manifest values that differ between runs and checkouts: the digests of the
///        configuration, its custom packages, and the rule files, and the Git revision of
///        alfs-builder.
constexpr std::array<std::string_view, 5> kVolatileKeys{"config_hash", "custom_hash", "distro_hash",
                                                        "rules_hash", "tool_version"};

/// @brief Lines of context printed around a difference.
constexpr std::size_t kContextLines = 3;

/// @brief Most changed lines printed per side of a difference.
constexpr std::size_t kMaxChangedLines = 200;

/// @brief A path of the run and the placeholder that stands for it in the golden files.
struct PathPlaceholder
{
    std::string path;        ///< Absolute path as the plan may spell it.
    std::string placeholder; ///< Stable text written in its place.
};

/// @brief Returns the directory of the fixture books, the case configurations, and the golden
///        files.
/// @return `tests/golden` of the source tree.
fs::path golden_dir()
{
    return fs::path(ALFS_SOURCE_DIR) / "tests" / "golden";
}

/// @brief Tells whether `ALFS_UPDATE_GOLDEN` asks to rewrite the golden files.
/// @return True when the variable is set to anything but empty or `0`.
bool update_requested()
{
    const char *value = std::getenv("ALFS_UPDATE_GOLDEN");
    return value != nullptr && *value != '\0' && std::string_view(value) != "0";
}

/// @brief Replaces every occurrence of a text.
/// @param text Text to change.
/// @param from Text to replace; must not be empty.
/// @param to Replacement.
/// @return @p text with every @p from replaced by @p to.
std::string replace_all(std::string text, std::string_view from, std::string_view to)
{
    for (std::size_t position = text.find(from); position != std::string::npos;
         position = text.find(from, position + to.size()))
    {
        text.replace(position, from.size(), to);
    }
    return text;
}

/// @brief Lists the run's paths with their placeholders, longest path first.
/// @param work Temporary directory of the run (the fixture copy and the plan are inside).
/// @return Each path as given and canonical, the work directory as `@WORK@` and the source
///         tree as `@SOURCE@`.
std::vector<PathPlaceholder> path_placeholders(const fs::path &work)
{
    std::vector<PathPlaceholder> paths;
    for (const auto &[path, placeholder] :
         {std::pair{work, "@WORK@"}, std::pair{fs::path(ALFS_SOURCE_DIR), "@SOURCE@"}})
    {
        paths.push_back({.path = path.string(), .placeholder = placeholder});
        paths.push_back({.path = fs::weakly_canonical(path).string(), .placeholder = placeholder});
    }
    std::ranges::sort(paths, [](const PathPlaceholder &left, const PathPlaceholder &right)
                      { return left.path.size() > right.path.size(); });
    return paths;
}

/// @brief Replaces the run's paths in a text by their placeholders.
/// @param text Text from the plan or from the program's output.
/// @param paths The run's paths, longest first (path_placeholders()).
/// @return @p text without the run's paths.
std::string replace_paths(std::string text, const std::vector<PathPlaceholder> &paths)
{
    for (const PathPlaceholder &path : paths)
    {
        text = replace_all(std::move(text), path.path, path.placeholder);
    }
    return text;
}

/// @brief Splits a text into its lines.
/// @param text Text to split.
/// @return The lines without their newlines; a text ending in a newline ends with an empty line.
std::vector<std::string> split_lines(std::string_view text)
{
    std::vector<std::string> lines;
    while (true)
    {
        const std::size_t newline = text.find('\n');
        lines.emplace_back(text.substr(0, newline));
        if (newline == std::string_view::npos)
        {
            return lines;
        }
        text.remove_prefix(newline + 1);
    }
}

/// @brief Normalizes a plan value for the golden files.
/// @param value Value from a plan file.
/// @param paths The run's paths with their placeholders.
/// @return @p value with the run's paths replaced and every multi-line string turned into the
///         array of its lines, so a changed command line shows as one changed line.
nlohmann::json normalized(const nlohmann::json &value, const std::vector<PathPlaceholder> &paths)
{
    if (value.is_string())
    {
        // Not const: `return text;` then moves the string into the JSON value.
        std::string text = replace_paths(value.get<std::string>(), paths);
        if (text.find('\n') == std::string::npos)
        {
            return text;
        }
        return split_lines(text);
    }
    if (value.is_array())
    {
        nlohmann::json items = nlohmann::json::array();
        for (const nlohmann::json &item : value)
        {
            items.push_back(normalized(item, paths));
        }
        return items;
    }
    if (value.is_object())
    {
        nlohmann::json members = nlohmann::json::object();
        for (const auto &[key, member] : value.items())
        {
            members[key] = normalized(member, paths);
        }
        return members;
    }
    return value;
}

/// @brief Reads a JSON file.
/// @param path File to read.
/// @return The parsed document.
/// @throws std::runtime_error If the file cannot be read.
/// @throws nlohmann::json::parse_error If it is no JSON.
nlohmann::json read_json(const fs::path &path)
{
    std::ifstream input(path);
    require(static_cast<bool>(input), "can read " + path.string());
    return nlohmann::json::parse(input);
}

/// @brief Computes the hash `build` records for a node, without the build's optimization flags.
/// @param plan The loaded plan.
/// @param node_id Node to hash.
/// @return The node's SHA-256 hash, as `--resume` compares it.
/// @throws std::out_of_range If the plan has no such node.
std::string node_hash(const alfs::core::BuildPlan &plan, const std::string &node_id)
{
    const alfs::core::PackageNode &node = plan.nodes.at(node_id);
    const std::string &preamble =
        node.env_preamble.empty() ? plan.host_cross_env_script : node.env_preamble;
    return node.compute_node_hash(node.context == alfs::core::ExecContext::HostCrossUser
                                      ? std::string_view(preamble)
                                      : std::string_view());
}

/// @brief Sorts the lines `plan` printed into its warnings and the rest.
/// @param output The program's standard output and error.
/// @param paths The run's paths with their placeholders.
/// @return `warnings` (the `[WARN]` lines of standard error) and `summary` (the other lines),
///         each in the order printed, so the interleaving of the two streams does not matter.
nlohmann::json printed_lines(const std::string &output, const std::vector<PathPlaceholder> &paths)
{
    nlohmann::json warnings = nlohmann::json::array();
    nlohmann::json summary = nlohmann::json::array();
    std::istringstream input(output);
    for (std::string line; std::getline(input, line);)
    {
        (line.starts_with("[WARN]") ? warnings : summary).push_back(replace_paths(line, paths));
    }
    return {{"summary", summary}, {"warnings", warnings}};
}

/// @brief Renders a written plan as the golden file text of one case.
/// @param case_name Name of the case.
/// @param plan_dir Plan directory `plan` wrote.
/// @param output The program's standard output and error.
/// @param paths The run's paths with their placeholders.
/// @return The manifest (its volatile values replaced), every node file with the node's hash,
///         and the printed lines, as indented JSON.
/// @throws std::runtime_error If the plan cannot be read or loaded.
std::string render_plan(std::string_view case_name, const fs::path &plan_dir,
                        const std::string &output, const std::vector<PathPlaceholder> &paths)
{
    nlohmann::json manifest = read_json(plan_dir / "manifest.json");
    for (const std::string_view key : kVolatileKeys)
    {
        const std::string name(key);
        if (manifest.contains(name))
        {
            manifest[name] = "<varies>";
        }
    }
    const alfs::core::BuildPlan plan = alfs::core::load_build_plan(plan_dir);
    std::vector<fs::path> node_files;
    for (const fs::directory_entry &entry : fs::directory_iterator(plan_dir / "nodes"))
    {
        node_files.push_back(entry.path());
    }
    std::ranges::sort(node_files);
    nlohmann::json nodes = nlohmann::json::array();
    for (const fs::path &file : node_files)
    {
        const nlohmann::json node = read_json(file);
        nodes.push_back({{"file", file.filename().string()},
                         {"hash", node_hash(plan, node.at("node_id").get<std::string>())},
                         {"node", normalized(node, paths)}});
    }
    const nlohmann::json document = {{"case", std::string(case_name)},
                                     {"manifest", normalized(manifest, paths)},
                                     {"nodes", nodes},
                                     {"output", printed_lines(output, paths)}};
    return document.dump(2) + '\n';
}

/// @brief Prints the changed lines of one side of a difference.
/// @param marker `-` for the golden file, `+` for the new rendering.
/// @param lines Lines of that side.
/// @param begin First changed line.
/// @param end One past the last changed line.
void print_changed_lines(char marker, const std::vector<std::string> &lines, std::size_t begin,
                         std::size_t end)
{
    for (std::size_t index = begin; index < end && index < begin + kMaxChangedLines; ++index)
    {
        std::cout << marker << ' ' << lines[index] << '\n';
    }
    if (end > begin + kMaxChangedLines)
    {
        std::cout << marker << " ... " << end - begin - kMaxChangedLines << " more lines\n";
    }
}

/// @brief Prints where a rendering differs from its golden file.
/// @details Prints the range from the first to the last changed line, with context: enough to
/// see a change here, while `git diff` after `ALFS_UPDATE_GOLDEN=1` shows each change apart.
/// @param expected Text of the golden file.
/// @param actual The new rendering.
void print_difference(const std::string &expected, const std::string &actual)
{
    const std::vector<std::string> old_lines = split_lines(expected);
    const std::vector<std::string> new_lines = split_lines(actual);
    std::size_t prefix = 0;
    while (prefix < old_lines.size() && prefix < new_lines.size() &&
           old_lines[prefix] == new_lines[prefix])
    {
        ++prefix;
    }
    std::size_t suffix = 0;
    while (suffix < old_lines.size() - prefix && suffix < new_lines.size() - prefix &&
           old_lines[old_lines.size() - 1 - suffix] == new_lines[new_lines.size() - 1 - suffix])
    {
        ++suffix;
    }
    std::cout << "@@ first difference at line " << prefix + 1 << " @@\n";
    for (std::size_t index = prefix > kContextLines ? prefix - kContextLines : 0; index < prefix;
         ++index)
    {
        std::cout << "  " << old_lines[index] << '\n';
    }
    print_changed_lines('-', old_lines, prefix, old_lines.size() - suffix);
    print_changed_lines('+', new_lines, prefix, new_lines.size() - suffix);
    const std::size_t after = new_lines.size() - suffix;
    for (std::size_t index = after; index < new_lines.size() && index < after + kContextLines;
         ++index)
    {
        std::cout << "  " << new_lines[index] << '\n';
    }
}

/// @brief Compares a case's rendering with its golden file, or rewrites the file when
///        `ALFS_UPDATE_GOLDEN` asks for it.
/// @details Without a golden file the whole rendering is printed between `BEGIN` and `END`
/// lines, so a first golden file can also come from a CI log.
/// @param case_name Name of the case: the golden file is `tests/golden/expected/<name>.json`.
/// @param actual The new rendering.
/// @throws std::runtime_error If the rendering differs or the golden file is missing.
void check_golden(std::string_view case_name, const std::string &actual)
{
    const fs::path golden = golden_dir() / "expected" / (std::string(case_name) + ".json");
    if (update_requested())
    {
        fs::create_directories(golden.parent_path());
        alfs::core::write_file_atomically(golden, actual);
        std::cout << "[UPDATED] " << golden.string() << '\n';
        return;
    }
    std::ifstream input(golden);
    if (!input)
    {
        std::cout << "----- BEGIN " << golden.filename().string() << " (" << actual.size()
                  << " bytes) -----\n"
                  << actual << "----- END " << golden.filename().string() << " -----\n";
        require(false, "no golden file " + golden.string() + "; ALFS_UPDATE_GOLDEN=1 writes it");
    }
    const std::string expected{std::istreambuf_iterator<char>(input),
                               std::istreambuf_iterator<char>()};
    if (expected == actual)
    {
        return;
    }
    print_difference(expected, actual);
    require(false, "the plan of case '" + std::string(case_name) + "' differs from " +
                       golden.string() +
                       "; if the change is intended, rewrite the golden files with "
                       "ALFS_UPDATE_GOLDEN=1 and review their diff");
}

/// @brief Plans one case in a copy of tests/golden and checks the plan against its golden file.
/// @param case_name Name of the case and of its golden file.
/// @param config The case's configuration file in tests/golden.
/// @throws std::runtime_error If `plan` fails or its plan differs from the golden file.
void check_case(std::string_view case_name, std::string_view config)
{
    const alfs::test::TempDir work("plan-golden");
    const fs::path fixture = work.path() / "fixture";
    fs::copy(golden_dir(), fixture, fs::copy_options::recursive);
    const fs::path plan_dir = work.path() / "plan";

    alfs::core::SubprocessRequest request;
    request.argv = {
        ALFS_BUILDER_PATH, "plan",
        "--config",        std::string(config),
        "--rules",         (fs::path(ALFS_SOURCE_DIR) / "rules" / "cycle_breakers.toml").string(),
        "--out",           plan_dir.string()};
    request.working_directory = fixture;
    request.timeout = std::chrono::minutes(2);
    const alfs::core::SubprocessResult result = alfs::core::run_subprocess(request);
    require(result.exit_code == 0, "alfs-builder plan --config " + std::string(config) +
                                       " succeeds (exit " + std::to_string(result.exit_code) +
                                       "): " + result.start_error + result.output);

    check_golden(case_name,
                 render_plan(case_name, plan_dir, result.output, path_placeholders(work.path())));
}

/// @brief The LFS book alone, with SysV init: the base system, its host and chroot setup.
void test_lfs()
{
    check_case("lfs", "lfs.toml");
}

/// @brief The LFS and BLFS books with systemd: dependencies, a cycle broken by
///        rules/cycle_breakers.toml, a grouped page, kernel options, placeholders, a BLFS
///        overlay page, and the kernel of alfs-versions.lock.
void test_blfs_lfs()
{
    check_case("blfs-lfs", "blfs-lfs.toml");
}

} // namespace

/// @brief Runs the plan golden tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("lfs", test_lfs);
    cases.run("blfs_lfs", test_blfs_lfs);
    return cases.finish();
}
