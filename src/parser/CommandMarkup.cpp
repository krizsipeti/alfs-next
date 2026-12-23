#include "alfs/parser/CommandMarkup.hpp"

#include "alfs/core/PlaceholderRules.hpp"
#include "alfs/core/ShellText.hpp"
#include "alfs/parser/BookArtifactHelpers.hpp"
#include "alfs/parser/DocBookXml.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::parser::command_markup
{
namespace
{
using core::CommandRole;
using docbook_xml::collect_text_recursive;
using docbook_xml::matches_revision;

/// @brief Trims leading and trailing ASCII whitespace.
///
/// @param text Input text.
/// @return Trimmed copy.
/// @throws None.
std::string trim_copy(std::string_view text)
{
    return book_artifact_helpers::trim_text(text);
}

/// @brief Maps a userinput `remap` value to a build-step role.
///
/// @param remap `remap` attribute such as `test`, `install`, or `configure`.
/// @return Matching role; anything else builds.
/// @throws None.
CommandRole map_remap_to_role(std::string_view remap)
{
    if (remap == "test")
        return CommandRole::Test;
    if (remap == "install")
        return CommandRole::Install;
    if (remap == "configure")
        return CommandRole::Configure;
    return CommandRole::Build;
}

/// @brief Returns one part of the configured locale for the BLFS shell-startup placeholders.
///
/// @param name `ll`, `CC`, `charmap`, or `@modifiers`.
/// @param locale Locale written as `ll_CC.charmap[@modifier]`.
/// @return The part, or no value when the locale lacks the `ll_CC.charmap` form.
/// @throws None.
std::optional<std::string> locale_part(std::string_view name, std::string_view locale)
{
    const std::size_t underscore = locale.find('_');
    const std::size_t dot = locale.find('.');
    if (underscore == std::string_view::npos || dot == std::string_view::npos || dot < underscore)
        return std::nullopt;
    const std::size_t at = std::min(locale.find('@'), locale.size());
    if (name == "ll")
        return std::string(locale.substr(0, underscore));
    if (name == "CC")
        return std::string(locale.substr(underscore + 1, dot - underscore - 1));
    if (name == "charmap")
        return std::string(locale.substr(dot + 1, at - dot - 1));
    if (name == "@modifiers" || name == "@modifier")
        return std::string(locale.substr(at));
    return std::nullopt;
}

/// @brief Removes the double quotes around a placeholder written as `"<name>"`.
///
/// @param inner Trimmed `<replaceable>` text; loses its quotes when they surround `<name>`.
/// @return True when the quotes were removed.
/// @throws None.
bool strip_placeholder_quotes(std::string &inner)
{
    if (inner.size() < 4 || inner.front() != '"' || inner.back() != '"' || inner[1] != '<' ||
        inner[inner.size() - 2] != '>')
        return false;
    inner = inner.substr(1, inner.size() - 2);
    return true;
}

/// @brief Returns the placeholder name of a `<replaceable>` text written as `<name>`.
///
/// @details Book text such as `<username>` (also `"<username>"`) asks the
/// reader for a value; unbracketed text (`eth0`, `Adwaita`, `$(nproc)`) is an
/// editable default that works as written. `username` and `user running
/// xorg` count as placeholders either way.
///
/// @param raw_inner Raw text inside `<replaceable>...</replaceable>`.
/// @return Placeholder name without brackets, or an empty string for a default value.
/// @throws None.
std::string replaceable_placeholder_name(std::string_view raw_inner)
{
    std::string inner = trim_copy(raw_inner);
    strip_placeholder_quotes(inner);
    if (inner.size() >= 2 && inner.front() == '<' && inner.back() == '>')
        return trim_copy(std::string_view(inner).substr(1, inner.size() - 2));
    std::string lower;
    lower.reserve(inner.size());
    for (const unsigned char ch : inner)
        lower.push_back(static_cast<char>(std::tolower(ch)));
    if (lower == "username" || lower == "user running xorg")
        return inner;
    return "";
}

/// @brief Returns the value the loader knows for a placeholder without asking the user.
///
/// @param name Placeholder name (without brackets) or default text.
/// @param values Configured paper size and locale.
/// @return Substituted value, or no value when the placeholder needs the user.
/// @throws None.
std::optional<std::string> builtin_placeholder_value(std::string_view name,
                                                     const PlaceholderValues &values)
{
    if (name == "paper_size")
        return values.paper_size.empty() ? std::string("A4") : values.paper_size;
    if (auto part = locale_part(name, values.locale))
        return part;
    if (name == "PREFIX")
        return std::string("/usr");
    if (name == "N" || name == "4")
        return std::string("4");
    if (core::is_password_placeholder(name))
        return std::string(core::kDefaultPlaceholderPassword);
    return std::nullopt;
}

/// @brief Returns the value the loader substitutes for a placeholder.
///
/// @param name Placeholder name (without brackets) or default text.
/// @param values Configured paper size, locale, and user values.
/// @return The non-empty user value of `<name>`, else the built-in value, else no value.
/// @throws None.
std::optional<std::string> known_placeholder_value(std::string_view name,
                                                   const PlaceholderValues &values)
{
    const auto user = values.replaceables.find("<" + std::string(name) + ">");
    if (user != values.replaceables.end() && !user->second.empty())
        return user->second;
    return builtin_placeholder_value(name, values);
}

/// @brief Returns a command's shell lines without the bodies of its here-documents.
///
/// @param command Rendered command block.
/// @return Trimmed, non-empty command lines.
/// @throws None.
std::vector<std::string> command_lines(std::string_view command)
{
    // The shared scanner finds here-documents: quoted `<<` and `(( a << b ))`
    // open none, and delimiters such as 'EOF-1' end them.
    const std::vector<core::ShellTextKind> kinds = core::classify_shell_text(command);
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start <= command.size())
    {
        const std::size_t end = std::min(command.find('\n', start), command.size());
        const bool body =
            start < command.size() && kinds[start] == core::ShellTextKind::HeredocBody;
        const std::string line = trim_copy(command.substr(start, end - start));
        start = end + 1;
        if (!body && !line.empty())
            lines.push_back(line);
    }
    return lines;
}

/// @brief Splits a shell line into whitespace-separated words, dropping quotes around them.
///
/// @param line One command line.
/// @return Words in order.
/// @throws None.
std::vector<std::string> shell_words(std::string_view line)
{
    std::vector<std::string> words;
    std::size_t position = 0;
    while (position < line.size())
    {
        while (position < line.size() &&
               std::isspace(static_cast<unsigned char>(line[position])) != 0)
            ++position;
        std::size_t end = position;
        while (end < line.size() && std::isspace(static_cast<unsigned char>(line[end])) == 0)
            ++end;
        if (end > position)
        {
            std::string word(line.substr(position, end - position));
            std::erase_if(word, [](char ch) { return ch == '\'' || ch == '"'; });
            words.push_back(std::move(word));
        }
        position = end;
    }
    return words;
}

/// @brief Returns the program name of a path such as `/usr/sbin/krb5kdc`.
///
/// @param word Command word.
/// @return Text after the last slash.
/// @throws None.
std::string_view program_name(std::string_view word)
{
    const std::size_t slash = word.rfind('/');
    return slash == std::string_view::npos ? word : word.substr(slash + 1);
}

/// @brief Tells whether one command line only works on the running system.
///
/// @param line Command line outside here-document bodies.
/// @return True for service control, network probes, database clients, and background daemons.
/// @throws None.
bool line_needs_running_system(std::string_view line)
{
    static constexpr std::array<std::string_view, 15> kProbes = {
        "xrandr",  "cvt",           "dig",     "klist",      "kinit",
        "ktutil",  "kadmin.local",  "krb5kdc", "ldapsearch", "glxinfo",
        "alsactl", "mariadb-admin", "ifup",    "ifdown",     "wineboot"};
    static constexpr std::array<std::string_view, 6> kDatabaseClients = {
        "createdb", "dropdb", "psql", "pg_ctl", "postgres", "mariadb"};
    static constexpr std::array<std::string_view, 10> kSystemctlRuntime = {
        "start",  "stop",      "restart",       "reload",        "try-restart",
        "status", "is-active", "daemon-reload", "daemon-reexec", "kill"};
    static constexpr std::array<std::string_view, 5> kInitActions = {"start", "stop", "restart",
                                                                     "reload", "status"};
    if (line.ends_with("&") && !line.ends_with("&&"))
        return true;
    const std::vector<std::string> words = shell_words(line);
    std::size_t first = 0;
    while (first < words.size() && words[first].find('=') != std::string::npos &&
           !words[first].starts_with("-"))
        ++first;
    if (first == words.size())
        return false;
    const std::string_view program = program_name(words[first]);
    if (std::ranges::find(kProbes, program) != kProbes.end() ||
        program == "dbus-update-activation-environment" ||
        std::ranges::find(kDatabaseClients, program) != kDatabaseClients.end())
        return true;
    if (program == "systemctl")
    {
        for (std::size_t index = first + 1; index < words.size(); ++index)
        {
            if (!words[index].starts_with("-"))
                return std::ranges::find(kSystemctlRuntime, words[index]) !=
                       kSystemctlRuntime.end();
        }
        return false;
    }
    if (words[first].starts_with("/etc/rc.d/init.d/"))
        return first + 1 < words.size() &&
               std::ranges::find(kInitActions, words[first + 1]) != kInitActions.end();
    // `su - postgres -c '/usr/bin/createdb test'` runs a database client.
    for (std::size_t index = first + 1; index + 1 < words.size(); ++index)
    {
        if (words[index] == "-c" &&
            std::ranges::find(kDatabaseClients, program_name(words[index + 1])) !=
                kDatabaseClients.end())
            return true;
    }
    return false;
}

/// @brief Tells whether a word is a plain account name.
///
/// @param word Shell word.
/// @return True for letters, digits, `_`, `.`, and `-`, starting with a letter or `_`.
/// @throws None.
bool is_account_name(std::string_view word)
{
    if (word.empty() ||
        (std::isalpha(static_cast<unsigned char>(word.front())) == 0 && word.front() != '_'))
        return false;
    return std::ranges::all_of(word,
                               [](char character)
                               {
                                   return std::isalnum(static_cast<unsigned char>(character)) !=
                                              0 ||
                                          character == '_' || character == '.' || character == '-';
                               });
}

/// @brief Tells whether a word is an option flag without a value, such as `-r` or `--remove`.
///
/// @param word Shell word.
/// @return True for a dash followed only by letters and dashes.
/// @throws None.
bool is_flag_word(std::string_view word)
{
    return word.size() > 1 && word.front() == '-' &&
           std::ranges::all_of(word.substr(1),
                               [](char character)
                               {
                                   return std::isalpha(static_cast<unsigned char>(character)) !=
                                              0 ||
                                          character == '-';
                               });
}

/// @brief Tells whether a word is a group of short options of `cp` or `mv` that asks before
///        overwriting.
///
/// @param word Shell word.
/// @return True for a dash followed only by letters, among them `i` and neither `S` nor
///         `t`, whose value may follow in the same word.
/// @throws None.
bool asks_before_overwriting(std::string_view word)
{
    if (word.size() < 2 || word.front() != '-' || word[1] == '-')
        return false;
    const std::string_view letters = word.substr(1);
    return std::ranges::all_of(
               letters, [](char character)
               { return std::isalpha(static_cast<unsigned char>(character)) != 0; }) &&
           letters.find('i') != std::string_view::npos &&
           letters.find_first_of("St") == std::string_view::npos;
}

/// @brief Tells whether a flag word gives an option, alone or in a group of short options.
///
/// @param word Flag word (is_flag_word()), such as `-r`, `-rf`, or `--remove`.
/// @param short_option Letter of the short option, such as `r`.
/// @param long_option Long option, such as `--remove`.
/// @return True when the word is the long option or a short-option group with the letter.
/// @throws None.
bool gives_option(std::string_view word, char short_option, std::string_view long_option)
{
    if (word.starts_with("--"))
        return word == long_option;
    return word.substr(1).find(short_option) != std::string_view::npos;
}

} // namespace

/// @brief Expands a DocBook <replaceable> placeholder into a safe shell value.
///
/// @details A placeholder written in double quotes keeps its quotes.
///
/// @param raw_inner Raw text inside `<replaceable>...</replaceable>`.
/// @param values Configured paper size, locale, and user values.
/// @return Known value, the default text, or the bare placeholder name.
/// @throws None.
std::string expand_replaceable_placeholder(std::string_view raw_inner,
                                           const PlaceholderValues &values)
{
    std::string inner = trim_copy(raw_inner);
    const bool quoted = strip_placeholder_quotes(inner);
    if (inner.size() >= 2 && inner.front() == '<' && inner.back() == '>')
        inner = trim_copy(inner.substr(1, inner.size() - 2));
    const std::string value = known_placeholder_value(inner, values).value_or(inner);
    return quoted ? "\"" + value + "\"" : value;
}

/// @brief Lists the placeholders of a command that ask the user for a value.
///
/// @details In a configuration section even an unbracketed default (an
/// interface such as `wlan0`, a theme name) is the reader's choice for
/// their machine, so it counts as well.
///
/// @param userinput `<userinput>` element of a command.
/// @param init_system Active init system filter.
/// @param values Configured paper size and locale.
/// @param configuration True for a command of a configuration section.
/// @return Placeholder names written as `<name>`, in document order, without repeats.
/// @throws None.
std::vector<std::string> user_placeholders(const pugi::xml_node &userinput,
                                           const std::string &init_system,
                                           const PlaceholderValues &values, bool configuration)
{
    std::vector<std::string> names;
    for (const pugi::xpath_node match : userinput.select_nodes(".//replaceable"))
    {
        if (!matches_revision(match.node(), init_system))
            continue;
        std::string inner;
        collect_text_recursive(match.node(), init_system, inner);
        std::string name = replaceable_placeholder_name(inner);
        if (name.empty() && configuration)
            name = trim_copy(inner);
        // A password has a default but is still the reader's value, so it is listed.
        if (name.empty() ||
            (builtin_placeholder_value(name, values) && !core::is_password_placeholder(name)))
            continue;
        std::string placeholder = "<" + name + ">";
        if (std::ranges::find(names, placeholder) == names.end())
            names.push_back(std::move(placeholder));
    }
    return names;
}

/// @brief Lists the placeholders of a command that still have no value.
///
/// @param userinput `<userinput>` element of a command.
/// @param init_system Active init system filter.
/// @param values Configured paper size, locale, and user values.
/// @param configuration True for a command of a configuration section.
/// @return Placeholder names written as `<name>`, in document order, without repeats.
/// @throws None.
std::vector<std::string> unresolved_placeholders(const pugi::xml_node &userinput,
                                                 const std::string &init_system,
                                                 const PlaceholderValues &values,
                                                 bool configuration)
{
    std::vector<std::string> names =
        user_placeholders(userinput, init_system, values, configuration);
    std::erase_if(names,
                  [&values](const std::string &name)
                  {
                      if (core::is_password_placeholder(name))
                          return true; // the default password fills it
                      const auto user = values.replaceables.find(name);
                      return user != values.replaceables.end() && !user->second.empty();
                  });
    return names;
}

/// @brief Tells whether a configuration command only works on the running system.
///
/// @details Starting or querying services, display and network kProbes,
/// database clients, and background daemons cannot run in the build
/// sandbox. `systemctl enable` and similar unit-file changes work offline
/// and are kept.
///
/// @param command Rendered command block.
/// @return True when a command line needs a booted system.
/// @throws None.
bool needs_running_system(std::string_view command)
{
    const std::vector<std::string> lines = command_lines(command);
    return std::ranges::any_of(lines, [](const std::string &line)
                               { return line_needs_running_system(line); });
}

/// @brief Tells whether a command asks for a password on the terminal.
///
/// @param command Rendered command block.
/// @return True for a `kdb5_util create` or `kdb5_util stash` line without `-P`.
/// @throws None.
bool prompts_for_password(std::string_view command)
{
    const std::vector<std::string> lines = command_lines(command);
    return std::ranges::any_of(lines,
                               [](const std::string &line)
                               {
                                   const std::vector<std::string> words = shell_words(line);
                                   if (words.empty() || program_name(words[0]) != "kdb5_util")
                                       return false;
                                   const bool creates = std::ranges::any_of(
                                       words, [](const std::string &word)
                                       { return word == "create" || word == "stash"; });
                                   return creates && std::ranges::find(words, "-P") == words.end();
                               });
}

/// @brief Tells whether a configuration command writes a user's home directory.
///
/// @details Book text such as `~/.xinitrc` targets the reader's own account,
/// which does not exist while the system is built.
///
/// @param command Rendered command block.
/// @return True when a command line (not a here-document body) uses `~/` or `$HOME`.
/// @throws None.
bool writes_user_home(std::string_view command)
{
    const std::vector<std::string> lines = command_lines(command);
    return std::ranges::any_of(
        lines,
        [](const std::string &line)
        {
            if (line.find("$HOME") != std::string::npos ||
                line.find("${HOME}") != std::string::npos)
                return true;
            for (std::size_t tilde = line.find('~'); tilde != std::string::npos;
                 tilde = line.find('~', tilde + 1))
            {
                const bool word_start =
                    tilde == 0 || std::isspace(static_cast<unsigned char>(line[tilde - 1])) != 0 ||
                    std::string_view("=>'\"").find(line[tilde - 1]) != std::string_view::npos;
                const bool path = tilde + 1 == line.size() || line[tilde + 1] == '/' ||
                                  std::isspace(static_cast<unsigned char>(line[tilde + 1])) != 0;
                if (word_start && path)
                    return true;
            }
            return false;
        });
}

/// @brief Tells whether a command installs a boot script or unit from the shared tarball.
///
/// @details Those `make install-*` commands run from the blfs-bootscripts or
/// blfs-systemd-units tree and are added by the init-script handling.
///
/// @param command Rendered command block.
/// @return True for a `make install-*` command line.
/// @throws None.
bool installs_init_unit(std::string_view command)
{
    const std::vector<std::string> lines = command_lines(command);
    return std::ranges::any_of(lines,
                               [](const std::string &line)
                               {
                                   const std::vector<std::string> words = shell_words(line);
                                   return words.size() >= 2 && words[0] == "make" &&
                                          words[1].starts_with("install-");
                               });
}

/// @brief Lets an account removal run again once the account is gone, and in a rootless build.
///
/// @details Only a command of plain words is rewritten: any quote, operator,
/// expansion, redirection, or second line keeps the command as the book
/// wrote it, and so does an option with a value. A removal of the home
/// directory (`-r`, `--remove`) that is not forced yet gets `--force` right
/// after the program name.
///
/// @param command Rendered command block.
/// @return The guarded command, or `command` as it is.
/// @throws None.
std::string guard_account_removal(std::string_view command)
{
    const std::string trimmed = trim_copy(command);
    if (trimmed.find_first_of("\n;&|<>$`'\"\\(){}[]*?#~=") != std::string::npos)
        return std::string(command);
    const std::vector<std::string> words = shell_words(trimmed);
    if (words.size() < 2 || program_name(words.front()) != "userdel" ||
        !is_account_name(words.back()))
        return std::string(command);
    bool removes_home = false;
    bool forced = false;
    for (std::size_t index = 1; index + 1 < words.size(); ++index)
    {
        if (!is_flag_word(words[index]))
            return std::string(command);
        removes_home = removes_home || gives_option(words[index], 'r', "--remove");
        forced = forced || gives_option(words[index], 'f', "--force");
    }
    std::string removal = trimmed;
    if (removes_home && !forced)
        removal.insert(words.front().size(), " --force");
    return "if id -u " + words.back() + " >/dev/null 2>&1; then " + removal + "; fi";
}

/// @brief Lets a copy or move overwrite its destination without asking.
///
/// @details Only a command of plain words is rewritten, as in
/// guard_account_removal(), and its words are joined with single spaces. A
/// group of short options loses its `i` (asks_before_overwriting()), and a
/// group that held only `i` is dropped; `--interactive` and the words after
/// `--` stay.
///
/// @param command Rendered command block.
/// @return The command without the overwrite question, or `command` as it is.
/// @throws None.
std::string drop_overwrite_prompt(std::string_view command)
{
    const std::string trimmed = trim_copy(command);
    if (trimmed.find_first_of("\n;&|<>$`'\"\\(){}[]*?#~=") != std::string::npos)
        return std::string(command);
    const std::vector<std::string> words = shell_words(trimmed);
    if (words.size() < 3 ||
        (program_name(words.front()) != "cp" && program_name(words.front()) != "mv"))
        return std::string(command);
    std::string rewritten = words.front();
    bool changed = false;
    bool options = true;
    for (std::size_t index = 1; index < words.size(); ++index)
    {
        std::string word = words[index];
        options = options && word != "--";
        if (options && asks_before_overwriting(word))
        {
            std::erase(word, 'i');
            changed = true;
            if (word == "-")
                continue;
        }
        rewritten += " " + word;
    }
    return changed ? rewritten : std::string(command);
}

/// @brief Tells whether a `<screen>` command is never part of a build.
///
/// @details `role="nodump"` (on the screen or its userinput; SLFS also spells
/// it `remap="nodump"`) marks text for the reader. `remap="doc"` builds
/// optional documentation that needs extra tools (doxygen, texlive); jhalfs
/// leaves it out unless asked as well.
///
/// @param userinput `<userinput>` element of the command.
/// @return True when the command is skipped.
/// @throws None.
bool skips_screen(const pugi::xml_node &userinput)
{
    const pugi::xml_node screen = userinput.parent();
    for (const pugi::xml_node &element : {screen, userinput})
    {
        if (std::string_view(element.attribute("role").as_string()) == "nodump" ||
            std::string_view(element.attribute("remap").as_string()) == "nodump")
            return true;
    }
    return std::string_view(screen.attribute("remap").as_string()) == "doc";
}

/// @brief Returns the build role of a command from its userinput or screen markup.
///
/// @details BLFS-style books mark test commands on the screen
/// (`<screen remap="test">` or `role="test"`); LFS marks the userinput.
///
/// @param userinput `<userinput>` element of the command.
/// @return Command role.
/// @throws None.
CommandRole screen_command_role(const pugi::xml_node &userinput)
{
    const std::string_view remap = userinput.attribute("remap").as_string();
    if (!remap.empty())
        return map_remap_to_role(remap);
    const pugi::xml_node screen = userinput.parent();
    if (std::string_view(screen.attribute("remap").as_string()) == "test" ||
        std::string_view(screen.attribute("role").as_string()) == "test")
        return CommandRole::Test;
    return CommandRole::Build;
}

} // namespace alfs::parser::command_markup
