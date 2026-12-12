#include "alfs/core/PackageNode.hpp"
#include <algorithm>
#include <array>
#include <regex>
#include <cctype>
#include <string_view>
#include <iomanip>
#include <openssl/evp.h>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <fnmatch.h>

namespace alfs::core
{
    namespace
    {
        /// @brief Produces the SHA-256 digest of a JSON value.
        ///
        /// @param value JSON data with deterministic serialization.
        /// @return Lowercase hexadecimal SHA-256 digest.
        /// @throws std::runtime_error If OpenSSL cannot calculate the digest.
        std::string hash_json(const nlohmann::json &value)
        {
            const std::string serialized = value.dump();
            std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
            unsigned int digest_size = 0;
            if (EVP_Digest(serialized.data(), serialized.size(), digest.data(),
                           &digest_size, EVP_sha256(), nullptr) != 1)
            {
                throw std::runtime_error("Unable to calculate package SHA-256 hash.");
            }

            std::ostringstream result;
            result << std::hex << std::setfill('0');
            for (unsigned int index = 0; index < digest_size; ++index)
            {
                result << std::setw(2) << static_cast<unsigned int>(digest[index]);
            }
            return result.str();
        }

        /// @brief Builds the JSON representation of inputs shared by all package steps.
        ///
        /// @param node Package node whose common build inputs are encoded.
        /// @param inherited_env_preamble Environment preamble inherited from the build plan.
        /// @return JSON object containing the package's shared build inputs.
        nlohmann::json common_build_inputs(
            const PackageNode &node,
            std::string_view inherited_env_preamble)
        {
            nlohmann::json artifacts = nlohmann::json::array();
            for (const auto &artifact : node.artifacts)
            {
                artifacts.push_back({
                    {"url", artifact.url},
                    {"filename", artifact.filename},
                    {"hash_algo", artifact.hash_algo},
                    {"checksum", artifact.checksum},
                    {"is_patch", artifact.is_patch}});
            }

            std::vector<std::string> dependencies = node.resolved_dependencies;
            std::sort(dependencies.begin(), dependencies.end());
            dependencies.erase(
                std::unique(dependencies.begin(), dependencies.end()),
                dependencies.end());
            return {
                {"node_id", node.node_id},
                {"context", node.context},
                {"env", node.env_overrides},
                {"env_preamble", node.env_preamble.empty()
                                     ? std::string(inherited_env_preamble)
                                     : node.env_preamble},
                {"artifacts", std::move(artifacts)},
                {"dependencies", std::move(dependencies)}};
        }

        /// @brief Describes a build step independently of resume identifiers.
        ///
        /// @param step Build step to encode.
        /// @return JSON object containing its role, commands, and error-handling mode.
        nlohmann::json step_build_inputs(const BuildStep &step)
        {
            return {
                {"role", step.role},
                {"commands", step.commands},
                {"allow_failure", step.allow_failure}};
        }
    } // namespace

    std::vector<GroupMember> group_members(const PackageNode &node)
    {
        std::vector<GroupMember> members;
        constexpr std::string_view kPrefix = "package:";
        for (const BuildStep &step : node.steps)
        {
            if (!step.resume_unit.starts_with(kPrefix) ||
                step.resume_unit.find(":phase-") != std::string::npos)
                continue;
            GroupMember member;
            member.unit_file = step.resume_unit.substr(kPrefix.size());
            if (std::any_of(members.begin(), members.end(),
                            [&](const GroupMember &existing)
                            { return existing.unit_file == member.unit_file; }))
                continue;
            std::string stem = member.unit_file.substr(member.unit_file.rfind('/') + 1);
            for (const std::string_view suffix :
                 {".tar.gz", ".tar.xz", ".tar.bz2", ".tar.zst", ".tar.lz",
                  ".tar.lzma", ".tgz", ".zip", ".tar"})
            {
                if (stem.ends_with(suffix))
                {
                    stem.resize(stem.size() - suffix.size());
                    break;
                }
            }
            // Loop words may be globs ("speex-*"); show them without the wildcard.
            while (!stem.empty() && (stem.back() == '*' || stem.back() == '-' ||
                                     stem.back() == '?'))
                stem.pop_back();
            member.label = stem;
            // Drop a trailing "-<version>" ("-1.8.14", "-v0.7.0", "-src-2.6").
            member.name = stem;
            // The version token must look like a version ("1.8.14", "v0.7",
            // "20260907", "2.1a"), so "font-adobe-100dpi" keeps "100dpi".
            static const std::regex version_token(R"(^[vV]?[0-9][0-9._]*([a-zA-Z]{0,2}[0-9]*)?$)");
            for (std::size_t dash = stem.find('-'); dash != std::string::npos;
                 dash = stem.find('-', dash + 1))
            {
                const std::size_t token_end = stem.find('-', dash + 1);
                const std::string token = stem.substr(
                    dash + 1, token_end == std::string::npos ? std::string::npos
                                                             : token_end - dash - 1);
                if (dash > 0 && std::regex_match(token, version_token))
                {
                    member.name = stem.substr(0, dash);
                    break;
                }
            }
            const std::string base_file =
                member.unit_file.substr(member.unit_file.rfind('/') + 1);
            for (std::size_t index = 0; index < node.artifacts.size(); ++index)
            {
                const std::string &filename = node.artifacts[index].filename;
                const bool glob = member.unit_file.find_first_of("*?[") !=
                                  std::string::npos;
                if (filename == member.unit_file || filename == base_file ||
                    (glob && fnmatch(base_file.c_str(), filename.c_str(), 0) == 0) ||
                    (!glob && base_file.find('.') == std::string::npos &&
                     filename.starts_with(base_file + "-")))
                {
                    member.artifact_index = static_cast<int>(index);
                    break;
                }
            }
            members.push_back(std::move(member));
        }
        // Selection IDs must be unique; fall back to the versioned label.
        for (GroupMember &member : members)
        {
            const auto same_name = std::count_if(
                members.begin(), members.end(),
                [&](const GroupMember &other) { return other.name == member.name; });
            if (same_name > 1)
                member.name = member.label;
        }
        return members;
    }

    std::string PackageNode::compute_node_hash(
        std::string_view inherited_env_preamble) const
    {
        nlohmann::json inputs = common_build_inputs(*this, inherited_env_preamble);
        inputs["steps"] = nlohmann::json::array();
        for (const auto &step : steps)
        {
            inputs["steps"].push_back(step_build_inputs(step));
        }
        return hash_json(inputs);
    }

    std::string PackageNode::compute_step_hash(
        const BuildStep &step,
        std::string_view inherited_env_preamble) const
    {
        nlohmann::json inputs = common_build_inputs(*this, inherited_env_preamble);
        inputs["step"] = step_build_inputs(step);
        return hash_json(inputs);
    }
} // namespace alfs::core
