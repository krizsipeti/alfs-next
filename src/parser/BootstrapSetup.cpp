#include "alfs/parser/BootstrapSetup.hpp"

#include "alfs/core/ArchRules.hpp"
#include "alfs/parser/BookArtifactHelpers.hpp"
#include "alfs/parser/DocBookXml.hpp"
#include "alfs/parser/EntityResolver.hpp"

#include <pugixml.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::parser::bootstrap_setup
{
namespace
{
/// @brief Replaces every occurrence of text in place.
/// @param text Text to modify.
/// @param search Text to find.
/// @param replacement Replacement text.
/// @throws None.
void replace_all(std::string &text, std::string_view search, std::string_view replacement)
{
    std::size_t position = 0;
    while ((position = text.find(search, position)) != std::string::npos)
    {
        text.replace(position, search.size(), replacement);
        position += replacement.size();
    }
}

/// @brief Quotes a literal argument for use in a POSIX shell command.
///
/// @param value Untrusted argument text to quote.
/// @return A single-quoted shell representation.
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

/// @brief Creates a shell command that records an ownership override by account name.
///
/// @param path In-chroot path whose ownership must be preserved in the artifact.
/// @param owner Optional passwd account name supplying the UID.
/// @param group Optional group name supplying the GID.
/// @return Shell commands that merge unspecified IDs and append one TSV entry.
/// @throws None.
std::string ownership_record_command(std::string_view path, const std::optional<std::string> &owner,
                                     const std::optional<std::string> &group)
{
    std::filesystem::path in_chroot_path(path);
    if (!in_chroot_path.is_absolute())
        in_chroot_path = std::filesystem::path("/") / in_chroot_path;
    in_chroot_path = in_chroot_path.lexically_normal();
    const std::string normalized_path = in_chroot_path.generic_string();
    const std::string quoted_path = shell_quote(normalized_path);
    std::ostringstream command;
    command << "if [ -n \"${ALFS_OWNERSHIP_LOG:-}\" ]; then\n"
            << "  _alfs_ownership_uid=$(awk -F '\\t' -v path=" << quoted_path
            << " '$1 == path { value = $2 } END { if (value == \"\") value = 0; print value }' "
               "\"$ALFS_OWNERSHIP_LOG\")\n"
            << "  _alfs_ownership_gid=$(awk -F '\\t' -v path=" << quoted_path
            << " '$1 == path { value = $3 } END { if (value == \"\") value = 0; print value }' "
               "\"$ALFS_OWNERSHIP_LOG\")\n";
    if (owner)
    {
        command << "  _alfs_ownership_uid=$(awk -F: -v account=" << shell_quote(*owner)
                << " '$1 == account { print $3; exit }' /etc/passwd)\n"
                << "  if [ -z \"$_alfs_ownership_uid\" ]; then "
                   "echo \"Unable to resolve Chapter 7 owner\" >&2; "
                   "exit 1; fi\n";
    }
    if (group)
    {
        command << "  _alfs_ownership_gid=$(awk -F: -v account=" << shell_quote(*group)
                << " '$1 == account { print $3; exit }' /etc/group)\n"
                << "  if [ -z \"$_alfs_ownership_gid\" ]; then "
                   "echo \"Unable to resolve Chapter 7 group\" >&2; "
                   "exit 1; fi\n";
    }
    command << R"(  printf '%s\t%s\t%s\n' )" << quoted_path
            << " \"$_alfs_ownership_uid\" \"$_alfs_ownership_gid\" "
               ">> \"$ALFS_OWNERSHIP_LOG\"\n"
            << "fi";
    return command.str();
}

/// @brief Removes ownership options from install directory commands.
///
/// @param line Command line extracted from a Chapter 7 screen.
/// @return The normalized install command followed by any ownership-map records.
/// @throws None.
std::string normalize_install_directory_command(std::string_view line)
{
    std::istringstream input{std::string(line)};
    std::vector<std::string> tokens;
    std::string token;
    while (input >> token)
        tokens.push_back(std::move(token));

    if (tokens.empty() || tokens.front() != "install" ||
        std::ranges::find(tokens, "-d") == tokens.end())
        return std::string(line);

    std::optional<std::string> owner;
    std::optional<std::string> group;
    std::vector<std::string> normalized_tokens;
    std::vector<std::string> targets;
    normalized_tokens.reserve(tokens.size());
    for (std::size_t index = 0; index < tokens.size(); ++index)
    {
        if ((tokens[index] == "-o" || tokens[index] == "-g") && index + 1 < tokens.size())
        {
            if (tokens[index] == "-o")
                owner = tokens[index + 1];
            else
                group = tokens[index + 1];
            ++index;
            continue;
        }
        if (tokens[index].starts_with("--owner="))
        {
            owner = tokens[index].substr(8);
            continue;
        }
        if (tokens[index].starts_with("--group="))
        {
            group = tokens[index].substr(8);
            continue;
        }
        if ((tokens[index] == "-m" || tokens[index] == "-t" || tokens[index] == "-S") &&
            index + 1 < tokens.size())
        {
            normalized_tokens.push_back(tokens[index]);
            normalized_tokens.push_back(tokens[++index]);
            continue;
        }
        normalized_tokens.push_back(tokens[index]);
    }

    bool skip_next = false;
    for (std::size_t index = 1; index < tokens.size(); ++index)
    {
        if (skip_next)
        {
            skip_next = false;
            continue;
        }
        if (tokens[index] == "-o" || tokens[index] == "-g" || tokens[index] == "-m" ||
            tokens[index] == "-t" || tokens[index] == "-S")
        {
            skip_next = true;
            continue;
        }
        if (tokens[index].starts_with("--owner=") || tokens[index].starts_with("--group=") ||
            tokens[index] == "-d" || tokens[index].starts_with("-"))
            continue;
        targets.push_back(tokens[index]);
    }

    std::ostringstream normalized;
    for (std::size_t index = 0; index < normalized_tokens.size(); ++index)
    {
        if (index != 0)
            normalized << ' ';
        normalized << normalized_tokens[index];
    }
    if (owner || group)
    {
        for (const std::string &target : targets)
        {
            normalized << '\n' << ownership_record_command(target, owner, group);
        }
    }
    return normalized.str();
}

/// @brief Converts a Chapter 7 chgrp or chown command into ownership-map records.
///
/// @param line Command line extracted from a Chapter 7 screen.
/// @return One metadata command per target, or an empty string if unsupported.
/// @throws None.
std::string normalize_ownership_command(std::string_view line)
{
    std::istringstream input{std::string(line)};
    std::vector<std::string> tokens;
    std::string token;
    while (input >> token)
        tokens.push_back(std::move(token));
    if (tokens.size() < 3 || (tokens.front() != "chgrp" && tokens.front() != "chown"))
        return {};

    const bool group_only = tokens.front() == "chgrp";
    std::size_t operand_index = 1;
    while (operand_index < tokens.size() && tokens[operand_index].starts_with("-"))
        ++operand_index;
    if (operand_index + 1 >= tokens.size())
        return {};

    std::optional<std::string> owner;
    std::optional<std::string> group;
    const std::string ownership = tokens[operand_index++];
    if (group_only)
    {
        group = ownership;
    }
    else
    {
        const std::size_t separator = ownership.find(':');
        if (separator == std::string::npos)
            owner = ownership;
        else
        {
            if (separator != 0)
                owner = ownership.substr(0, separator);
            if (separator + 1 < ownership.size())
                group = ownership.substr(separator + 1);
        }
    }

    std::ostringstream command;
    for (; operand_index < tokens.size(); ++operand_index)
    {
        if (!command.str().empty())
            command << '\n';
        command << ownership_record_command(tokens[operand_index], owner, group);
    }
    return command.str();
}

/// @brief Loads and entity-expands a bootstrap XML document.
/// @param path XML file path.
/// @param entities Book-level entity resolver.
/// @param document Destination XML document.
/// @return True when the file exists and loads successfully.
/// @throws std::runtime_error If the XML exists but cannot be parsed.
bool load_document(const std::filesystem::path &path, const EntityResolver &entities,
                   pugi::xml_document &document)
{
    const std::ifstream input(path);
    if (!input)
        return false;
    std::stringstream buffer;
    buffer << input.rdbuf();
    const std::string raw_xml = buffer.str();
    EntityResolver file_entities = entities;
    file_entities.load_inline_doctype(raw_xml, path.parent_path());
    const pugi::xml_parse_result result =
        document.load_string(file_entities.expand(raw_xml).c_str());
    if (!result)
    {
        throw std::runtime_error("Unable to parse bootstrap XML " + path.string() + ": " +
                                 result.description());
    }
    return true;
}

/// @brief Puts the target architecture into a command that runs on the build host.
///
/// @details There `uname -m` reports the host's x86_64, so a 32-bit plan gets
/// its own architecture (`LFS_TGT=i686-lfs-linux-gnu`, no `$LFS/lib64`).
///
/// @param command Chapter 4 command or environment script.
/// @param plan Plan whose `target_arch` the command is for.
/// @return @p command, with `$(uname -m)` replaced unless the target is x86_64.
/// @throws std::bad_alloc If the result cannot be allocated.
std::string for_build_host(std::string command, const core::BuildPlan &plan)
{
    if (plan.target_arch == "x86_64")
        return command;
    return core::replace_machine_name(command, plan.target_arch);
}

/// @brief Adds the Chapter 4 commands that create the minimal directory layout.
/// @details Their `chown` lines are left out; the commands run on the build host.
/// @param layout_path The book's page creating the layout; a missing page adds nothing.
/// @param entities Book-level entity resolver.
/// @param init_system Init system used to filter revision-specific XML.
/// @param plan Plan receiving `bootstrap_layout_commands`.
/// @throws std::runtime_error If the page exists but cannot be parsed.
void add_layout_commands(const std::filesystem::path &layout_path, const EntityResolver &entities,
                         std::string_view init_system, core::BuildPlan &plan)
{
    pugi::xml_document layout_document;
    if (!load_document(layout_path, entities, layout_document))
        return;
    for (const pugi::xpath_node screen_node : layout_document.select_nodes(".//screen"))
    {
        const pugi::xml_node screen = screen_node.node();
        if (std::string_view(screen.attribute("role").as_string()) == "nodump" ||
            !docbook_xml::matches_revision(screen, init_system))
            continue;
        for (const pugi::xpath_node input_node : screen.select_nodes(".//userinput"))
        {
            const pugi::xml_node userinput = input_node.node();
            if (std::string_view(userinput.attribute("role").as_string()) == "nodump" ||
                !docbook_xml::matches_revision(userinput, init_system))
                continue;
            std::string command;
            docbook_xml::collect_text_recursive(userinput, init_system, command);
            command = book_artifact_helpers::trim_text(command);
            std::istringstream command_lines(command);
            std::ostringstream filtered_command;
            std::string line;
            bool has_filtered_line = false;
            while (std::getline(command_lines, line))
            {
                const std::string trimmed_line = book_artifact_helpers::trim_text(line);
                if (trimmed_line.starts_with("chown") ||
                    line.find("chown -R root:root") != std::string::npos)
                    continue;
                if (has_filtered_line)
                    filtered_command << '\n';
                filtered_command << line;
                has_filtered_line = true;
            }
            command = book_artifact_helpers::trim_text(filtered_command.str());
            if (!command.empty())
                plan.bootstrap_layout_commands.push_back(for_build_host(std::move(command), plan));
        }
    }
}

/// @brief Reads the environment script of a command writing `~/.bashrc` with a
/// `<< "EOF"` here-document.
/// @details `LFS=` gets the caller's `$LFS`, and a `CONFIG_SITE` that is set but not
/// exported is exported.
/// @param command Text of one userinput.
/// @return The script, or nothing when the command writes no such here-document.
/// @throws std::bad_alloc If the script cannot be allocated.
std::optional<std::string> bashrc_environment_script(const std::string &command)
{
    const std::size_t bashrc = command.find("cat > ~/.bashrc");
    if (bashrc == std::string::npos)
        return std::nullopt;
    const std::size_t heredoc = command.find("<< \"EOF\"", bashrc);
    if (heredoc == std::string::npos)
        return std::nullopt;
    std::size_t body_start = heredoc + std::string_view("<< \"EOF\"").size();
    while (body_start < command.size() &&
           (command[body_start] == '\r' || command[body_start] == '\n'))
        ++body_start;
    const std::size_t body_end = command.find("\nEOF", body_start);
    if (body_end == std::string::npos)
        return std::nullopt;
    const std::string body = command.substr(body_start, body_end - body_start);
    std::istringstream lines(body);
    std::string line;
    std::string normalized_script;
    bool sets_config_site = false;
    bool exports_config_site = false;
    while (std::getline(lines, line))
    {
        const std::string trimmed = book_artifact_helpers::trim_text(line);
        if (trimmed.starts_with("LFS=") && !trimmed.starts_with("LFS_TGT"))
            line = "LFS=$LFS";
        sets_config_site = sets_config_site || trimmed.starts_with("CONFIG_SITE=");
        exports_config_site =
            exports_config_site ||
            (trimmed.starts_with("export ") && trimmed.find("CONFIG_SITE") != std::string::npos);
        if (!normalized_script.empty())
            normalized_script.push_back('\n');
        normalized_script += line;
    }
    // MLFS sets CONFIG_SITE but leaves it out of its export line (LFS
    // exports it): unexported, configure would still read a host
    // /usr/share/config.site (Fedora, openSUSE), which it is meant to stop.
    if (sets_config_site && !exports_config_site)
        normalized_script += "\nexport CONFIG_SITE";
    return normalized_script;
}

/// @brief Sets the Chapter 4 environment script from the first command writing `~/.bashrc`.
/// @details The script runs on the build host.
/// @param environment_path The book's page setting up the environment; a missing page sets
///        nothing.
/// @param entities Book-level entity resolver.
/// @param init_system Init system used to filter revision-specific XML.
/// @param plan Plan receiving `host_cross_env_script`.
/// @throws std::runtime_error If the page exists but cannot be parsed.
void set_environment_script(const std::filesystem::path &environment_path,
                            const EntityResolver &entities, std::string_view init_system,
                            core::BuildPlan &plan)
{
    pugi::xml_document environment_document;
    if (!load_document(environment_path, entities, environment_document))
        return;
    bool environment_found = false;
    for (const pugi::xpath_node screen_node : environment_document.select_nodes(".//screen"))
    {
        if (environment_found)
            break;
        const pugi::xml_node screen = screen_node.node();
        if (std::string_view(screen.attribute("role").as_string()) == "nodump" ||
            !docbook_xml::matches_revision(screen, init_system))
            continue;
        for (const pugi::xpath_node input_node : screen.select_nodes(".//userinput"))
        {
            const pugi::xml_node userinput = input_node.node();
            if (std::string_view(userinput.attribute("role").as_string()) == "nodump" ||
                !docbook_xml::matches_revision(userinput, init_system))
                continue;
            std::string command;
            docbook_xml::collect_text_recursive(userinput, init_system, command);
            const std::optional<std::string> normalized_script = bashrc_environment_script(command);
            if (!normalized_script)
                continue;
            plan.host_cross_env_script =
                for_build_host(book_artifact_helpers::trim_text(*normalized_script), plan);
            environment_found = true;
            break;
        }
    }
}

/// @brief Filters the lines of a Chapter 7 setup command.
/// @details Leaves out `exec /usr/bin/bash --login` and `passwd`, rewrites `chgrp` and
/// `chown` lines with normalize_ownership_command() (dropping those it returns empty for),
/// and every other line with normalize_install_directory_command().
/// @param command Setup command.
/// @return The filtered lines, trimmed; empty when none is left.
/// @throws std::bad_alloc If the result cannot be allocated.
std::string filtered_chroot_setup_command(const std::string &command)
{
    std::istringstream lines(book_artifact_helpers::trim_text(command));
    std::ostringstream filtered_command;
    std::string line;
    bool has_command = false;
    while (std::getline(lines, line))
    {
        const std::string trimmed_line = book_artifact_helpers::trim_text(line);
        const std::size_t command_end = trimmed_line.find_first_of(" \t");
        const std::string_view trimmed_view(trimmed_line);
        const std::string_view command_name = trimmed_view.substr(0, command_end);
        if (trimmed_line.starts_with("exec /usr/bin/bash --login") ||
            trimmed_line.starts_with("passwd"))
            continue;
        if (command_name == "chgrp" || command_name == "chown")
        {
            const std::string ownership_command = normalize_ownership_command(trimmed_line);
            if (!ownership_command.empty())
            {
                if (has_command)
                    filtered_command << '\n';
                filtered_command << ownership_command;
                has_command = true;
            }
            continue;
        }
        if (has_command)
            filtered_command << '\n';
        filtered_command << normalize_install_directory_command(line);
        has_command = true;
    }
    return book_artifact_helpers::trim_text(filtered_command.str());
}

/// @brief Adds the commands of a Chapter 7 page that set up the chroot.
/// @details `ln -sv` becomes `ln -snfv`, and in a command writing `/etc/hosts`,
/// `$(hostname)` becomes the configured hostname (`lfs` when none is set).
/// @param path Page file; a missing page adds nothing.
/// @param entities Book-level entity resolver.
/// @param init_system Init system used to filter revision-specific XML.
/// @param plan Plan receiving `chroot_setup_commands`; its hostname is read.
/// @throws std::runtime_error If the page exists but cannot be parsed, or the hostname has
///         characters other than letters, digits, dots, and hyphens.
void append_chroot_setup(const std::filesystem::path &path, const EntityResolver &entities,
                         std::string_view init_system, core::BuildPlan &plan)
{
    pugi::xml_document document;
    if (!load_document(path, entities, document))
        return;
    for (const pugi::xpath_node screen_node : document.select_nodes(".//screen"))
    {
        const pugi::xml_node screen = screen_node.node();
        if (std::string_view(screen.attribute("role").as_string()) == "nodump" ||
            !docbook_xml::matches_revision(screen, init_system))
            continue;
        for (const pugi::xpath_node input_node : screen.select_nodes(".//userinput"))
        {
            const pugi::xml_node userinput = input_node.node();
            if (std::string_view(userinput.attribute("role").as_string()) == "nodump" ||
                !docbook_xml::matches_revision(userinput, init_system))
                continue;
            std::string command;
            docbook_xml::collect_text_recursive(userinput, init_system, command);
            replace_all(command, "ln -sv ", "ln -snfv ");
            if (command.find("/etc/hosts") != std::string::npos)
            {
                const std::string hostname =
                    plan.system.hostname.empty() ? "lfs" : plan.system.hostname;
                if (std::ranges::any_of(hostname, [](unsigned char ch)
                                        { return !std::isalnum(ch) && ch != '-' && ch != '.'; }))
                {
                    throw std::runtime_error("Configured hostname must contain only letters, "
                                             "digits, dots, and hyphens.");
                }
                replace_all(command, "$(hostname)", hostname);
            }
            std::string filtered = filtered_chroot_setup_command(command);
            if (!filtered.empty())
                plan.chroot_setup_commands.push_back(std::move(filtered));
        }
    }
}
} // namespace

/// @brief Extracts Chapter 4 and Chapter 7 setup commands into the build plan.
///
/// @details The Chapter 4 layout commands and environment script run on the build
/// host: for a 32-bit `plan.target_arch` their `$(uname -m)` becomes it.
///
/// @param book_root Root directory of the selected base book.
/// @param init_system Init system used to filter revision-specific XML.
/// @param plan Build plan receiving bootstrap and chroot setup; its `target_arch` is set.
/// @return None.
/// @throws std::runtime_error If XML parsing or hostname validation fails.
void extract_bootstrap_setup(const std::filesystem::path &book_root, std::string_view init_system,
                             core::BuildPlan &plan)
{
    namespace fs = std::filesystem;
    EntityResolver entities;
    entities.set_init_system(init_system);
    entities.load_book_entities(book_root);

    const fs::path layout_path = book_root / "chapter04" / "creatingminlayout.xml";
    add_layout_commands(layout_path, entities, init_system, plan);
    const fs::path environment_path = book_root / "chapter04" / "settingenviron.xml";
    set_environment_script(environment_path, entities, init_system, plan);
    append_chroot_setup(book_root / "chapter07" / "creatingdirs.xml", entities, init_system, plan);
    append_chroot_setup(book_root / "chapter07" / "createfiles.xml", entities, init_system, plan);
}

} // namespace alfs::parser::bootstrap_setup
