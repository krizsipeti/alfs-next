#include "alfs/core/BuildPlan.hpp"
#include <algorithm>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <set>
#include <sstream>
#include <stdexcept>

namespace alfs::core
{
    namespace
    {
        /// @brief Creates a safe filename component from a node identifier.
        ///
        /// @param node_id Node identifier stored in the plan.
        /// @return A name containing only alphanumeric characters, hyphens, and underscores.
        std::string sanitize_node_id(const std::string &node_id)
        {
            std::string result;
            result.reserve(node_id.size());
            for (const unsigned char character : node_id)
            {
                result.push_back(std::isalnum(character) != 0 ||
                                         character == '-' || character == '_'
                                     ? static_cast<char>(character)
                                     : '-');
            }
            return result.empty() ? "node" : result;
        }

        /// @brief Writes a JSON object to a file.
        ///
        /// @param path Full path to the JSON file.
        /// @param value JSON object to write.
        /// @throws std::runtime_error If the file cannot be opened or written.
        void write_json_file(const std::filesystem::path &path, const nlohmann::json &value)
        {
            std::ofstream output(path, std::ios::trunc);
            if (!output)
            {
                throw std::runtime_error("Cannot write build plan file: " + path.string());
            }
            output << value.dump(2) << '\n';
            if (!output)
            {
                throw std::runtime_error("Failed while writing build plan file: " + path.string());
            }
        }
    } // namespace

    /// @brief Sums the estimated SBU values for nodes in execution order.
    ///
    /// @return Total estimated Standard Build Units for this plan.
    /// @throws std::out_of_range If execution order references a missing node.
    double BuildPlan::total_estimated_sbu() const
    {
        double total = 0.0;
        for (const std::string &node_id : execution_order)
        {
            total += nodes.at(node_id).estimated_sbu;
        }
        return total;
    }

    /// @brief Sums the estimated disk space for nodes in execution order.
    ///
    /// @return Total estimated installed disk space in megabytes.
    /// @throws std::out_of_range If execution order references a missing node.
    double BuildPlan::total_estimated_disk_mb() const
    {
        double total = 0.0;
        for (const std::string &node_id : execution_order)
        {
            total += nodes.at(node_id).estimated_disk_mb;
        }
        return total;
    }

    void save_build_plan(const BuildPlan &plan, const std::filesystem::path &path)
    {
        std::set<std::string> seen_node_ids;
        for (const auto &node_id : plan.execution_order)
        {
            if (!plan.nodes.contains(node_id))
            {
                throw std::runtime_error(
                    "Build plan execution order refers to missing node: " + node_id);
            }
            if (!seen_node_ids.insert(node_id).second)
            {
                throw std::runtime_error("Build plan contains duplicate execution node: " + node_id);
            }
        }

        std::filesystem::create_directories(path / "nodes");
        for (const auto &entry : std::filesystem::directory_iterator(path / "nodes"))
        {
            const std::string filename = entry.path().filename().string();
            const bool generated_node_file = filename.size() >= 10 &&
                filename[4] == '-' && filename.ends_with(".json") &&
                std::all_of(filename.begin(), filename.begin() + 4,
                            [](unsigned char character)
                            { return std::isdigit(character) != 0; });
            if (generated_node_file && entry.is_regular_file())
            {
                std::error_code error;
                std::filesystem::remove(entry.path(), error);
                if (error)
                {
                    throw std::runtime_error(
                        "Cannot replace stale build plan node " +
                        entry.path().string() + ": " + error.message());
                }
            }
        }

        nlohmann::json manifest = plan;
        manifest.erase("nodes");
        manifest["node_ids"] = plan.execution_order;
        write_json_file(path / "manifest.json", manifest);

        size_t ordinal = 0;
        for (const auto &node_id : plan.execution_order)
        {
            const auto node = plan.nodes.find(node_id);
            std::ostringstream filename;
            filename << std::setw(4) << std::setfill('0') << ++ordinal
                     << '-' << sanitize_node_id(node_id) << ".json";
            write_json_file(path / "nodes" / filename.str(), node->second);
        }
    }

    BuildPlan load_build_plan(const std::filesystem::path &path)
    {
        if (!std::filesystem::is_directory(path))
        {
            throw std::runtime_error("Build plan must be a directory: " + path.string());
        }
        std::ifstream input(path / "manifest.json");
        if (!input)
        {
            throw std::runtime_error("Cannot open build plan manifest: " + (path / "manifest.json").string());
        }

        nlohmann::json manifest;
        input >> manifest;
        BuildPlan plan = manifest.get<BuildPlan>();
        const auto node_ids = manifest.at("node_ids").get<std::vector<std::string>>();
        plan.execution_order = node_ids;
        std::set<std::string> seen_node_ids;
        for (size_t index = 0; index < node_ids.size(); ++index)
        {
            if (!seen_node_ids.insert(node_ids[index]).second)
            {
                throw std::runtime_error(
                    "Build plan manifest contains duplicate node id: " + node_ids[index]);
            }
            std::ostringstream filename;
            filename << std::setw(4) << std::setfill('0') << index + 1
                     << '-' << sanitize_node_id(node_ids[index]) << ".json";
            const auto node_path = path / "nodes" / filename.str();
            std::ifstream node_input(node_path);
            if (!node_input)
            {
                throw std::runtime_error("Cannot open build plan node: " + node_path.string());
            }
            nlohmann::json node_json;
            node_input >> node_json;
            PackageNode node = node_json.get<PackageNode>();
            if (node.node_id != node_ids[index])
            {
                throw std::runtime_error("Build plan node id does not match manifest: " + node_path.string());
            }
            if (!plan.nodes.emplace(node.node_id, std::move(node)).second)
            {
                throw std::runtime_error(
                    "Build plan contains duplicate node file for id: " + node_ids[index]);
            }
        }
        return plan;
    }
} // namespace alfs::core
