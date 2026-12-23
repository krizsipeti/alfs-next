#include "alfs/core/DependencyScan.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DependencyScanDetail.hpp"

namespace alfs::core
{

using namespace detail;

namespace
{
/// @brief Every dependency kind with its name.
constexpr std::array<std::pair<DependencyKind, std::string_view>, 5> kKindNames = {{
    {DependencyKind::PkgConfig, "pkg-config"},
    {DependencyKind::CMake, "cmake"},
    {DependencyKind::Library, "library"},
    {DependencyKind::Program, "program"},
    {DependencyKind::Python, "python"},
}};

/// @brief Directories of bundled code, whose build files are not read.
constexpr std::array<std::string_view, 8> kBundledDirectories = {
    "subprojects", "third_party", "thirdparty", "3rdparty", "external", "extern", "vendor", "deps"};

/// @brief Directories whose declarations only the tests, examples, or documentation need.
constexpr std::array<std::string_view, 14> kOptionalDirectories = {
    "test", "tests", "testsuite", "example",   "examples",   "doc",  "docs",
    "demo", "demos", "bench",     "benchmark", "benchmarks", "fuzz", "fuzzing"};

/// @brief Splits a path of the tree into its directory and file name.
/// @param path Path with `/` between its parts.
/// @return The directory (empty at the top) and the file name.
/// @throws None.
std::pair<std::string_view, std::string_view> split_tree_path(std::string_view path)
{
    const std::size_t slash = path.rfind('/');
    if (slash == std::string_view::npos)
        return {{}, path};
    return {path.substr(0, slash), path.substr(slash + 1)};
}

/// @brief Tells whether a list of names holds a name, compared without regard to case.
/// @param names Names in lower case.
/// @param name Name to look for.
/// @return True when the list holds it.
/// @throws std::bad_alloc If memory runs out.
template <std::size_t Size>
bool holds_name(const std::array<std::string_view, Size> &names, std::string_view name)
{
    return std::ranges::find(names, lower_text(name)) != names.end();
}

/// @brief Reads one requirement string of `pyproject.toml` (PEP 508).
/// @param requirement Requirement such as `setuptools>=61` or `tomli; python_version<"3.11"`.
/// @param file Path of `pyproject.toml` in the tree.
/// @return The declaration, or no value when the string names no distribution.
/// @throws std::bad_alloc If memory runs out.
std::optional<DeclaredDependency> python_requirement(std::string_view requirement,
                                                     std::string_view file)
{
    requirement = trim_text(requirement);
    std::size_t length = 0;
    while (length < requirement.size() &&
           (std::isalnum(static_cast<unsigned char>(requirement[length])) != 0 ||
            requirement[length] == '.' || requirement[length] == '_' || requirement[length] == '-'))
        ++length;
    if (length == 0 || std::isalnum(static_cast<unsigned char>(requirement.front())) == 0)
        return std::nullopt;
    DeclaredDependency dependency{.kind = DependencyKind::Python,
                                  .name = std::string(requirement.substr(0, length)),
                                  .version = {},
                                  .required = true,
                                  .file = std::string(file)};
    std::string_view rest = requirement.substr(length);
    // An environment marker limits the requirement to some Pythons or platforms.
    if (const std::size_t marker = rest.find(';'); marker != std::string_view::npos)
    {
        dependency.required = false;
        rest = rest.substr(0, marker);
    }
    if (const std::size_t url = rest.find('@'); url != std::string_view::npos)
        rest = rest.substr(0, url);
    rest = trim_text(rest);
    if (rest.starts_with('['))
        rest = trim_text(rest.substr(std::min(rest.find(']') + 1, rest.size())));
    if (rest.starts_with('(') && rest.ends_with(')'))
        rest = trim_text(rest.substr(1, rest.size() - 2));
    dependency.version = std::string(rest);
    return dependency;
}

/// @brief Adds the requirements of one array of `pyproject.toml`.
/// @param array The array, or null when the file has none.
/// @param file Path of `pyproject.toml` in the tree.
/// @param found Receives the declarations.
/// @throws std::bad_alloc If memory runs out.
void add_python_requirements(const toml::array *array, std::string_view file,
                             std::vector<DeclaredDependency> &found)
{
    if (array == nullptr)
        return;
    for (const toml::node &element : *array)
    {
        if (const std::optional<std::string> text = element.value<std::string>())
        {
            if (std::optional<DeclaredDependency> dependency = python_requirement(*text, file))
                found.push_back(std::move(*dependency));
        }
    }
}

/// @brief Reads the requirements of `pyproject.toml`.
/// @param file Path of the file in the tree.
/// @param text Content of the file.
/// @return The requirements of `[build-system]` and then `[project]`; empty for a file that is
///         not valid TOML.
/// @throws std::bad_alloc If memory runs out.
std::vector<DeclaredDependency> scan_pyproject(std::string_view file, std::string_view text)
{
    std::vector<DeclaredDependency> found;
    try
    {
        const toml::table table = toml::parse(text);
        add_python_requirements(table["build-system"]["requires"].as_array(), file, found);
        add_python_requirements(table["project"]["dependencies"].as_array(), file, found);
    }
    catch (const toml::parse_error &)
    {
        // Ignored: build_system_guess() already notes a pyproject.toml that is not TOML.
    }
    return found;
}
} // namespace

namespace detail
{

std::string lower_text(std::string_view text)
{
    std::string lower(text);
    std::ranges::transform(lower, lower.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return lower;
}

std::string_view trim_text(std::string_view text)
{
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0)
        text.remove_prefix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0)
        text.remove_suffix(1);
    return text;
}

bool is_identifier_start(char ch)
{
    return std::isalpha(static_cast<unsigned char>(ch)) != 0 || ch == '_';
}

bool is_identifier_char(char ch)
{
    return std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_';
}

bool is_literal_name(std::string_view name)
{
    return !name.empty() && name.find('$') == std::string_view::npos &&
           name.find('@') == std::string_view::npos && name.find('/') == std::string_view::npos &&
           std::ranges::none_of(name, [](unsigned char ch)
                                { return std::isspace(ch) != 0 || std::iscntrl(ch) != 0; });
}

std::vector<std::pair<std::string, std::string>> module_specs(std::string_view list)
{
    std::vector<std::string_view> words;
    std::size_t start = std::string_view::npos;
    for (std::size_t index = 0; index <= list.size(); ++index)
    {
        const bool separator = index == list.size() || list[index] == ',' ||
                               std::isspace(static_cast<unsigned char>(list[index])) != 0;
        if (!separator && start == std::string_view::npos)
            start = index;
        if (separator && start != std::string_view::npos)
        {
            words.push_back(list.substr(start, index - start));
            start = std::string_view::npos;
        }
    }
    const auto is_operator_char = [](char ch)
    {
        return ch == '<' || ch == '>' || ch == '=' || ch == '!';
    };
    std::vector<std::pair<std::string, std::string>> specs;
    bool wants_version = false;
    for (const std::string_view word : words)
    {
        if (is_operator_char(word.front()) || (wants_version && !specs.empty()))
        {
            // An operator, or the version after one: both belong to the module before.
            if (!specs.empty())
                specs.back().second += (specs.back().second.empty() ? "" : " ") + std::string(word);
            wants_version = std::ranges::all_of(word, is_operator_char);
            continue;
        }
        const auto *const op = std::ranges::find_if(word, is_operator_char);
        const std::string_view name = word.substr(0, static_cast<std::size_t>(op - word.begin()));
        const std::string_view version = word.substr(name.size());
        specs.emplace_back(std::string(name), std::string(version));
        wants_version = !version.empty() && std::ranges::all_of(version, is_operator_char);
    }
    return specs;
}

} // namespace detail

std::string_view dependency_kind_name(DependencyKind kind)
{
    for (const auto &[candidate, name] : kKindNames)
    {
        if (candidate == kind)
            return name;
    }
    return "pkg-config";
}

std::optional<DependencyKind> parse_dependency_kind(std::string_view name)
{
    for (const auto &[kind, candidate] : kKindNames)
    {
        if (candidate == name)
            return kind;
    }
    return std::nullopt;
}

bool is_dependency_file(std::string_view path)
{
    const auto [directory, name] = split_tree_path(path);
    if (directory.find('/') != std::string_view::npos || holds_name(kBundledDirectories, directory))
        return false;
    return name == "meson.build" || name == "CMakeLists.txt" || name == "configure.ac" ||
           name == "configure.in" || name == "pyproject.toml";
}

std::vector<DeclaredDependency> scan_build_file(std::string_view path, std::string_view text)
{
    const auto [directory, name] = split_tree_path(path);
    std::vector<DeclaredDependency> found;
    if (name == "meson.build")
        found = scan_meson(path, text);
    else if (name == "CMakeLists.txt")
        found = scan_cmake(path, text);
    else if (name == "configure.ac" || name == "configure.in")
        found = scan_autoconf(path, text);
    else if (name == "pyproject.toml")
        found = scan_pyproject(path, text);
    if (holds_name(kOptionalDirectories, directory))
    {
        for (DeclaredDependency &dependency : found)
            dependency.required = false;
    }
    return found;
}

std::vector<DeclaredDependency>
merge_declared_dependencies(const std::vector<DeclaredDependency> &declared)
{
    std::vector<DeclaredDependency> merged;
    std::map<std::pair<DependencyKind, std::string>, std::size_t> positions;
    for (const DeclaredDependency &dependency : declared)
    {
        const auto key = std::make_pair(dependency.kind, normal_dependency_name(dependency.name));
        if (const auto found = positions.find(key); found != positions.end())
        {
            DeclaredDependency &first = merged.at(found->second);
            first.required = first.required || dependency.required;
            if (first.version.empty())
                first.version = dependency.version;
            continue;
        }
        positions.emplace(key, merged.size());
        merged.push_back(dependency);
    }
    return merged;
}

std::string declared_dependency_key(const DeclaredDependency &dependency)
{
    return std::string(dependency_kind_name(dependency.kind)) + ":" +
           normal_dependency_name(dependency.name);
}

std::string normal_dependency_name(std::string_view name)
{
    std::string normal = lower_text(name);
    std::ranges::replace_if(normal, [](char ch) { return ch == '_' || ch == '.'; }, '-');
    return normal;
}

} // namespace alfs::core
