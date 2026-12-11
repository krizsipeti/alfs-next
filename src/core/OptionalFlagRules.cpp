#include "alfs/core/OptionalFlagRules.hpp"
#include <toml++/toml.hpp>
#include <algorithm>
#include <cctype>
#include <stdexcept>

namespace alfs::core
{
    namespace
    {
        /// @brief Reads a string-array property when present.
        /// @param table TOML rule table.
        /// @param key Property name.
        /// @return Array values, ignoring non-string entries.
        /// @throws None.
        std::vector<std::string> read_flags(const toml::table &table, const char *key)
        {
            std::vector<std::string> result;
            if (auto array = table[key].as_array())
                for (const auto &item : *array)
                    if (auto value = item.value<std::string>())
                        result.push_back(*value);
            return result;
        }

        /// @brief Adds configure flags to the first matching command in a shell string.
        /// @param command Shell command text to update.
        /// @param tool Configure-tool command marker.
        /// @param flags Flags to append after the tool invocation.
        /// @return True if the command was changed.
        /// @throws None.
        bool inject(std::string &command, const std::string &tool,
                    const std::vector<std::string> &flags)
        {
            if (flags.empty())
            {
                return false;
            }
            const auto pos = command.find(tool);
            if (pos == std::string::npos)
            {
                return false;
            }
            std::size_t boundary = command.size();
            bool single_quoted = false;
            bool double_quoted = false;
            bool escaped = false;
            for (std::size_t index = pos; index < command.size(); ++index)
            {
                const char character = command[index];
                if (escaped)
                {
                    escaped = false;
                    continue;
                }
                if (character == '\\' && !single_quoted)
                {
                    if (index + 1 < command.size() && command[index + 1] == '\n')
                    {
                        ++index;
                        continue;
                    }
                    if (index + 2 < command.size() && command[index + 1] == '\r' &&
                        command[index + 2] == '\n')
                    {
                        index += 2;
                        continue;
                    }
                    escaped = true;
                    continue;
                }
                if (character == '\'' && !double_quoted)
                {
                    single_quoted = !single_quoted;
                    continue;
                }
                if (character == '"' && !single_quoted)
                {
                    double_quoted = !double_quoted;
                    continue;
                }
                if (single_quoted || double_quoted)
                {
                    continue;
                }
                if (character == '\n' || character == ';' ||
                    (character == '&' && index + 1 < command.size() &&
                     command[index + 1] == '&'))
                {
                    boundary = index;
                    break;
                }
            }

            std::size_t insert_at = boundary;
            while (insert_at > pos &&
                   (command[insert_at - 1] == ' ' || command[insert_at - 1] == '\t' ||
                    command[insert_at - 1] == '\r'))
            {
                --insert_at;
            }

            std::string flags_to_insert;
            for (const auto &flag : flags)
            {
                if (command.substr(pos, insert_at - pos).find(flag) != std::string::npos)
                {
                    continue;
                }
                if (!flags_to_insert.empty())
                {
                    flags_to_insert += ' ';
                }
                flags_to_insert += flag;
            }
            if (flags_to_insert.empty())
            {
                return false;
            }
            if (tool == "meson setup")
            {
                std::size_t token_end = insert_at;
                while (token_end > pos &&
                       std::isspace(static_cast<unsigned char>(command[token_end - 1])))
                {
                    --token_end;
                }
                if (token_end >= pos + 2 && command.compare(token_end - 2, 2, "..") == 0 &&
                    token_end - 2 > pos &&
                    std::isspace(static_cast<unsigned char>(command[token_end - 3])))
                {
                    insert_at = token_end - 2;
                }
            }

            if (boundary == command.size() && insert_at > pos &&
                command[insert_at - 1] == '\\')
            {
                // Keep a trailing continuation marker adjacent to the newline it escapes.
                command.insert(insert_at, "\n    " + flags_to_insert);
            }
            else
            {
                command.insert(insert_at, " " + flags_to_insert);
            }
            return true;
        }
    }

    /// @brief Parses optional flag entries from a TOML file.
    /// @param toml_path TOML file to read.
    /// @return Parsed rules, or an empty set if the file is absent.
    /// @throws std::runtime_error If a rule has an invalid configure_target.
    OptionalFlagRules OptionalFlagRules::load_from_file(const std::filesystem::path &toml_path)
    {
        OptionalFlagRules result;
        if (!std::filesystem::exists(toml_path)) return result;
        const auto document = toml::parse_file(toml_path.string());
        if (auto entries = document["rule"].as_array())
            for (const auto &entry : *entries)
                if (auto table = entry.as_table())
                {
                    OptionalFlagRule rule;
                    rule.package = (*table)["package"].value_or("");
                    rule.match_pass1 = (*table)["match_pass1"].value_or(true);
                    rule.when_missing = (*table)["when_missing"].value_or("");
                    rule.configure_target = (*table)["configure_target"].value_or("primary");
                    if (rule.configure_target != "primary" && rule.configure_target != "all")
                        throw std::runtime_error("configure_target must be 'primary' or 'all'");
                    rule.meson_flags = read_flags(*table, "meson_flags");
                    rule.configure_flags = read_flags(*table, "configure_flags");
                    rule.cmake_flags = read_flags(*table, "cmake_flags");
                    result.rules_.push_back(std::move(rule));
                }
        return result;
    }

    /// @brief Applies active rules to matching planned nodes without duplicate flags.
    /// @param plan Plan to update.
    /// @return None.
    /// @throws None.
    void OptionalFlagRules::apply(BuildPlan &plan) const
    {
        for (const auto &rule : rules_)
        {
            if (std::find(plan.execution_order.begin(), plan.execution_order.end(), rule.when_missing) != plan.execution_order.end())
                continue;
            for (const auto &id : plan.execution_order)
            {
                if (id != rule.package && !(rule.match_pass1 && id == rule.package + "-pass1")) continue;
                auto found = plan.nodes.find(id);
                if (found == plan.nodes.end()) continue;
                bool done = false;
                for (auto &step : found->second.steps)
                    for (auto &command : step.commands)
                    {
                        if (done && rule.configure_target == "primary") continue;
                        bool changed = false;
                        if (command.find("./configure") != std::string::npos)
                            changed = inject(command, "./configure", rule.configure_flags);
                        else if (command.find("meson setup") != std::string::npos)
                            changed = inject(command, "meson setup", rule.meson_flags);
                        else if (command.find("cmake") != std::string::npos)
                            changed = inject(command, "cmake", rule.cmake_flags);
                        if (changed) done = true;
                        if (done && rule.configure_target == "primary") break;
                    }
            }
        }
    }
}
