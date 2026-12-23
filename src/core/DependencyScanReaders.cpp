#include "alfs/core/DependencyScan.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DependencyScanDetail.hpp"

namespace alfs::core::detail
{

namespace
{
/// @brief One argument of a Meson call.
struct MesonArgument
{
    /// @brief Keyword of a keyword argument (`required`); empty for a positional one.
    std::string keyword;
    /// @brief The value as written, string literals included, without surrounding space.
    std::string value;
    /// @brief The contents of the value's string literals.
    std::vector<std::string> strings;
};

/// @brief Keywords of CMake's `pkg_check_modules()` and `pkg_search_module()`.
constexpr std::array<std::string_view, 6> kPkgConfigKeywords = {
    "REQUIRED", "QUIET", "NO_CMAKE_PATH", "NO_CMAKE_ENVIRONMENT_PATH", "IMPORTED_TARGET", "GLOBAL"};

/// @brief Returns the end of the line that a position is on.
/// @param text File text.
/// @param pos Position in the line.
/// @return The index of the line's `\n`, or the text's size.
/// @throws None.
std::size_t line_end(std::string_view text, std::size_t pos)
{
    const std::size_t end = text.find('\n', pos);
    return end == std::string_view::npos ? text.size() : end;
}

/// @brief Reads the identifier that starts at a position.
/// @param text File text.
/// @param pos Position in the text.
/// @return The identifier, or empty when none starts there or the character continues a
///         longer word.
/// @throws None.
std::string_view identifier_at(std::string_view text, std::size_t pos)
{
    if (pos >= text.size() || !is_identifier_start(text[pos]) ||
        (pos > 0 && is_identifier_char(text[pos - 1])))
        return {};
    std::size_t end = pos;
    while (end < text.size() && is_identifier_char(text[end]))
        ++end;
    return text.substr(pos, end - pos);
}

/// @brief Returns the position after spaces and tabs.
/// @param text File text.
/// @param pos Start position.
/// @return The first position that is no space or tab.
/// @throws None.
std::size_t skip_blanks(std::string_view text, std::size_t pos)
{
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t'))
        ++pos;
    return pos;
}

/// @brief Reads a Meson string literal (`'...'` or `'''...'''`).
/// @param text File text.
/// @param pos Index of the opening quote.
/// @return The content and the index after the closing quote.
/// @throws std::bad_alloc If memory runs out.
std::pair<std::string, std::size_t> read_meson_string(std::string_view text, std::size_t pos)
{
    if (text.substr(pos, 3) == "'''")
    {
        const std::size_t end = text.find("'''", pos + 3);
        if (end == std::string_view::npos)
            return {std::string(text.substr(pos + 3)), text.size()};
        return {std::string(text.substr(pos + 3, end - pos - 3)), end + 3};
    }
    std::string content;
    std::size_t index = pos + 1;
    while (index < text.size() && text[index] != '\'' && text[index] != '\n')
    {
        if (text[index] == '\\' && index + 1 < text.size())
            ++index;
        content += text[index];
        ++index;
    }
    return {content, std::min(index + 1, text.size())};
}

/// @brief Finishes one Meson argument and starts the next.
/// @param current The argument read so far; cleared.
/// @param arguments Receives it unless it is empty.
/// @throws std::bad_alloc If memory runs out.
void finish_meson_argument(MesonArgument &current, std::vector<MesonArgument> &arguments)
{
    current.value = std::string(trim_text(current.value));
    if (!current.value.empty() || !current.keyword.empty())
        arguments.push_back(std::move(current));
    current = {};
}

/// @brief Reads the arguments of a Meson call.
/// @param text File text.
/// @param pos Index after the call's `(`.
/// @return The arguments and the index after the call's `)`.
/// @throws std::bad_alloc If memory runs out.
std::pair<std::vector<MesonArgument>, std::size_t> read_meson_arguments(std::string_view text,
                                                                        std::size_t pos)
{
    std::vector<MesonArgument> arguments;
    MesonArgument current;
    int depth = 0;
    while (pos < text.size())
    {
        const char ch = text[pos];
        if (ch == '#')
        {
            pos = line_end(text, pos);
            continue;
        }
        if (ch == '\'')
        {
            auto [content, next] = read_meson_string(text, pos);
            current.value.append(text.substr(pos, next - pos));
            current.strings.push_back(std::move(content));
            pos = next;
            continue;
        }
        ++pos;
        if (depth == 0 && (ch == ',' || ch == ')'))
        {
            finish_meson_argument(current, arguments);
            if (ch == ')')
                return {arguments, pos};
            continue;
        }
        if (const std::string_view word = trim_text(current.value);
            depth == 0 && ch == ':' && current.keyword.empty() && current.strings.empty() &&
            !word.empty() && identifier_at(word, 0).size() == word.size())
        {
            current.keyword = std::string(word);
            current.value.clear();
            continue;
        }
        if (ch == '(' || ch == '[' || ch == '{')
            ++depth;
        else if (ch == ')' || ch == ']' || ch == '}')
            --depth;
        current.value += ch;
    }
    finish_meson_argument(current, arguments);
    return {arguments, text.size()};
}

/// @brief Returns the keyword argument of a Meson call with a name.
/// @param arguments The call's arguments.
/// @param keyword Keyword.
/// @return The argument, or null when the call has none.
/// @throws None.
const MesonArgument *meson_keyword(const std::vector<MesonArgument> &arguments,
                                   std::string_view keyword)
{
    const auto found = std::ranges::find(arguments, keyword, &MesonArgument::keyword);
    return found == arguments.end() ? nullptr : &*found;
}

/// @brief Turns a Meson call into a declaration.
/// @param kind What the call looks for.
/// @param arguments The call's arguments.
/// @param file Path of `meson.build` in the tree.
/// @return The declaration, or no value when the name is no single string literal.
/// @throws std::bad_alloc If memory runs out.
std::optional<DeclaredDependency> meson_declaration(DependencyKind kind,
                                                    const std::vector<MesonArgument> &arguments,
                                                    std::string_view file)
{
    const auto first = std::ranges::find(arguments, std::string(), &MesonArgument::keyword);
    if (first == arguments.end() || first->strings.size() != 1 || !first->value.starts_with('\'') ||
        !first->value.ends_with('\'') || !is_literal_name(first->strings.front()))
        return std::nullopt;
    DeclaredDependency dependency{.kind = kind,
                                  .name = first->strings.front(),
                                  .version = {},
                                  .required = true,
                                  .file = std::string(file)};
    // `required: get_option('x')` (a feature option) and other expressions may be off.
    if (const MesonArgument *required = meson_keyword(arguments, "required"))
        dependency.required = required->value == "true";
    if (const MesonArgument *version = meson_keyword(arguments, "version"))
    {
        for (const std::string &condition : version->strings)
            dependency.version += (dependency.version.empty() ? "" : ", ") + condition;
    }
    return dependency;
}

/// @brief Returns what a Meson function looks for.
/// @param name Function name.
/// @return The kind of dependency, or no value for another function.
/// @throws None.
std::optional<DependencyKind> meson_function_kind(std::string_view name)
{
    if (name == "dependency")
        return DependencyKind::PkgConfig;
    if (name == "find_library")
        return DependencyKind::Library;
    if (name == "find_program")
        return DependencyKind::Program;
    return std::nullopt;
}

/// @brief Tells where a CMake bracket (`[[`, `[=[`, ...) opens.
/// @param text File text.
/// @param pos Position of a `[`.
/// @return The number of `=` between the brackets, or no value when no bracket opens there.
/// @throws None.
std::optional<std::size_t> bracket_level(std::string_view text, std::size_t pos)
{
    if (pos >= text.size() || text[pos] != '[')
        return std::nullopt;
    std::size_t index = pos + 1;
    while (index < text.size() && text[index] == '=')
        ++index;
    if (index >= text.size() || text[index] != '[')
        return std::nullopt;
    return index - pos - 1;
}

/// @brief Reads a CMake bracket argument or the body of a bracket comment.
/// @param text File text.
/// @param pos Position of the opening `[`.
/// @param level Number of `=` between the brackets.
/// @return The content and the index after the closing brackets.
/// @throws std::bad_alloc If memory runs out.
std::pair<std::string_view, std::size_t> read_bracket(std::string_view text, std::size_t pos,
                                                      std::size_t level)
{
    const std::size_t start = pos + level + 2;
    const std::string close = "]" + std::string(level, '=') + "]";
    const std::size_t end = text.find(close, start);
    if (end == std::string_view::npos)
        return {text.substr(start), text.size()};
    return {text.substr(start, end - start), end + close.size()};
}

/// @brief Skips a CMake comment (`# ...` or `#[[ ... ]]`).
/// @param text File text.
/// @param pos Position of the `#`.
/// @return The index after the comment.
/// @throws std::bad_alloc If memory runs out.
std::size_t skip_cmake_comment(std::string_view text, std::size_t pos)
{
    if (const std::optional<std::size_t> level = bracket_level(text, pos + 1))
        return read_bracket(text, pos + 1, *level).second;
    return line_end(text, pos);
}

/// @brief Reads a quoted CMake argument.
/// @param text File text.
/// @param pos Position of the opening `"`.
/// @return The content (escapes taken as the character they escape) and the index after
///         the closing `"`.
/// @throws std::bad_alloc If memory runs out.
std::pair<std::string, std::size_t> read_cmake_quoted(std::string_view text, std::size_t pos)
{
    std::string content;
    std::size_t index = pos + 1;
    while (index < text.size() && text[index] != '"')
    {
        if (text[index] == '\\' && index + 1 < text.size())
            ++index;
        content += text[index];
        ++index;
    }
    return {content, std::min(index + 1, text.size())};
}

/// @brief Returns the end of an unquoted CMake argument.
/// @param text File text.
/// @param pos Position of its first character.
/// @return The index after it.
/// @throws None.
std::size_t unquoted_argument_end(std::string_view text, std::size_t pos)
{
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos])) == 0 &&
           text[pos] != '(' && text[pos] != ')' && text[pos] != '"' && text[pos] != '#')
        pos += text[pos] == '\\' && pos + 1 < text.size() ? 2 : 1;
    return pos;
}

/// @brief Reads the arguments of a CMake command.
/// @param text File text.
/// @param pos Index after the command's `(`.
/// @return The arguments (quotes and brackets removed) and the index after the `)`.
/// @throws std::bad_alloc If memory runs out.
std::pair<std::vector<std::string>, std::size_t> read_cmake_arguments(std::string_view text,
                                                                      std::size_t pos)
{
    std::vector<std::string> arguments;
    int depth = 0;
    while (pos < text.size())
    {
        const char ch = text[pos];
        if (std::isspace(static_cast<unsigned char>(ch)) != 0)
            ++pos;
        else if (ch == '#')
            pos = skip_cmake_comment(text, pos);
        else if (ch == '"')
        {
            auto [content, next] = read_cmake_quoted(text, pos);
            arguments.push_back(std::move(content));
            pos = next;
        }
        else if (const std::optional<std::size_t> level = bracket_level(text, pos))
        {
            const auto [content, next] = read_bracket(text, pos, *level);
            arguments.emplace_back(content);
            pos = next;
        }
        else if (ch == '(' || ch == ')')
        {
            ++pos;
            if (ch == ')' && depth == 0)
                return {arguments, pos};
            depth += ch == '(' ? 1 : -1;
        }
        else
        {
            const std::size_t end = unquoted_argument_end(text, pos);
            arguments.emplace_back(text.substr(pos, end - pos));
            pos = end;
        }
    }
    return {arguments, text.size()};
}

/// @brief Tells whether CMake arguments hold a word.
/// @param arguments Arguments.
/// @param word Word such as `REQUIRED`.
/// @return True when one argument is the word.
/// @throws None.
bool has_argument(const std::vector<std::string> &arguments, std::string_view word)
{
    return std::ranges::find(arguments, word) != arguments.end();
}

/// @brief Adds the modules of a `pkg_check_modules()` or `pkg_search_module()` call.
/// @param arguments The call's arguments; the first is the variable prefix.
/// @param first_only Whether only the first module counts (`pkg_search_module()` takes the
///        first one found).
/// @param file Path of the file in the tree.
/// @param found Receives the declarations.
/// @throws std::bad_alloc If memory runs out.
void add_cmake_modules(const std::vector<std::string> &arguments, bool first_only,
                       std::string_view file, std::vector<DeclaredDependency> &found)
{
    const bool required = has_argument(arguments, "REQUIRED");
    for (std::size_t index = 1; index < arguments.size(); ++index)
    {
        if (std::ranges::find(kPkgConfigKeywords, arguments[index]) != kPkgConfigKeywords.end())
            continue;
        for (auto &[name, version] : module_specs(arguments[index]))
        {
            if (!is_literal_name(name))
                continue;
            found.push_back({.kind = DependencyKind::PkgConfig,
                             .name = std::move(name),
                             .version = std::move(version),
                             .required = required,
                             .file = std::string(file)});
            if (first_only)
                return;
        }
    }
}

/// @brief Adds the declaration of one CMake command.
/// @param command Command name in lower case.
/// @param arguments The command's arguments.
/// @param file Path of the file in the tree.
/// @param found Receives the declarations.
/// @throws std::bad_alloc If memory runs out.
void add_cmake_command(std::string_view command, const std::vector<std::string> &arguments,
                       std::string_view file, std::vector<DeclaredDependency> &found)
{
    if (command == "pkg_check_modules" || command == "pkg_search_module")
    {
        add_cmake_modules(arguments, command == "pkg_search_module", file, found);
        return;
    }
    std::string name;
    std::string version;
    DependencyKind kind = DependencyKind::CMake;
    if (command == "find_package" && !arguments.empty())
    {
        name = arguments.front();
        if (arguments.size() > 1 && !arguments[1].empty() &&
            std::isdigit(static_cast<unsigned char>(arguments[1].front())) != 0)
            version = arguments[1];
    }
    else if ((command == "find_library" || command == "find_program") && arguments.size() > 1)
    {
        kind = command == "find_library" ? DependencyKind::Library : DependencyKind::Program;
        // `find_library(VAR name ...)` or `find_library(VAR NAMES name1 name2 ...)`.
        name = arguments[1] == "NAMES" ? (arguments.size() > 2 ? arguments[2] : "") : arguments[1];
    }
    if (!is_literal_name(name))
        return;
    found.push_back({.kind = kind,
                     .name = std::move(name),
                     .version = std::move(version),
                     .required = has_argument(arguments, "REQUIRED"),
                     .file = std::string(file)});
}

/// @brief Tells whether `dnl` (an M4 comment to the end of the line) starts at a position.
/// @param text File text.
/// @param pos Position.
/// @return True when the word `dnl` starts there.
/// @throws None.
bool starts_dnl(std::string_view text, std::size_t pos)
{
    return identifier_at(text, pos) == "dnl";
}

/// @brief Removes one level of M4 quotes around an argument.
/// @param argument Argument text without its leading white space.
/// @return The argument without trailing white space and, when its first `[` closes at its
///         end, without that pair.
/// @throws std::bad_alloc If memory runs out.
std::string unquote_m4(std::string_view argument)
{
    argument = trim_text(argument);
    if (!argument.starts_with('[') || !argument.ends_with(']'))
        return std::string(argument);
    int depth = 0;
    for (std::size_t index = 0; index < argument.size(); ++index)
    {
        depth += argument[index] == '[' ? 1 : (argument[index] == ']' ? -1 : 0);
        if (depth == 0 && index + 1 < argument.size())
            return std::string(argument);
    }
    return std::string(argument.substr(1, argument.size() - 2));
}

/// @brief Reads the arguments of an M4 macro call.
/// @param text File text.
/// @param pos Index after the call's `(`.
/// @return The arguments with one level of quotes removed.
/// @throws std::bad_alloc If memory runs out.
std::vector<std::string> read_m4_arguments(std::string_view text, std::size_t pos)
{
    std::vector<std::string> arguments;
    std::string current;
    int quote = 0;
    int depth = 0;
    while (pos < text.size())
    {
        const char ch = text[pos];
        if (quote == 0 && (ch == '#' || starts_dnl(text, pos)))
        {
            pos = line_end(text, pos);
            continue;
        }
        ++pos;
        if (quote == 0 && depth == 0 && (ch == ',' || ch == ')'))
        {
            arguments.push_back(unquote_m4(current));
            current.clear();
            if (ch == ')')
                return arguments;
            continue;
        }
        if (quote == 0)
            depth += ch == '(' ? 1 : (ch == ')' ? -1 : 0);
        quote += ch == '[' ? 1 : (ch == ']' && quote > 0 ? -1 : 0);
        current += ch;
    }
    arguments.push_back(unquote_m4(current));
    return arguments;
}

/// @brief Autoconf macros whose calls declare dependencies.
constexpr std::array<std::string_view, 8> kAutoconfMacros = {
    "PKG_CHECK_MODULES", "PKG_CHECK_MODULES_STATIC",
    "PKG_CHECK_EXISTS",  "AC_CHECK_LIB",
    "AC_PATH_PROG",      "AC_CHECK_PROG",
    "AC_PATH_PROGS",     "AC_CHECK_PROGS"};

/// @brief Tells whether an Autoconf action stops `configure` with an error.
/// @param arguments Macro arguments.
/// @param index Index of the action.
/// @return True when the action exists and calls `AC_MSG_ERROR`.
/// @throws None.
bool action_fails(const std::vector<std::string> &arguments, std::size_t index)
{
    return index < arguments.size() && arguments[index].find("AC_MSG_ERROR") != std::string::npos;
}

/// @brief Adds the modules of a pkg-config macro.
/// @param list Module list.
/// @param required Whether `configure` stops without them.
/// @param file Path of the file in the tree.
/// @param found Receives the declarations.
/// @throws std::bad_alloc If memory runs out.
void add_m4_modules(std::string_view list, bool required, std::string_view file,
                    std::vector<DeclaredDependency> &found)
{
    for (auto &[name, version] : module_specs(list))
    {
        if (is_literal_name(name))
            found.push_back({.kind = DependencyKind::PkgConfig,
                             .name = std::move(name),
                             .version = std::move(version),
                             .required = required,
                             .file = std::string(file)});
    }
}

/// @brief Adds the declaration of one Autoconf macro call.
/// @param macro Macro name.
/// @param arguments The call's arguments.
/// @param file Path of the file in the tree.
/// @param found Receives the declarations.
/// @throws std::bad_alloc If memory runs out.
void add_autoconf_macro(std::string_view macro, const std::vector<std::string> &arguments,
                        std::string_view file, std::vector<DeclaredDependency> &found)
{
    if ((macro == "PKG_CHECK_MODULES" || macro == "PKG_CHECK_MODULES_STATIC") &&
        arguments.size() > 1)
    {
        // pkg.m4 stops `configure` when the not-found action is missing or empty.
        const bool required =
            arguments.size() < 4 || trim_text(arguments[3]).empty() || action_fails(arguments, 3);
        add_m4_modules(arguments[1], required, file, found);
        return;
    }
    if (macro == "PKG_CHECK_EXISTS" && !arguments.empty())
    {
        add_m4_modules(arguments[0], false, file, found);
        return;
    }
    std::string name;
    DependencyKind kind = DependencyKind::Program;
    bool required = false;
    if (macro == "AC_CHECK_LIB" && !arguments.empty())
    {
        kind = DependencyKind::Library;
        name = arguments[0];
        required = action_fails(arguments, 3);
    }
    else if ((macro == "AC_PATH_PROG" || macro == "AC_CHECK_PROG" || macro == "AC_PATH_PROGS" ||
              macro == "AC_CHECK_PROGS") &&
             arguments.size() > 1)
    {
        const std::vector<std::pair<std::string, std::string>> programs =
            module_specs(arguments[1]);
        name = programs.empty() ? std::string() : programs.front().first;
    }
    if (is_literal_name(name))
        found.push_back({.kind = kind,
                         .name = std::move(name),
                         .version = {},
                         .required = required,
                         .file = std::string(file)});
}
} // namespace

std::vector<DeclaredDependency> scan_meson(std::string_view file, std::string_view text)
{
    std::vector<DeclaredDependency> found;
    std::size_t pos = 0;
    while (pos < text.size())
    {
        if (text[pos] == '#')
        {
            pos = line_end(text, pos);
            continue;
        }
        if (text[pos] == '\'')
        {
            pos = read_meson_string(text, pos).second;
            continue;
        }
        const std::string_view name = identifier_at(text, pos);
        if (name.empty())
        {
            ++pos;
            continue;
        }
        pos += name.size();
        const std::size_t open = skip_blanks(text, pos);
        const std::optional<DependencyKind> kind = meson_function_kind(name);
        if (!kind || open >= text.size() || text[open] != '(')
            continue;
        const auto [arguments, end] = read_meson_arguments(text, open + 1);
        if (std::optional<DeclaredDependency> dependency =
                meson_declaration(*kind, arguments, file))
            found.push_back(std::move(*dependency));
        pos = end;
    }
    return found;
}

std::vector<DeclaredDependency> scan_cmake(std::string_view file, std::string_view text)
{
    std::vector<DeclaredDependency> found;
    std::size_t pos = 0;
    while (pos < text.size())
    {
        if (text[pos] == '#')
        {
            pos = skip_cmake_comment(text, pos);
            continue;
        }
        if (text[pos] == '"')
        {
            pos = read_cmake_quoted(text, pos).second;
            continue;
        }
        const std::string_view name = identifier_at(text, pos);
        if (name.empty())
        {
            ++pos;
            continue;
        }
        pos += name.size();
        const std::size_t open = skip_blanks(text, pos);
        if (open >= text.size() || text[open] != '(')
            continue;
        const auto [arguments, end] = read_cmake_arguments(text, open + 1);
        // CMake command names are not case-sensitive.
        add_cmake_command(lower_text(name), arguments, file, found);
        pos = end;
    }
    return found;
}

std::vector<DeclaredDependency> scan_autoconf(std::string_view file, std::string_view text)
{
    std::vector<DeclaredDependency> found;
    std::size_t pos = 0;
    while (pos < text.size())
    {
        if (text[pos] == '#' || starts_dnl(text, pos))
        {
            pos = line_end(text, pos);
            continue;
        }
        const std::string_view name = identifier_at(text, pos);
        if (name.empty())
        {
            ++pos;
            continue;
        }
        pos += name.size();
        // An M4 macro takes arguments only when `(` follows its name directly. The scan goes
        // on inside the arguments, where actions may call further macros.
        if (pos < text.size() && text[pos] == '(' &&
            std::ranges::find(kAutoconfMacros, name) != kAutoconfMacros.end())
            add_autoconf_macro(name, read_m4_arguments(text, pos + 1), file, found);
    }
    return found;
}

} // namespace alfs::core::detail
