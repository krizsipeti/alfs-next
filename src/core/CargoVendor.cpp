#include "alfs/core/CargoVendor.hpp"

#include "alfs/core/BuildStep.hpp"
#include "alfs/core/FirmwareSettings.hpp"
#include "alfs/core/SourceArtifact.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace alfs::core
{

namespace
{
/// @brief Index sources of crates.io in `Cargo.lock`: the Git index and the sparse one.
constexpr std::array<std::string_view, 2> kCratesIoSources = {
    "registry+https://github.com/rust-lang/crates.io-index", "sparse+https://index.crates.io/"};

/// @brief Longest crate name crates.io accepts.
constexpr std::size_t kMaxCrateName = 64;

/// @brief Longest crate version accepted.
constexpr std::size_t kMaxCrateVersion = 128;

/// @brief Tells whether a text can be a crate name.
/// @param name Text.
/// @return True for 1 to 64 ASCII letters, digits, `_`, and `-`, starting with a letter or
///         digit.
/// @throws None.
bool is_crate_name(std::string_view name)
{
    const auto allowed = [](char ch)
    {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
               ch == '_' || ch == '-';
    };
    return !name.empty() && name.size() <= kMaxCrateName && name.front() != '-' &&
           name.front() != '_' && std::ranges::all_of(name, allowed);
}

/// @brief Tells whether a text can be a crate version.
/// @param version Text.
/// @return True for a SemVer-like text starting with a digit: ASCII letters, digits, `.`,
///         `+`, and `-`, at most 128 characters.
/// @throws None.
bool is_crate_version(std::string_view version)
{
    const auto allowed = [](char ch)
    {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
               ch == '.' || ch == '+' || ch == '-';
    };
    return !version.empty() && version.size() <= kMaxCrateVersion && version.front() >= '0' &&
           version.front() <= '9' && std::ranges::all_of(version, allowed);
}

/// @brief Tells whether a `Cargo.lock` source is crates.io.
/// @param source The package's `source`.
/// @return True for the Git or sparse index of crates.io.
/// @throws None.
bool is_crates_io(std::string_view source)
{
    return std::ranges::find(kCratesIoSources, source) != kCratesIoSources.end();
}

/// @brief Reads one `[[package]]` table of `Cargo.lock`.
/// @param package The table.
/// @return The crate, or no value for a package of the project itself.
/// @throws std::runtime_error If the crate cannot be pinned or a value is invalid.
std::optional<VendoredCrate> read_package(const toml::table &package)
{
    const std::string name = package["name"].value_or(std::string());
    const std::string version = package["version"].value_or(std::string());
    const std::optional<std::string> source = package["source"].value<std::string>();
    if (!source)
        return std::nullopt;
    if (!is_crate_name(name) || !is_crate_version(version))
        throw std::runtime_error("Cargo.lock has a package with an invalid name or version: '" +
                                 name + "' '" + version + "'");
    if (!is_crates_io(*source))
        throw std::runtime_error("the crate " + name + " " + version + " comes from " + *source +
                                 ", not crates.io: only crates.io crates can be downloaded by "
                                 "their checksum; vendor it in pre_commands yourself");
    VendoredCrate crate{
        .name = name, .version = version, .sha256 = package["checksum"].value_or(std::string())};
    if (!is_sha256_hex(crate.sha256))
        throw std::runtime_error("Cargo.lock gives the crate " + name + " " + version +
                                 " no SHA-256 checksum (an old lock format?)");
    return crate;
}
} // namespace

std::vector<VendoredCrate> parse_cargo_lock(std::string_view text)
{
    toml::table root;
    try
    {
        root = toml::parse(text, "Cargo.lock");
    }
    catch (const toml::parse_error &error)
    {
        throw std::runtime_error("Cargo.lock is not valid TOML: " +
                                 std::string(error.description()));
    }
    std::vector<VendoredCrate> crates;
    if (const toml::array *packages = root["package"].as_array())
    {
        for (const toml::node &node : *packages)
        {
            const toml::table *package = node.as_table();
            if (package == nullptr)
                throw std::runtime_error("Cargo.lock has a [[package]] that is no table");
            if (std::optional<VendoredCrate> crate = read_package(*package))
                crates.push_back(std::move(*crate));
        }
    }
    std::ranges::sort(
        crates, [](const VendoredCrate &left, const VendoredCrate &right)
        { return std::tie(left.name, left.version) < std::tie(right.name, right.version); });
    const auto [first, last] = std::ranges::unique(crates);
    crates.erase(first, last);
    return crates;
}

std::string vendored_crate_key(const VendoredCrate &crate)
{
    return crate.name + "@" + crate.version + ":" + crate.sha256;
}

std::optional<VendoredCrate> parse_vendored_crate_key(std::string_view key)
{
    const std::size_t at = key.find('@');
    const std::size_t colon = key.rfind(':');
    if (at == std::string_view::npos || colon == std::string_view::npos || colon < at)
        return std::nullopt;
    VendoredCrate crate{.name = std::string(key.substr(0, at)),
                        .version = std::string(key.substr(at + 1, colon - at - 1)),
                        .sha256 = std::string(key.substr(colon + 1))};
    if (!is_crate_name(crate.name) || !is_crate_version(crate.version) ||
        !is_sha256_hex(crate.sha256))
        return std::nullopt;
    return crate;
}

SourceArtifact crate_artifact(const VendoredCrate &crate)
{
    SourceArtifact artifact;
    artifact.filename = crate.name + "-" + crate.version + ".crate";
    artifact.url = "https://static.crates.io/crates/" + crate.name + "/" + artifact.filename;
    artifact.hash_algo = "sha256";
    artifact.checksum = crate.sha256;
    return artifact;
}

BuildStep cargo_vendor_step(const std::vector<VendoredCrate> &crates)
{
    // The checksum file lists no per-file digests (`"files":{}`), which Cargo
    // accepts (rust-lang/cargo#11063): the crate archive itself was verified by
    // its SHA-256 when it was fetched, and Cargo checks the same digest against
    // the "package" field before building the unpacked files.
    std::string unpack = "mkdir -p vendor .cargo\n"
                         "while read -r crate sum; do\n"
                         "  mkdir -p \"vendor/$crate\" &&\n"
                         "  tar -xzf \"../$crate.crate\" -C \"vendor/$crate\" "
                         "--strip-components=1 &&\n"
                         "  printf '{\"files\":{},\"package\":\"%s\"}\\n' \"$sum\" "
                         "> \"vendor/$crate/.cargo-checksum.json\" || exit 1\n"
                         "done << \"ALFS_CRATES_EOF\"\n";
    for (const VendoredCrate &crate : crates)
        unpack += crate.name + "-" + crate.version + " " + crate.sha256 + "\n";
    unpack += "ALFS_CRATES_EOF";
    BuildStep step;
    step.role = CommandRole::Configure;
    step.commands = {std::move(unpack), "cat >> .cargo/config.toml << \"ALFS_CARGO_EOF\"\n"
                                        "[source.crates-io]\n"
                                        "replace-with = \"alfs-vendored\"\n"
                                        "\n"
                                        "[source.alfs-vendored]\n"
                                        "directory = \"vendor\"\n"
                                        "ALFS_CARGO_EOF"};
    return step;
}

} // namespace alfs::core
