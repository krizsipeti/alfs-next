#include "alfs/core/BuildSystemGuess.hpp"

#include "alfs/core/CustomBuild.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::core
{

namespace
{
/// @brief A file that marks a build system, in the order guess_build_system() tries them.
struct MarkerFile
{
    /// @brief File name at the top of the tree.
    std::string_view name;
    /// @brief Build system the file stands for.
    CustomBuildSystem system;
};

/// @brief Marker files after `pyproject.toml`, which needs a look inside first.
constexpr std::array<MarkerFile, 11> kMarkerFiles = {{
    {.name = "meson.build", .system = CustomBuildSystem::Meson},
    {.name = "configure", .system = CustomBuildSystem::Autotools},
    {.name = "CMakeLists.txt", .system = CustomBuildSystem::CMake},
    {.name = "configure.ac", .system = CustomBuildSystem::Autoreconf},
    {.name = "configure.in", .system = CustomBuildSystem::Autoreconf},
    {.name = "setup.py", .system = CustomBuildSystem::Python},
    {.name = "Cargo.toml", .system = CustomBuildSystem::Cargo},
    {.name = "Makefile.PL", .system = CustomBuildSystem::Perl},
    {.name = "GNUmakefile", .system = CustomBuildSystem::Make},
    {.name = "makefile", .system = CustomBuildSystem::Make},
    {.name = "Makefile", .system = CustomBuildSystem::Make},
}};

/// @brief Files of ecosystems whose dependencies are downloaded while building.
constexpr std::array<std::pair<std::string_view, std::string_view>, 3> kNetworkBuildFiles = {{
    {"Cargo.toml", "Rust crates"},
    {"go.mod", "Go modules"},
    {"package.json", "npm packages"},
}};

/// @brief Files of build systems no template covers.
constexpr std::array<std::pair<std::string_view, std::string_view>, 4> kUnsupportedFiles = {{
    {"build.zig", "Zig"},
    {"SConstruct", "SCons"},
    {"wscript", "waf"},
    {"Build.PL", "Module::Build"},
}};

/// @brief Tells whether a file is at the top of the tree.
/// @param top_files Names of the top-level files.
/// @param name File name.
/// @return True when the list holds the name.
/// @throws None.
bool has_file(const std::vector<std::string> &top_files, std::string_view name)
{
    return std::ranges::find(top_files, name) != top_files.end();
}

/// @brief Tells whether `pyproject.toml` describes a Python package.
/// @param text Content of `pyproject.toml`.
/// @param notes Receives a note when the file is not valid TOML.
/// @return True when it has a `[build-system]` or `[project]` table.
/// @throws std::bad_alloc If memory runs out.
bool describes_python_package(std::string_view text, std::vector<std::string> &notes)
{
    try
    {
        const toml::table table = toml::parse(text);
        return table["build-system"].is_table() || table["project"].is_table();
    }
    catch (const toml::parse_error &)
    {
        notes.emplace_back("pyproject.toml is not valid TOML, so it was not read");
        return false;
    }
}

/// @brief Reads the name a Makefile line assigns to, if the line is an assignment.
/// @param line One line of a Makefile.
/// @return The variable name; empty when the line assigns nothing.
/// @throws None.
std::string_view assigned_variable(std::string_view line)
{
    // A line starting with a tab is part of a rule's recipe.
    if (line.starts_with('\t'))
        return {};
    const auto skip_spaces = [&line]
    {
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            line.remove_prefix(1);
    };
    skip_spaces();
    for (const std::string_view keyword : {"export ", "override "})
    {
        if (line.starts_with(keyword))
        {
            line.remove_prefix(keyword.size());
            skip_spaces();
        }
    }
    std::size_t length = 0;
    while (length < line.size() &&
           (std::isalnum(static_cast<unsigned char>(line[length])) != 0 || line[length] == '_'))
        ++length;
    const std::string_view name = line.substr(0, length);
    line.remove_prefix(length);
    skip_spaces();
    for (const std::string_view assignment : {"=", "?=", ":=", "::="})
    {
        if (line.starts_with(assignment) && !line.starts_with("=="))
            return name;
    }
    return {};
}

/// @brief Finds how a Makefile spells its installation prefix variable.
/// @param makefile Content of the Makefile.
/// @return `PREFIX` or `prefix`, preferring `PREFIX`; empty when it assigns neither.
/// @throws None.
std::string_view prefix_variable(std::string_view makefile)
{
    bool lower = false;
    while (!makefile.empty())
    {
        const std::size_t end = makefile.find('\n');
        const std::string_view variable = assigned_variable(makefile.substr(0, end));
        if (variable == "PREFIX")
            return "PREFIX";
        lower = lower || variable == "prefix";
        makefile = end == std::string_view::npos ? std::string_view() : makefile.substr(end + 1);
    }
    return lower ? "prefix" : "";
}

/// @brief Fills in the configure arguments of a plain Makefile.
/// @param guess Guess whose evidence names the Makefile; arguments and notes are added.
/// @param read_file Reads the Makefile.
/// @throws std::bad_alloc If memory runs out.
void add_make_prefix(BuildSystemGuess &guess, const SourceFileReader &read_file)
{
    const std::optional<std::string> makefile =
        read_file ? read_file(guess.evidence) : std::nullopt;
    const std::string_view variable = makefile ? prefix_variable(*makefile) : "";
    guess.configure_args.push_back(std::string(variable.empty() ? "PREFIX" : variable) + "=/usr");
    if (variable.empty())
        guess.notes.push_back(guess.evidence +
                              " assigns no PREFIX or prefix variable: check where `make install` "
                              "puts the files, and set configure_args to match");
}

/// @brief Returns the family of a build system: Autoreconf counts as Autotools.
/// @param system Build system.
/// @return The system, or Autotools for Autoreconf.
/// @throws None.
CustomBuildSystem build_family(CustomBuildSystem system)
{
    return system == CustomBuildSystem::Autoreconf ? CustomBuildSystem::Autotools : system;
}

/// @brief Adds a note for each other build system the tree has files of.
///
/// @details Only Meson, CMake, Autotools, and Python count: a Makefile or `Makefile.PL`
/// beside them is usually a wrapper, and `configure.ac` beside `configure` belongs to it.
///
/// @param guess Guess with its system; notes are added.
/// @param top_files Names of the top-level files.
/// @throws std::bad_alloc If memory runs out.
void add_other_systems(BuildSystemGuess &guess, const std::vector<std::string> &top_files)
{
    std::vector<CustomBuildSystem> noted;
    if (guess.system)
        noted.push_back(build_family(*guess.system));
    for (const MarkerFile &marker : kMarkerFiles)
    {
        const CustomBuildSystem family = build_family(marker.system);
        if (family == CustomBuildSystem::Make || family == CustomBuildSystem::Perl ||
            !has_file(top_files, marker.name) || std::ranges::find(noted, family) != noted.end())
            continue;
        noted.push_back(family);
        guess.notes.push_back("also has " + std::string(marker.name) + " (build = \"" +
                              std::string(custom_build_system_name(marker.system)) + "\")");
    }
}
} // namespace

BuildSystemGuess guess_build_system(const std::vector<std::string> &top_files,
                                    const SourceFileReader &read_file)
{
    BuildSystemGuess guess;
    if (has_file(top_files, "pyproject.toml") && read_file)
    {
        const std::optional<std::string> text = read_file("pyproject.toml");
        if (text && describes_python_package(*text, guess.notes))
        {
            guess.system = CustomBuildSystem::Python;
            guess.evidence = "pyproject.toml";
        }
    }
    for (const MarkerFile &marker : kMarkerFiles)
    {
        if (guess.system)
            break;
        if (!has_file(top_files, marker.name))
            continue;
        guess.system = marker.system;
        guess.evidence = marker.name;
        if (marker.system == CustomBuildSystem::Make)
            add_make_prefix(guess, read_file);
    }
    add_other_systems(guess, top_files);
    const bool cargo = guess.system == CustomBuildSystem::Cargo;
    if (cargo && !has_file(top_files, "Cargo.lock"))
        guess.notes.emplace_back("Cargo.toml without Cargo.lock: the crates cannot be pinned "
                                 "and downloaded ahead of the offline build");
    for (const auto &[name, what] : kNetworkBuildFiles)
    {
        if (has_file(top_files, name) && !(cargo && name == "Cargo.toml"))
            guess.notes.push_back(std::string(name) + ": " + std::string(what) +
                                  " are downloaded while building, which the offline build "
                                  "sandbox refuses");
    }
    if (!guess.system)
    {
        for (const auto &[name, what] : kUnsupportedFiles)
        {
            if (has_file(top_files, name))
                guess.notes.push_back(std::string(name) + ": " + std::string(what) +
                                      " has no template; write the recipe's commands");
        }
    }
    return guess;
}

bool has_build_files(CustomBuildSystem system, const std::vector<std::string> &top_files)
{
    if (system == CustomBuildSystem::Python && has_file(top_files, "pyproject.toml"))
        return true;
    return std::ranges::any_of(
        kMarkerFiles, [&](const MarkerFile &marker)
        { return marker.system == system && has_file(top_files, marker.name); });
}

} // namespace alfs::core
