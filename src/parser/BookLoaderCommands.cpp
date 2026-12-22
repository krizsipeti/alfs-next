#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/PlaceholderRules.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/BookArtifactHelpers.hpp"
#include "alfs/parser/BookLoader.hpp"
#include "alfs/parser/BootstrapSetup.hpp"
#include "alfs/parser/CommandMarkup.hpp"
#include "alfs/parser/DocBookXml.hpp"
#include "alfs/parser/EntityResolver.hpp"

#include <pugixml.hpp>
#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fnmatch.h>

#include "BookLoaderDetail.hpp"

namespace alfs::parser
{
using namespace alfs::core;

namespace
{
using command_markup::expand_replaceable_placeholder;
using command_markup::installs_init_unit;
using command_markup::needs_running_system;
using command_markup::PlaceholderValues;
using command_markup::prompts_for_password;
using command_markup::screen_command_role;
using command_markup::skips_screen;
using command_markup::unresolved_placeholders;
using command_markup::user_placeholders;
using command_markup::writes_user_home;
using docbook_xml::collect_text_recursive;
using docbook_xml::matches_revision;
} // namespace
using namespace detail;

namespace
{
/// @brief Trims leading and trailing ASCII whitespace from a string_view.
///
/// @param sv Input string view.
/// @return Trimmed copy.
/// @throws None.
std::string trim_copy(std::string_view sv)
{
    std::size_t first = 0;
    while (first < sv.size() && std::isspace(static_cast<unsigned char>(sv[first])) != 0)
        ++first;
    std::size_t last = sv.size();
    while (last > first && std::isspace(static_cast<unsigned char>(sv[last - 1])) != 0)
        --last;
    return std::string(sv.substr(first, last - first));
}

/// @brief Tells whether a command sits in a boot-script or systemd-unit subsection.
///
/// @details Such subsections are merged into their package by the
/// init-script handling, so a configuration section does not repeat them.
///
/// @param userinput `<userinput>` element of the command.
/// @param scope Section the commands are collected from.
/// @param init_system Active init system filter.
/// @return True when a subsection between the command and `scope` installs an init script.
/// @throws None.
bool is_in_init_script_section(const pugi::xml_node &userinput, const pugi::xml_node &scope,
                               std::string_view init_system)
{
    for (pugi::xml_node current = userinput.parent(); !current.empty() && current != scope;
         current = current.parent())
    {
        std::string source_page;
        if (is_section_element(current.name()) && !current.attribute("id").empty() &&
            is_init_script_section(current, init_system, source_page))
            return true;
    }
    return false;
}

/// @brief Recursively collects `<userinput>` text while expanding `<replaceable>` nodes.
///
/// @param node Current XML node.
/// @param init_system Active init system filter.
/// @param values Configured paper size, locale, and user placeholder values.
/// @param out Output string buffer.
/// @throws None.
void collect_userinput_text(const pugi::xml_node &node, const std::string &init_system,
                            const PlaceholderValues &values, std::string &out)
{
    for (const pugi::xml_node child : node.children())
    {
        if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata)
        {
            out += child.value();
            continue;
        }
        if (child.type() != pugi::node_element)
            continue;
        if (!matches_revision(child, init_system))
            continue;
        const std::string_view name = child.name();
        if (docbook_xml::is_admonition_element(name))
            continue;
        if (name == "replaceable")
        {
            std::string inner;
            collect_text_recursive(child, init_system, inner);
            out += expand_replaceable_placeholder(inner, values);
            continue;
        }
        collect_userinput_text(child, init_system, values, out);
    }
}

/// @brief A `<userinput>` with prompts: the command before them and the answers typed.
struct PromptedUserinput
{
    /// @brief Text before the first prompt.
    std::string command_part;
    /// @brief Each prompt's text with the response that follows it.
    std::vector<std::pair<std::string, std::string>> prompt_responses;
};

/// @brief Splits a `<userinput>` with prompts into its command and the responses to each prompt.
///
/// @param ui_node `<userinput>` element with at least one active prompt.
/// @param init_system Active init system filter.
/// @param values Configured paper size, locale, and user placeholder values.
/// @return The text before the first prompt and every prompt with the text after it.
/// @throws std::bad_alloc If the text cannot grow.
PromptedUserinput split_prompted_userinput(const pugi::xml_node &ui_node,
                                           const std::string &init_system,
                                           const PlaceholderValues &values)
{
    std::string command_part;
    std::vector<std::pair<std::string, std::string>> prompt_responses;
    bool seen_prompt = false;

    for (const pugi::xml_node child : ui_node.children())
    {
        if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata)
        {
            if (!seen_prompt)
                command_part += child.value();
            else
                prompt_responses.back().second += child.value();
            continue;
        }
        if (child.type() != pugi::node_element || !matches_revision(child, init_system) ||
            // NOLINTNEXTLINE(readability-suspicious-call-argument): node, then stop_at.
            docbook_xml::is_in_admonition(child, ui_node))
            continue;

        const std::string_view name = child.name();
        if (name == "prompt")
        {
            seen_prompt = true;
            std::string prompt_text;
            collect_text_recursive(child, init_system, prompt_text);
            prompt_responses.emplace_back(std::move(prompt_text), std::string{});
        }
        else
        {
            std::string piece;
            if (name == "replaceable")
            {
                std::string inner;
                collect_text_recursive(child, init_system, inner);
                piece = expand_replaceable_placeholder(inner, values);
            }
            else
            {
                collect_userinput_text(child, init_system, values, piece);
            }
            if (!seen_prompt)
                command_part += piece;
            else
                prompt_responses.back().second += piece;
        }
    }
    return PromptedUserinput{.command_part = std::move(command_part),
                             .prompt_responses = std::move(prompt_responses)};
}

/// @brief Writes a prompted command as a here-document that answers its prompts.
///
/// @details An empty response to a password or passphrase prompt is the
/// `<password>` placeholder's value (or the default placeholder password).
///
/// @param command_part The command, without trailing white space.
/// @param prompt_responses Each prompt's text with the response that follows it.
/// @param values Configured placeholder values.
/// @return `command << "ALFS_PROMPT_EOF"` with one line per response.
/// @throws std::bad_alloc If the text cannot grow.
std::string
prompt_here_document(const std::string &command_part,
                     const std::vector<std::pair<std::string, std::string>> &prompt_responses,
                     const PlaceholderValues &values)
{
    std::string out = command_part + " << \"ALFS_PROMPT_EOF\"\n";
    for (const auto &[prompt_text, raw_resp] : prompt_responses)
    {
        std::string resp = trim_copy(raw_resp);
        if (resp.empty())
        {
            std::string lower_prompt;
            lower_prompt.reserve(prompt_text.size());
            for (const unsigned char ch : prompt_text)
                lower_prompt.push_back(static_cast<char>(std::tolower(ch)));
            if (lower_prompt.find("password") != std::string::npos ||
                lower_prompt.find("passphrase") != std::string::npos)
            {
                // The same value as a `<password>` placeholder.
                const auto configured = values.replaceables.find("<password>");
                resp = configured != values.replaceables.end() && !configured->second.empty()
                           ? configured->second
                           : std::string(core::kDefaultPlaceholderPassword);
            }
        }
        out += resp + "\n";
    }
    out += "ALFS_PROMPT_EOF";
    return out;
}
} // namespace

namespace detail
{
std::string render_userinput_commands(const pugi::xml_node &ui_node, const std::string &init_system,
                                      const PlaceholderValues &values)
{
    bool has_prompt = false;
    for (const pugi::xpath_node &p : ui_node.select_nodes(".//prompt"))
    {
        if (matches_revision(p.node(), init_system) &&
            !docbook_xml::is_in_admonition(p.node(), ui_node))
        {
            has_prompt = true;
            break;
        }
    }
    if (!has_prompt)
    {
        std::string cmd_block;
        collect_userinput_text(ui_node, init_system, values, cmd_block);
        return cmd_block;
    }

    auto [command_part, prompt_responses] = split_prompted_userinput(ui_node, init_system, values);
    while (!command_part.empty() && (command_part.back() == '\n' || command_part.back() == '\r' ||
                                     command_part.back() == ' ' || command_part.back() == '\t'))
    {
        command_part.pop_back();
    }
    // Prompts without a command before them continue an interactive program
    // started in an earlier screen (`kadmin.local`); alone they run nothing.
    if (trim_copy(command_part).empty())
        return "";

    return prompt_here_document(command_part, prompt_responses, values);
}
} // namespace detail

namespace
{
/// @brief Finds the first unexpanded non-predefined XML entity reference in a command.
///
/// @param command Rendered shell command block to validate.
/// @return Entity reference such as `&version;`, or no value when none remain.
/// @throws None.
[[nodiscard]] std::optional<std::string> find_unexpanded_entity(std::string_view command)
{
    // Hand-written scanner for &([A-Za-z][A-Za-z0-9._-]*); -- this runs
    // on every rendered command block, where std::regex dominated.
    const auto is_name_character = [](char character)
    {
        return std::isalnum(static_cast<unsigned char>(character)) != 0 || character == '.' ||
               character == '_' || character == '-';
    };
    std::size_t position = command.find('&');
    while (position != std::string_view::npos)
    {
        std::size_t name_end = position + 1;
        if (name_end < command.size() &&
            std::isalpha(static_cast<unsigned char>(command[name_end])) != 0)
        {
            while (name_end < command.size() && is_name_character(command[name_end]))
            {
                ++name_end;
            }
            if (name_end < command.size() && command[name_end] == ';')
            {
                const std::string_view name = command.substr(position + 1, name_end - position - 1);
                if (name != "amp" && name != "lt" && name != "gt" && name != "quot" &&
                    name != "apos")
                {
                    return std::string(command.substr(position, name_end + 1 - position));
                }
                position = command.find('&', name_end + 1);
                continue;
            }
        }
        position = command.find('&', position + 1);
    }
    return std::nullopt;
}

/// @brief Adds a `localedef` line for the target locale to the book's minimal locale list.
///
/// @details A locale such as `hu_HU.UTF-8` or `de_DE.UTF-8@euro` becomes
/// `localedef -i hu_HU -f UTF-8 hu_HU.UTF-8`. Locales without a character
/// set (`C`, `POSIX`), with unexpected characters, or already in the list
/// are left out.
///
/// @param commands The book's `localedef` lines; receives the new line.
/// @param locale Target locale.
/// @throws None.
void append_target_localedef(std::string &commands, const std::string &locale)
{
    if (locale.empty() ||
        std::ranges::any_of(
            locale, [](unsigned char ch)
            { return !std::isalnum(ch) && ch != '_' && ch != '.' && ch != '@' && ch != '-'; }))
    {
        return;
    }
    const std::size_t dot = locale.find('.');
    if (dot == std::string::npos || dot == 0)
    {
        return;
    }
    const std::size_t at = locale.find('@', dot);
    std::string charmap = locale.substr(dot + 1, at == std::string::npos ? at : at - dot - 1);
    const std::string modifier = at == std::string::npos ? "" : locale.substr(at);
    std::string upper = charmap;
    std::ranges::transform(upper, upper.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
    if (upper == "UTF8" || upper == "UTF-8")
    {
        charmap = "UTF-8";
    }
    if (charmap.empty())
    {
        return;
    }
    std::istringstream lines(commands);
    for (std::string line; std::getline(lines, line);)
    {
        if (line.ends_with(" " + locale))
        {
            return;
        }
    }
    if (!commands.empty() && commands.back() != '\n')
    {
        commands.push_back('\n');
    }
    commands +=
        "localedef -i " + locale.substr(0, dot) + modifier + " -f " + charmap + " " + locale;
}

/// @brief Tells whether a command text stops in the middle of a shell command.
///
/// @details True when it ends with a line continuation (`\`) or with `&&`,
/// `||`, or `|`, so the next part of its `<screen>` completes it.
///
/// @param command Rendered command text.
/// @return True when the command is unfinished.
/// @throws None.
[[nodiscard]] bool continues_command(std::string_view command)
{
    const std::size_t end = command.find_last_not_of(" \t\r\n");
    if (end == std::string_view::npos)
        return false;
    const std::string_view text = command.substr(0, end + 1);
    return text.ends_with('\\') || text.ends_with("&&") || text.ends_with("||") ||
           text.ends_with('|');
}

/// @brief Returns the delimiter when a command ends with an unclosed heredoc header.
///
/// @details Recognizes `<< DELIM`, `<< "DELIM"`, `<< 'DELIM'`, and `<<- DELIM` on
/// the last non-empty line when no closing line follows inside the same block.
///
/// @param command Rendered command text.
/// @return Unquoted heredoc delimiter, or `std::nullopt`.
/// @throws None.
[[nodiscard]] std::optional<std::string> unclosed_heredoc_delimiter(std::string_view command)
{
    const std::size_t end = command.find_last_not_of(" \t\r\n");
    if (end == std::string_view::npos)
        return std::nullopt;
    const std::size_t line_start = command.rfind('\n', end);
    const std::string_view last_line = line_start == std::string_view::npos
                                           ? command.substr(0, end + 1)
                                           : command.substr(line_start + 1, end - line_start);
    const std::size_t heredoc = last_line.rfind("<<");
    if (heredoc == std::string_view::npos || (heredoc > 0 && last_line[heredoc - 1] == '<'))
        return std::nullopt;
    std::string_view rest = last_line.substr(heredoc + 2);
    if (!rest.empty() && rest.front() == '-')
        rest.remove_prefix(1);
    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t'))
        rest.remove_prefix(1);
    if (rest.empty() || rest.front() == '<')
        return std::nullopt;
    char quote = '\0';
    if (rest.front() == '"' || rest.front() == '\'')
    {
        quote = rest.front();
        rest.remove_prefix(1);
        const std::size_t close = rest.find(quote);
        if (close == std::string_view::npos)
            return std::nullopt;
        rest = rest.substr(0, close);
    }
    else
    {
        const std::size_t space = rest.find_first_of(" \t;&|)");
        if (space != std::string_view::npos)
            rest = rest.substr(0, space);
    }
    if (rest.empty())
        return std::nullopt;
    return std::string(rest);
}

/// @brief Completes a heredoc whose body was placed outside `<userinput>` in `<screen>`.
///
/// @details Some BLFS pages (such as `bluez`) put `cat > file << "EOF"` inside
/// `<userinput>` and the `<literal>` body plus `EOF` in following siblings of
/// the same `<screen>`. Without those siblings, bash fails on an unclosed
/// heredoc.
///
/// @param userinput `<userinput>` node just rendered.
/// @param init_system Active init system (`systemd` or `sysv`).
/// @param values Configured placeholder values.
/// @param command Rendered command text to complete in place.
/// @throws None.
void complete_screen_heredoc(const pugi::xml_node &userinput, const std::string &init_system,
                             const PlaceholderValues &values, std::string &command)
{
    const std::optional<std::string> delimiter = unclosed_heredoc_delimiter(command);
    if (!delimiter)
        return;
    std::string trailing;
    for (pugi::xml_node sibling = userinput.next_sibling(); !sibling.empty();
         sibling = sibling.next_sibling())
    {
        if (sibling.type() == pugi::node_element && std::string_view(sibling.name()) == "userinput")
            break;
        if (sibling.type() == pugi::node_pcdata || sibling.type() == pugi::node_cdata)
        {
            trailing += sibling.value();
        }
        else if (sibling.type() == pugi::node_element && matches_revision(sibling, init_system))
        {
            collect_userinput_text(sibling, init_system, values, trailing);
        }
    }
    std::size_t cursor = 0;
    while (cursor < trailing.size())
    {
        const std::size_t newline = trailing.find('\n', cursor);
        const std::size_t line_end = newline == std::string::npos ? trailing.size() : newline;
        std::string_view line(trailing.data() + cursor, line_end - cursor);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            line.remove_suffix(1);
        if (line == *delimiter)
        {
            std::string_view body(trailing.data(), line_end);
            while (!body.empty() && (body.front() == '\n' || body.front() == '\r'))
                body.remove_prefix(1);
            if (!command.empty() && command.back() != '\n')
                command.push_back('\n');
            command.append(body);
            return;
        }
        if (newline == std::string::npos)
            break;
        cursor = newline + 1;
    }
}
} // namespace

/// @brief Collects the build steps of one installation, prefix, or configuration section.
///
/// @details Configuration commands that need a booted system, a user's home,
/// a password typed on the terminal, or the shared boot-script tarball stay
/// out, and so do commands with placeholders that have no value (those are
/// recorded in `node`). Consecutive `<userinput>` elements within the same
/// `<screen>` are merged into one step when the preceding command ends with a
/// continuation (`\`, `&&`, `||`, or `|`).
///
/// @param scope Section whose `<screen><userinput>` commands are read.
/// @param command_prefix Text put before every command (such as a `cd`).
/// @param node Package being parsed; receives placeholders that need the user.
/// @return Steps in document order.
/// @throws std::runtime_error If a command contains an unexpanded entity.
std::vector<BuildStep> BookLoader::collect_section_steps(const pugi::xml_node &scope,
                                                         const std::string &command_prefix,
                                                         PackageNode &node) const
{
    const bool configuration =
        policy_->canonical_section_role(scope.attribute("role").as_string()) == "configuration";
    std::string scope_init_page;
    const bool init_scope = is_init_script_section(scope, init_system_, scope_init_page);
    std::vector<BuildStep> steps;
    pugi::xml_node last_screen;
    for (const pugi::xpath_node match : scope.select_nodes(".//screen/userinput"))
    {
        const pugi::xml_node userinput = match.node();
        if (skips_command(userinput, scope, configuration, node))
            continue;
        BuildStep step = render_step(userinput, configuration, node);
        // One <screen> may split a command into revision-specific <userinput>
        // parts ("... \" / "-D systemd=disabled \" / ".. && ninja"): a part
        // that continues the previous one belongs to the same step.
        if (!steps.empty() && userinput.parent() == last_screen &&
            continues_command(steps.back().commands.front()) && !step.commands.front().empty())
        {
            std::string &previous = steps.back().commands.front();
            const std::string &part = step.commands.front();
            previous += (part.front() == '\n' ? "" : "\n") + part;
            continue;
        }
        const std::string &command = step.commands.front();
        // Configuration meant for a booted system, a user account, or a
        // person at the terminal, and boot-script installs (added by the
        // init-script handling), stay out.
        if (configuration &&
            (needs_running_system(command) || writes_user_home(command) ||
             prompts_for_password(command) ||
             (!init_scope && (installs_init_unit(command) ||
                              is_in_init_script_section(userinput, scope, init_system_)))))
            continue;
        if (command.empty() || records_placeholders(userinput, configuration, node))
            continue;
        step.commands.front() = command_prefix + step.commands.front();
        steps.push_back(std::move(step));
        last_screen = userinput.parent();
    }
    return steps;
}

/// @brief Tells whether a command is left out before it is rendered.
///
/// @details A minimal locale set swaps glibc's full locale install for the
/// book's (nodump) test list.
///
/// @param userinput `<userinput>` element of the command.
/// @param scope Section the commands are collected from.
/// @param configuration True when `scope` is a configuration section.
/// @param node Package being parsed.
/// @return True for inactive, reader-only, documentation, example, or unwanted locale commands.
/// @throws None.
bool BookLoader::skips_command(const pugi::xml_node &userinput, const pugi::xml_node &scope,
                               bool configuration, const PackageNode &node) const
{
    const std::string_view remap = userinput.attribute("remap").as_string();
    const bool minimal_locales = locales_.set == "minimal";
    const bool wanted_locale_list = minimal_locales && remap == "locale-test";
    return !matches_revision(userinput, init_system_) ||
           (!wanted_locale_list && skips_screen(userinput)) ||
           (configuration && (policy_->skips_configuration_example(node.xml_id) ||
                              is_in_configuration_example(userinput, scope))) ||
           (minimal_locales && remap == "locale-full");
}

/// @brief Renders one command into a build step without the section prefix.
///
/// @details Tests are failure-tolerant, and so are companion-book
/// configuration commands. A bare "grep ... *.log" only inspects test-suite
/// logs (for example "grep -A9 summary *make_check.log" in the Xorg pages);
/// before any test ran it exits non-zero, so it becomes a tolerant test.
///
/// @param userinput `<userinput>` element of the command.
/// @param configuration True for a configuration-section command.
/// @param node Package being parsed (for error messages).
/// @return Step with one command, possibly empty.
/// @throws std::runtime_error If the command contains an unexpanded entity.
BuildStep BookLoader::render_step(const pugi::xml_node &userinput, bool configuration,
                                  const PackageNode &node) const
{
    BuildStep step;
    step.role = screen_command_role(userinput);
    step.allow_failure =
        step.role == CommandRole::Test || (configuration && !policy_->strict_configuration());
    std::string command = render_userinput_commands(userinput, init_system_, placeholder_values());
    complete_screen_heredoc(userinput, init_system_, placeholder_values(), command);
    replace_all(command, "<paper_size>", paper_size_.empty() ? "A4" : paper_size_);
    replace_all(command, "<PREFIX>", "/usr");
    if (const auto unexpanded = find_unexpanded_entity(command))
        throw std::runtime_error("Unexpanded XML entity '" + *unexpanded +
                                 "' in build command for " + node.node_id + ".");
    if (locales_.set == "minimal" &&
        std::string_view(userinput.attribute("remap").as_string()) == "locale-test")
        append_target_localedef(command, locales_.locale);

    static const std::regex test_log_inspection(R"(^\s*grep\s[^\n|;&]*\.log\s*$)");
    const std::size_t first_word = command.find_first_not_of(" \t\n\v\f\r");
    if (first_word != std::string::npos && command.compare(first_word, 4, "grep") == 0 &&
        std::regex_match(command, test_log_inspection))
    {
        step.role = CommandRole::Test;
        step.allow_failure = true;
    }
    step.commands.push_back(std::move(command));
    return step;
}

/// @brief Tells whether a command lies in a subsection the policy marks as an example.
///
/// @param userinput `<userinput>` element of the command.
/// @param scope Section the commands are collected from.
/// @return True when a section between the command and `scope` (inclusive) is an example.
/// @throws None.
bool BookLoader::is_in_configuration_example(const pugi::xml_node &userinput,
                                             const pugi::xml_node &scope) const
{
    for (pugi::xml_node current = userinput.parent(); !current.empty(); current = current.parent())
    {
        if (is_section_element(current.name()) &&
            policy_->skips_configuration_example(current.attribute("id").as_string()))
            return true;
        if (current == scope)
            break;
    }
    return false;
}

/// @brief Returns the values the loader substitutes for book placeholders.
///
/// @return Paper size, locale, and the user values of the loader.
/// @throws None.
PlaceholderValues BookLoader::placeholder_values() const
{
    return {.paper_size = paper_size_, .locale = locales_.locale, .replaceables = replaceables_};
}

/// @brief Records the placeholders of a command that ask the user for a value.
///
/// @details A command with a placeholder that has no value (for example
/// `usermod -a -G lpadmin <username>` without a configured user name) is
/// left out and reported in the plan, unless the policy says the runner
/// writes that file itself (the LFS /etc/localtime link). Every placeholder
/// the runner does not write is listed in `user_placeholders` for the
/// configurator, filled or not.
///
/// @param userinput `<userinput>` element of the command.
/// @param configuration True for a configuration-section command.
/// @param node Package being parsed; receives the placeholders.
/// @return True when a placeholder has no value and the command must be left out.
/// @throws None.
bool BookLoader::records_placeholders(const pugi::xml_node &userinput, bool configuration,
                                      PackageNode &node) const
{
    const PlaceholderValues values = placeholder_values();
    const auto add = [](std::vector<std::string> &list, const std::string &placeholder)
    {
        if (std::ranges::find(list, placeholder) == list.end())
            list.push_back(placeholder);
    };
    for (const std::string &placeholder :
         user_placeholders(userinput, init_system_, values, configuration))
    {
        if (!policy_->runner_fills_placeholder(placeholder))
            add(node.user_placeholders, placeholder);
    }
    const std::vector<std::string> unresolved =
        unresolved_placeholders(userinput, init_system_, values, configuration);
    for (const std::string &placeholder : unresolved)
    {
        if (!policy_->runner_fills_placeholder(placeholder))
            add(node.manual_placeholders, placeholder);
    }
    return !unresolved.empty();
}

} // namespace alfs::parser
