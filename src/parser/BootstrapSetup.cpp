#include "alfs/parser/BootstrapSetup.hpp"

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

namespace alfs::parser::BootstrapSetup
{
namespace
{
    /// @brief Replaces every occurrence of text in place.
    /// @param text Text to modify.
    /// @param search Text to find.
    /// @param replacement Replacement text.
    /// @throws None.
    void replace_all(
        std::string &text,
        std::string_view search,
        std::string_view replacement)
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
    std::string ownership_record_command(
        std::string_view path,
        const std::optional<std::string> &owner,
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
                << "  _alfs_ownership_uid=$(awk -F '\\t' -v path="
                << quoted_path
                << " '$1 == path { value = $2 } END { if (value == \"\") value = 0; print value }' "
                   "\"$ALFS_OWNERSHIP_LOG\")\n"
                << "  _alfs_ownership_gid=$(awk -F '\\t' -v path="
                << quoted_path
                << " '$1 == path { value = $3 } END { if (value == \"\") value = 0; print value }' "
                   "\"$ALFS_OWNERSHIP_LOG\")\n";
        if (owner)
        {
            command << "  _alfs_ownership_uid=$(awk -F: -v account="
                    << shell_quote(*owner)
                    << " '$1 == account { print $3; exit }' /etc/passwd)\n"
                    << "  if [ -z \"$_alfs_ownership_uid\" ]; then "
                       "echo \"Unable to resolve Chapter 7 owner\" >&2; "
                       "exit 1; fi\n";
        }
        if (group)
        {
            command << "  _alfs_ownership_gid=$(awk -F: -v account="
                    << shell_quote(*group)
                    << " '$1 == account { print $3; exit }' /etc/group)\n"
                    << "  if [ -z \"$_alfs_ownership_gid\" ]; then "
                       "echo \"Unable to resolve Chapter 7 group\" >&2; "
                       "exit 1; fi\n";
        }
        command << "  printf '%s\\t%s\\t%s\\n' " << quoted_path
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
            std::find(tokens.begin(), tokens.end(), "-d") == tokens.end())
            return std::string(line);

        std::optional<std::string> owner;
        std::optional<std::string> group;
        std::vector<std::string> normalized_tokens;
        std::vector<std::string> targets;
        normalized_tokens.reserve(tokens.size());
        for (std::size_t index = 0; index < tokens.size(); ++index)
        {
            if ((tokens[index] == "-o" || tokens[index] == "-g") &&
                index + 1 < tokens.size())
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
            if ((tokens[index] == "-m" || tokens[index] == "-t" ||
                 tokens[index] == "-S") &&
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
            if (tokens[index] == "-o" || tokens[index] == "-g" ||
                tokens[index] == "-m" || tokens[index] == "-t" ||
                tokens[index] == "-S")
            {
                skip_next = true;
                continue;
            }
            if (tokens[index].starts_with("--owner=") ||
                tokens[index].starts_with("--group=") ||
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
                normalized << '\n'
                           << ownership_record_command(target, owner, group);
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
        if (tokens.size() < 3 ||
            (tokens.front() != "chgrp" && tokens.front() != "chown"))
            return {};

        const bool group_only = tokens.front() == "chgrp";
        std::size_t operand_index = 1;
        while (operand_index < tokens.size() &&
               tokens[operand_index].starts_with("-"))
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
            command << ownership_record_command(
                tokens[operand_index], owner, group);
        }
        return command.str();
    }

    /// @brief Loads and entity-expands a bootstrap XML document.
    /// @param path XML file path.
    /// @param entities Book-level entity resolver.
    /// @param document Destination XML document.
    /// @return True when the file exists and loads successfully.
    /// @throws std::runtime_error If the XML exists but cannot be parsed.
    bool load_document(
        const std::filesystem::path &path,
        const EntityResolver &entities,
        pugi::xml_document &document)
    {
        std::ifstream input(path);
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
            throw std::runtime_error(
                "Unable to parse bootstrap XML " + path.string() +
                ": " + result.description());
        }
        return true;
    }
}

/// @brief Extracts Chapter 4 and Chapter 7 setup commands into the build plan.
///
/// @param book_root Root directory of the selected base book.
/// @param init_system Init system used to filter revision-specific XML.
/// @param plan Build plan receiving bootstrap and chroot setup.
/// @return None.
/// @throws std::runtime_error If XML parsing or hostname validation fails.
void extract_bootstrap_setup(
    const std::filesystem::path &book_root,
    std::string_view init_system,
    core::BuildPlan &plan)
{
    namespace fs = std::filesystem;
    EntityResolver entities;
    entities.set_init_system(init_system);
    entities.load_book_entities(book_root);

    pugi::xml_document layout_document;
    const fs::path layout_path =
        book_root / "chapter04" / "creatingminlayout.xml";
    if (load_document(layout_path, entities, layout_document))
    {
        for (pugi::xpath_node screen_node :
             layout_document.select_nodes(".//screen"))
        {
            const pugi::xml_node screen = screen_node.node();
            if (std::string_view(screen.attribute("role").as_string()) == "nodump" ||
                !DocBookXml::matches_revision(screen, init_system))
                continue;
            for (pugi::xpath_node input_node :
                 screen.select_nodes(".//userinput"))
            {
                const pugi::xml_node userinput = input_node.node();
                if (std::string_view(userinput.attribute("role").as_string()) == "nodump" ||
                    !DocBookXml::matches_revision(userinput, init_system))
                    continue;
                std::string command;
                DocBookXml::collect_text_recursive(
                    userinput, init_system, command);
                command = BookArtifactHelpers::trim_text(std::move(command));
                std::istringstream command_lines(command);
                std::ostringstream filtered_command;
                std::string line;
                bool has_filtered_line = false;
                while (std::getline(command_lines, line))
                {
                    const std::string trimmed_line =
                        BookArtifactHelpers::trim_text(line);
                    if (trimmed_line.starts_with("chown") ||
                        line.find("chown -R root:root") != std::string::npos)
                        continue;
                    if (has_filtered_line)
                        filtered_command << '\n';
                    filtered_command << line;
                    has_filtered_line = true;
                }
                command = BookArtifactHelpers::trim_text(
                    filtered_command.str());
                if (!command.empty())
                    plan.bootstrap_layout_commands.push_back(std::move(command));
            }
        }
    }

    pugi::xml_document environment_document;
    const fs::path environment_path =
        book_root / "chapter04" / "settingenviron.xml";
    if (load_document(environment_path, entities, environment_document))
    {
        bool environment_found = false;
        for (pugi::xpath_node screen_node :
             environment_document.select_nodes(".//screen"))
        {
            if (environment_found)
                break;
            const pugi::xml_node screen = screen_node.node();
            if (std::string_view(screen.attribute("role").as_string()) == "nodump" ||
                !DocBookXml::matches_revision(screen, init_system))
                continue;
            for (pugi::xpath_node input_node :
                 screen.select_nodes(".//userinput"))
            {
                const pugi::xml_node userinput = input_node.node();
                if (std::string_view(userinput.attribute("role").as_string()) == "nodump" ||
                    !DocBookXml::matches_revision(userinput, init_system))
                    continue;
                std::string command;
                DocBookXml::collect_text_recursive(
                    userinput, init_system, command);
                const std::size_t bashrc =
                    command.find("cat > ~/.bashrc");
                if (bashrc == std::string::npos)
                    continue;
                const std::size_t heredoc =
                    command.find("<< \"EOF\"", bashrc);
                if (heredoc == std::string::npos)
                    continue;
                std::size_t body_start =
                    heredoc + std::string_view("<< \"EOF\"").size();
                while (body_start < command.size() &&
                       (command[body_start] == '\r' ||
                        command[body_start] == '\n'))
                    ++body_start;
                const std::size_t body_end =
                    command.find("\nEOF", body_start);
                if (body_end == std::string::npos)
                    continue;
                std::string body =
                    command.substr(body_start, body_end - body_start);
                std::istringstream lines(body);
                std::string line;
                std::string normalized_script;
                while (std::getline(lines, line))
                {
                    const std::string trimmed =
                        BookArtifactHelpers::trim_text(line);
                    if (trimmed.starts_with("LFS=") &&
                        !trimmed.starts_with("LFS_TGT"))
                        line = "LFS=$LFS";
                    else if (trimmed == "PATH=/usr/bin")
                        line = "PATH=/usr/bin:/usr/sbin:/bin:/sbin";
                    if (!normalized_script.empty())
                        normalized_script.push_back('\n');
                    normalized_script += line;
                }
                plan.host_cross_env_script =
                    BookArtifactHelpers::trim_text(
                        std::move(normalized_script));
                environment_found = true;
                break;
            }
        }
    }

    const auto append_chroot_setup =
        [&](const fs::path &path)
    {
        pugi::xml_document document;
        if (!load_document(path, entities, document))
            return;
        for (pugi::xpath_node screen_node :
             document.select_nodes(".//screen"))
        {
            const pugi::xml_node screen = screen_node.node();
            if (std::string_view(screen.attribute("role").as_string()) == "nodump" ||
                !DocBookXml::matches_revision(screen, init_system))
                continue;
            for (pugi::xpath_node input_node :
                 screen.select_nodes(".//userinput"))
            {
                const pugi::xml_node userinput = input_node.node();
                if (std::string_view(userinput.attribute("role").as_string()) == "nodump" ||
                    !DocBookXml::matches_revision(userinput, init_system))
                    continue;
                std::string command;
                DocBookXml::collect_text_recursive(
                    userinput, init_system, command);
                replace_all(command, "ln -sv ", "ln -snfv ");
                if (command.find("/etc/hosts") != std::string::npos)
                {
                    const std::string hostname =
                        plan.system.hostname.empty()
                            ? "lfs"
                            : plan.system.hostname;
                    if (std::any_of(
                            hostname.begin(),
                            hostname.end(),
                            [](unsigned char ch)
                            {
                                return !std::isalnum(ch) &&
                                       ch != '-' &&
                                       ch != '.';
                            }))
                    {
                        throw std::runtime_error(
                            "Configured hostname must contain only letters, digits, dots, and hyphens.");
                    }
                    replace_all(command, "$(hostname)", hostname);
                }
                std::istringstream lines(
                    BookArtifactHelpers::trim_text(std::move(command)));
                std::ostringstream filtered_command;
                std::string line;
                bool has_command = false;
                while (std::getline(lines, line))
                {
                    const std::string trimmed_line =
                        BookArtifactHelpers::trim_text(line);
                    const std::size_t command_end =
                        trimmed_line.find_first_of(" \t");
                    const std::string_view trimmed_view(trimmed_line);
                    const std::string_view command_name =
                        trimmed_view.substr(0, command_end);
                    if (trimmed_line.starts_with("exec /usr/bin/bash --login") ||
                        trimmed_line.starts_with("passwd"))
                        continue;
                    if (command_name == "chgrp" || command_name == "chown")
                    {
                        const std::string ownership_command =
                            normalize_ownership_command(trimmed_line);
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
                    filtered_command
                        << normalize_install_directory_command(line);
                    has_command = true;
                }
                std::string filtered =
                    BookArtifactHelpers::trim_text(
                        filtered_command.str());
                if (!filtered.empty())
                    plan.chroot_setup_commands.push_back(
                        std::move(filtered));
            }
        }
    };

    append_chroot_setup(
        book_root / "chapter07" / "creatingdirs.xml");
    append_chroot_setup(
        book_root / "chapter07" / "createfiles.xml");
}

} // namespace alfs::parser::BootstrapSetup
