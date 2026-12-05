#include "alfs/core/PackageNode.hpp"
#include <algorithm>
#include <array>
#include <iomanip>
#include <openssl/evp.h>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace alfs::core
{
    namespace
    {
        /// @brief A JSON érték SHA-256 lenyomatát állítja elő.
        ///
        /// @param value Determinisztikusan szerializálható JSON adat.
        /// @return Kisbetűs hexadecimális SHA-256 lenyomat.
        /// @throws std::runtime_error Ha az OpenSSL lenyomatszámítása sikertelen.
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

        /// @brief Összeállítja a lépésektől független build-bemenetek JSON alakját.
        ///
        /// @param node A csomópont, amelynek közös fordítási bemeneteit kell kódolni.
        /// @param inherited_env_preamble A tervből örökölt környezeti előkészítés.
        /// @return A build-bemeneteket tartalmazó JSON objektum.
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

        /// @brief A lépés buildhatását írja le resume-azonosítóktól függetlenül.
        ///
        /// @param step A kódolni kívánt build-lépés.
        /// @return A szerepet, parancsokat és hibakezelési módot tartalmazó JSON objektum.
        nlohmann::json step_build_inputs(const BuildStep &step)
        {
            return {
                {"role", step.role},
                {"commands", step.commands},
                {"allow_failure", step.allow_failure}};
        }
    } // namespace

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
