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
            if (flags.empty()) return false;
            const auto pos = command.find(tool);
            if (pos == std::string::npos) return false;
            const auto boundary = command.find_first_of(";&\n", pos);
            std::size_t insert_at = boundary == std::string::npos ? command.size() : boundary;
            std::string additions;
            for (const auto &flag : flags)
                if (command.substr(pos, insert_at - pos).find(flag) == std::string::npos)
                    additions += " " + flag;
            if (additions.empty()) return false;
            if (tool == "meson setup")
            {
                std::size_t token_end = insert_at;
                while (token_end > pos && std::isspace(static_cast<unsigned char>(command[token_end - 1])))
                    --token_end;
                if (token_end >= pos + 2 && command.compare(token_end - 2, 2, "..") == 0 &&
                    token_end - 2 > pos &&
                    std::isspace(static_cast<unsigned char>(command[token_end - 3])))
                    insert_at = token_end - 2;
            }
            command.insert(insert_at, additions);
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
