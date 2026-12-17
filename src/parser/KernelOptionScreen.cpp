#include "alfs/parser/KernelOptionScreen.hpp"

#include "alfs/core/PackageNode.hpp"
#include "alfs/parser/DocBookXml.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace alfs::parser
{
namespace
{
/// @brief A marker at the start of a screen line and where its text ends.
struct LineMarker
{
    /// @brief Accepted states (core::kKernelState* bits); 0 for a value.
    std::uint8_t allowed = 0;
    /// @brief Value of a `(value)` marker.
    std::string value;
    /// @brief Position after the marker.
    std::size_t end = 0;
    /// @brief The marker carries no setting (an unselected choice `( )`).
    bool none = false;
};

/// @brief A menu or option line that later, deeper lines may belong to.
struct Ancestor
{
    /// @brief Indentation of its marker (the menu level).
    std::size_t indent = 0;
    /// @brief Column where its prompt starts (dependent options are indented further).
    std::size_t prompt_column = 0;
    /// @brief The line opens a menu (`--->`).
    bool menu = false;
    /// @brief Its prompt.
    std::string prompt;
    /// @brief Its symbol, when the line is an option.
    std::string symbol;
    /// @brief Accepted states of the option.
    std::uint8_t allowed = 0;
};

/// @brief Removes spaces and tabs at both ends.
/// @param text Text.
/// @return Trimmed view into @p text.
/// @throws None.
std::string_view trim(std::string_view text)
{
    const std::size_t first = text.find_first_not_of(" \t\r");
    if (first == std::string_view::npos)
    {
        return {};
    }
    const std::size_t last = text.find_last_not_of(" \t\r");
    return text.substr(first, last - first + 1);
}

/// @brief Tells whether a text is a Kconfig symbol (`[A-Z0-9_]+` with a letter or digit).
/// @param text Candidate.
/// @return True for a symbol.
/// @throws None.
bool is_symbol(std::string_view text)
{
    return !text.empty() && std::ranges::all_of(text,
                                                [](char character)
                                                {
                                                    return (character >= 'A' && character <= 'Z') ||
                                                           (character >= '0' && character <= '9') ||
                                                           character == '_';
                                                });
}

/// @brief Reads the states inside a `[...]`, `<...>`, or `{...}` marker, such as ` /*/M`.
/// @param inner Text between the brackets.
/// @return Accepted states, or no value when a part is not a state.
/// @throws None.
std::optional<std::uint8_t> read_states(std::string_view inner)
{
    std::uint8_t allowed = 0;
    std::size_t start = 0;
    while (start <= inner.size())
    {
        const std::size_t slash = inner.find('/', start);
        const std::string_view part = trim(inner.substr(
            start, slash == std::string_view::npos ? inner.size() - start : slash - start));
        if (part.empty())
            allowed |= core::kKernelStateOff;
        else if (part == "*" || part == "X")
            allowed |= core::kKernelStateBuiltin;
        else if (part == "M" || part == "m")
            allowed |= core::kKernelStateModule;
        else
            return std::nullopt;
        if (slash == std::string_view::npos)
            break;
        start = slash + 1;
    }
    return allowed;
}

/// @brief Builds a line marker.
/// @param allowed Accepted states; 0 for a value or no setting.
/// @param end Position after the marker.
/// @param none True for an unselected choice.
/// @param value Value of a `(value)` marker.
/// @return Marker.
/// @throws None.
LineMarker make_marker(std::uint8_t allowed, std::size_t end, bool none = false,
                       std::string_view value = {})
{
    LineMarker marker;
    marker.allowed = allowed;
    marker.end = end;
    marker.none = none;
    marker.value = value;
    return marker;
}

/// @brief Reads the marker at the start of a trimmed line.
/// @param line Line without its indentation.
/// @return Marker, or no value for a line without one.
/// @throws None.
std::optional<LineMarker> read_marker(std::string_view line)
{
    if (line.starts_with("-*-") || line.starts_with("-M-"))
    {
        return make_marker(line[1] == '*' ? core::kKernelStateBuiltin : core::kKernelStateModule,
                           3);
    }
    if (line.empty())
    {
        return std::nullopt;
    }
    const char open = line.front();
    const char close = open == '['   ? ']'
                       : open == '<' ? '>'
                       : open == '{' ? '}'
                       : open == '(' ? ')'
                                     : '\0';
    if (close == '\0')
    {
        return std::nullopt;
    }
    const std::size_t end = line.find(close, 1);
    if (end == std::string_view::npos)
    {
        return std::nullopt;
    }
    const std::string_view inner = line.substr(1, end - 1);
    if (open == '(')
    {
        const std::string_view choice = trim(inner);
        if (choice == "X")
            return make_marker(core::kKernelStateBuiltin, end + 1);
        if (choice.empty())
            return make_marker(0, end + 1, true);
        return make_marker(0, end + 1, false, inner);
    }
    const std::optional<std::uint8_t> allowed = read_states(inner);
    if (!allowed)
    {
        return std::nullopt;
    }
    return make_marker(*allowed, end + 1);
}

/// @brief Splits the `[SYMBOL]` (or `[CONFIG_SYMBOL]`) off the end of a line's text.
/// @param text Line text after the marker.
/// @param symbol Receives the symbol without `CONFIG_`, or is cleared.
/// @return The text before the symbol.
/// @throws None.
std::string_view split_symbol(std::string_view text, std::string &symbol)
{
    symbol.clear();
    text = trim(text);
    if (!text.ends_with(']'))
    {
        return text;
    }
    const std::size_t open = text.rfind('[');
    if (open == std::string_view::npos)
    {
        return text;
    }
    std::string_view candidate = text.substr(open + 1, text.size() - open - 2);
    if (candidate.starts_with("CONFIG_"))
    {
        candidate.remove_prefix(7);
    }
    if (!is_symbol(candidate))
    {
        return text;
    }
    symbol = candidate;
    return trim(text.substr(0, open));
}

/// @brief Removes a trailing menu arrow (`--->` or `- - ->`) from a prompt.
/// @param prompt Prompt text.
/// @param menu Set to true when there was an arrow.
/// @return Prompt without the arrow.
/// @throws None.
std::string_view strip_menu_arrow(std::string_view prompt, bool &menu)
{
    menu = false;
    for (const std::string_view arrow : {std::string_view("--->"), std::string_view("- - ->")})
    {
        if (prompt.ends_with(arrow))
        {
            menu = true;
            return trim(prompt.substr(0, prompt.size() - arrow.size()));
        }
    }
    return prompt;
}

/// @brief Splits a screen into lines, joining a `...  [SYMBOL]` line onto the line before it.
///
/// @details `kernel-config.py` moves the symbol of a prompt too long for the
/// line onto the next line, after `...`.
///
/// @param text Screen text.
/// @return Logical lines.
/// @throws None.
std::vector<std::string> logical_lines(std::string_view text)
{
    std::vector<std::string> lines;
    std::size_t position = 0;
    while (position <= text.size())
    {
        const std::size_t newline = text.find('\n', position);
        const std::string_view raw =
            text.substr(position, newline == std::string_view::npos ? text.size() - position
                                                                    : newline - position);
        position = newline == std::string_view::npos ? text.size() + 1 : newline + 1;
        const std::string_view trimmed = trim(raw);
        if (trimmed.starts_with("...") && !lines.empty() && !trim(lines.back()).empty())
        {
            lines.back() += " " + std::string(trim(trimmed.substr(3)));
            continue;
        }
        lines.emplace_back(raw);
    }
    return lines;
}

/// @brief Drops the ancestors a new line is no longer below.
///
/// @details A menu holds the lines indented deeper than its own line. An
/// option holds the options of the same menu level whose prompt starts
/// further right (what `mconf` shows for dependent options), and the
/// submenus opened below them.
///
/// @param ancestors Open ancestors, outermost first.
/// @param indent Indentation of the new line.
/// @param prompt_column Column where its prompt starts.
/// @param menu Whether the new line opens a menu.
/// @throws None.
void pop_finished_ancestors(std::vector<Ancestor> &ancestors, std::size_t indent,
                            std::size_t prompt_column, bool menu)
{
    while (!ancestors.empty())
    {
        const Ancestor &top = ancestors.back();
        const bool keeps = top.menu && top.symbol.empty()
                               ? top.indent < indent
                               : top.indent < indent || (top.indent == indent && !menu &&
                                                         top.prompt_column < prompt_column);
        if (keeps)
            break;
        ancestors.pop_back();
    }
}

/// @brief Finds the innermost ancestor option that the book marks as optional.
/// @param ancestors Open ancestors, outermost first.
/// @return Its symbol, or an empty string when every ancestor option is wanted.
/// @throws None.
std::string optional_ancestor(const std::vector<Ancestor> &ancestors)
{
    for (auto ancestor = ancestors.rbegin(); ancestor != ancestors.rend(); ++ancestor)
    {
        if (!ancestor->symbol.empty() && (ancestor->allowed & core::kKernelStateOff) != 0 &&
            ancestor->allowed != core::kKernelStateOff)
            return ancestor->symbol;
    }
    return {};
}

/// @brief Appends options without repeating a symbol (the first one wins).
/// @param options Destination.
/// @param more Options to add.
/// @throws None.
void append_unique(std::vector<core::KernelOption> &options, std::vector<core::KernelOption> more)
{
    for (core::KernelOption &option : more)
    {
        if (std::ranges::none_of(options, [&](const core::KernelOption &existing)
                                 { return existing.symbol == option.symbol; }))
        {
            options.push_back(std::move(option));
        }
    }
}

/// @brief Tells whether a node is inside a `<screen>` below a stop node.
/// @param node Node to inspect.
/// @param stop_at Ancestor where the search stops.
/// @return True inside a screen.
/// @throws None.
bool is_in_screen(pugi::xml_node node, const pugi::xml_node &stop_at)
{
    for (; node && node != stop_at; node = node.parent())
    {
        if (std::string_view(node.name()) == "screen")
            return true;
    }
    return false;
}

/// @brief Reads the screens and references of one kernel section.
/// @param kernel_section Section with the kernel configuration.
/// @param init_system Active init system.
/// @param options Receives the options.
/// @param references Receives referenced section IDs.
/// @throws None.
void read_kernel_section(const pugi::xml_node &kernel_section, std::string_view init_system,
                         std::vector<core::KernelOption> &options,
                         std::vector<std::string> &references)
{
    for (const pugi::xpath_node &found : kernel_section.select_nodes(".//screen"))
    {
        if (!DocBookXml::matches_revision(found.node(), init_system))
            continue;
        std::string text;
        DocBookXml::collect_text_recursive(found.node(), init_system, text);
        append_unique(options, parse_kernel_option_screen(text));
    }
    for (const pugi::xpath_node &found : kernel_section.select_nodes(".//xref[@linkend]"))
    {
        const pugi::xml_node xref = found.node();
        const std::string linkend = xref.attribute("linkend").as_string();
        if (!linkend.ends_with("-kernel") || is_in_screen(xref, kernel_section) ||
            !DocBookXml::matches_revision(xref, init_system) ||
            std::ranges::find(references, linkend) != references.end())
            continue;
        references.push_back(linkend);
    }
}
} // namespace

std::vector<core::KernelOption> parse_kernel_option_screen(std::string_view text)
{
    std::vector<core::KernelOption> options;
    std::vector<Ancestor> ancestors;
    std::string comment;
    for (const std::string &raw : logical_lines(text))
    {
        const std::string_view line = trim(raw);
        if (line.empty())
        {
            comment.clear();
            continue;
        }
        if (line.front() == '#')
        {
            const std::string_view words = trim(line.substr(1));
            comment += (comment.empty() || words.empty() ? "" : " ") + std::string(words);
            continue;
        }
        const std::size_t indent = raw.find_first_not_of(" \t");
        const std::optional<LineMarker> marker = read_marker(line);
        const std::size_t prompt_column =
            std::min(raw.size(), raw.find_first_not_of(" \t", indent + (marker ? marker->end : 0)));
        std::string symbol;
        bool menu = false;
        const std::string_view prompt =
            strip_menu_arrow(split_symbol(line.substr(marker ? marker->end : 0), symbol), menu);
        pop_finished_ancestors(ancestors, indent, prompt_column, menu);

        const bool is_option = !symbol.empty() && marker && !marker->none;
        if (is_option)
        {
            core::KernelOption option;
            option.symbol = symbol;
            option.allowed = marker->allowed;
            option.value = marker->value;
            option.prompt = prompt;
            option.comment = comment;
            option.depends_on = optional_ancestor(ancestors);
            for (const Ancestor &ancestor : ancestors)
            {
                if (ancestor.menu)
                    option.menu_path.push_back(ancestor.prompt);
            }
            append_unique(options, {std::move(option)});
            comment.clear();
        }
        if (menu || is_option)
        {
            ancestors.push_back({.indent = indent,
                                 .prompt_column = prompt_column,
                                 .menu = menu,
                                 .prompt = std::string(prompt),
                                 .symbol = is_option ? symbol : std::string(),
                                 .allowed = is_option ? marker->allowed : std::uint8_t{0}});
        }
    }
    return options;
}

void extract_kernel_options(const pugi::xml_node &section, std::string_view init_system,
                            std::vector<core::KernelOption> &options,
                            std::vector<std::string> &references)
{
    const auto is_kernel_section = [](const pugi::xml_node &node)
    {
        return std::string_view(node.attribute("role").as_string()) == "kernel";
    };
    // A page of its own about the kernel configuration (BLFS "Configuring the
    // Linux Kernel for Wireless"), but not a page that builds something, such
    // as the base book's kernel page, whose screens list alternatives.
    const bool kernel_page =
        std::string_view(section.attribute("id").as_string()).ends_with("-kernel") &&
        !section.select_node(".//*[@role='installation']");
    if (is_kernel_section(section) || kernel_page)
    {
        read_kernel_section(section, init_system, options, references);
        return;
    }
    for (const pugi::xpath_node &found : section.select_nodes(".//*[@role='kernel']"))
    {
        const pugi::xml_node kernel_section = found.node();
        const std::string_view name = kernel_section.name();
        if (!name.starts_with("sect") || !DocBookXml::matches_revision(kernel_section, init_system))
            continue;
        read_kernel_section(kernel_section, init_system, options, references);
    }
}

void resolve_kernel_option_references(std::vector<core::PackageNode> &packages)
{
    std::unordered_map<std::string, std::vector<core::KernelOption>> by_id;
    for (const core::PackageNode &package : packages)
    {
        if (!package.kernel_options.empty())
            by_id.try_emplace(package.xml_id, package.kernel_options);
    }
    for (core::PackageNode &package : packages)
    {
        for (const std::string &reference : package.kernel_option_refs)
        {
            const auto found = by_id.find(reference);
            if (found == by_id.end() || reference == package.xml_id)
                continue;
            std::vector<core::KernelOption> copied = found->second;
            for (core::KernelOption &option : copied)
            {
                if (option.via.empty())
                    option.via = reference;
            }
            append_unique(package.kernel_options, std::move(copied));
        }
        package.kernel_option_refs.clear();
    }
}

} // namespace alfs::parser
