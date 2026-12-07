#include "alfs/runner/Optimization.hpp"

#include <toml++/toml.hpp>

#include <stdexcept>
#include <string>

namespace alfs::runner
{
    /// @brief Loads an optional package blacklist when any optimization flag is set.
    ///
    /// @param options Build options containing flags and the blacklist path.
    /// @throws std::runtime_error If an active blacklist cannot be loaded or validated.
    OptimizationPolicy::OptimizationPolicy(const BuildOptions &options)
    {
        if (!options.cflags.empty())
            flags_.emplace("CFLAGS", options.cflags);
        if (!options.cxxflags.empty())
            flags_.emplace("CXXFLAGS", options.cxxflags);
        if (!options.ldflags.empty())
            flags_.emplace("LDFLAGS", options.ldflags);
        if (!options.rustflags.empty())
            flags_.emplace("RUSTFLAGS", options.rustflags);
        if (flags_.empty())
            return;

        toml::table rules;
        try
        {
            rules = toml::parse_file(options.opt_blacklist_path.string());
        }
        catch (const toml::parse_error &error)
        {
            throw std::runtime_error(
                "Unable to parse optimization blacklist " +
                options.opt_blacklist_path.string() + ": " +
                std::string(error.description()));
        }
        catch (const std::exception &error)
        {
            throw std::runtime_error(
                "Unable to load optimization blacklist " +
                options.opt_blacklist_path.string() + ": " + error.what());
        }

        const toml::array *packages = rules["packages"].as_array();
        if (packages == nullptr)
        {
            throw std::runtime_error(
                "Optimization blacklist must contain a packages array: " +
                options.opt_blacklist_path.string());
        }
        for (const toml::node &entry : *packages)
        {
            const auto package = entry.value<std::string>();
            if (!package || package->empty())
            {
                throw std::runtime_error(
                    "Optimization blacklist entries must be non-empty strings: " +
                    options.opt_blacklist_path.string());
            }
            blacklist_.insert(*package);
        }
    }

    /// @brief Adds eligible optimization flags to a copy of the package node.
    ///
    /// @param node Package node being hashed and executed.
    /// @return Effective node copy when flags apply, or no value when unchanged.
    /// @throws None.
    std::optional<core::PackageNode> OptimizationPolicy::apply(
        const core::PackageNode &node) const
    {
        if (flags_.empty() ||
            node.context == core::ExecContext::HostCrossUser ||
            blacklist_.contains(node.node_id) ||
            blacklist_.contains(node.xml_id))
        {
            return std::nullopt;
        }

        core::PackageNode effective_node = node;
        for (const auto &[name, value] : flags_)
            effective_node.env_overrides.insert_or_assign(name, value);
        return effective_node;
    }
} // namespace alfs::runner
