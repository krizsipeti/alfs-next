#include "alfs/core/CustomLock.hpp"

#include "alfs/core/FirmwareSettings.hpp"
#include "alfs/core/SafeFile.hpp"
#include "alfs/core/UpstreamVersion.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace alfs::core
{

namespace
{
/// @brief Schema version written to and expected in the lock file.
constexpr std::int64_t kCustomLockSchema = 1;

/// @brief Quotes a text as a TOML basic string.
/// @param text Text to quote.
/// @return The quoted text with `"`, `\`, and control characters escaped.
/// @throws std::bad_alloc If memory runs out.
std::string toml_quote(std::string_view text)
{
    std::string quoted = "\"";
    for (const char ch : text)
    {
        const auto byte = static_cast<unsigned char>(ch);
        if (ch == '"' || ch == '\\')
        {
            quoted += '\\';
            quoted += ch;
        }
        else if (byte < 0x20 || byte == 0x7f)
        {
            std::array<char, 8> escape{};
            static_cast<void>(std::snprintf(escape.data(), escape.size(), "\\u%04x",
                                            static_cast<unsigned int>(byte)));
            quoted += escape.data();
        }
        else
            quoted += ch;
    }
    quoted += '"';
    return quoted;
}

/// @brief Tells whether a lock entry's file name can name a file in the sources directory.
/// @param filename File name from the lock.
/// @return True for a single path component other than `.` and `..`.
/// @throws None.
bool is_plain_filename(std::string_view filename)
{
    return !filename.empty() && filename != "." &&
           filename.find_first_of(std::string_view("/\\\0", 3)) == std::string_view::npos &&
           filename.find("..") == std::string_view::npos;
}

/// @brief Tells whether a URL uses a scheme the source download accepts.
/// @param url URL from the lock.
/// @return True for `https://`, `http://`, and `ftp://` URLs of printable ASCII characters
///         without spaces.
/// @throws None.
bool is_download_url(std::string_view url)
{
    return (url.starts_with("https://") || url.starts_with("http://") ||
            url.starts_with("ftp://")) &&
           std::ranges::all_of(url, [](char ch) { return ch > ' ' && ch < '\x7f'; });
}

/// @brief Reads one release table of the lock.
/// @param id Package ID.
/// @param table The `[release."<id>"]` table.
/// @param path Lock file, for messages.
/// @return The release.
/// @throws std::runtime_error If the entry is incomplete or invalid.
CustomRelease read_release(const std::string &id, const toml::table &table,
                           const std::filesystem::path &path)
{
    const auto text = [&table](std::string_view key)
    {
        return table[key].value_or(std::string());
    };
    CustomRelease release;
    release.version = text("version");
    release.tag = text("tag");
    release.commit = text("commit");
    release.url = text("url");
    release.filename = text("filename");
    release.sha256 = text("sha256");
    release.upstream_checksum = text("upstream_checksum");
    release.source_key = text("source");
    release.resolved_at = text("resolved_at");
    const std::int64_t size = table["size"].value_or(std::int64_t{0});
    release.size = size > 0 ? static_cast<std::uintmax_t>(size) : 0;
    if (!is_valid_upstream_version(release.version) || !is_download_url(release.url) ||
        !is_plain_filename(release.filename) || !is_sha256_hex(release.sha256) ||
        release.source_key.empty())
        throw std::runtime_error("Incomplete release of '" + id + "' in " + path.string() +
                                 "; run alfs-builder custom-update " + id + " again");
    return release;
}
} // namespace

CustomLock read_custom_lock(const std::filesystem::path &path)
{
    CustomLock lock;
    std::error_code error;
    if (!std::filesystem::exists(path, error))
        return lock;
    toml::table root;
    try
    {
        root = toml::parse_file(path.string());
    }
    catch (const toml::parse_error &err)
    {
        throw std::runtime_error("Unable to read the custom packages lock " + path.string() + ": " +
                                 std::string(err.description()) + " (line " +
                                 std::to_string(err.source().begin.line) + ")");
    }
    if (root["schema"].value<std::int64_t>() != kCustomLockSchema)
        throw std::runtime_error("The custom packages lock " + path.string() +
                                 " has an unknown schema; run alfs-builder custom-update again");
    const toml::table *releases = root["release"].as_table();
    if (releases == nullptr)
        return lock;
    for (const auto &[key, value] : *releases)
    {
        const std::string id(key.str());
        const toml::table *table = value.as_table();
        if (table == nullptr)
            throw std::runtime_error("Invalid release of '" + id + "' in " + path.string());
        lock.emplace(id, read_release(id, *table, path));
    }
    return lock;
}

std::string format_custom_lock(const CustomLock &lock, std::string_view custom_file)
{
    std::string text = "# Upstream releases of the tracked packages of " +
                       std::string(custom_file) +
                       ",\n# written by `alfs-builder custom-update`. Change the recipes there;"
                       " this file is rewritten.\nschema = " +
                       std::to_string(kCustomLockSchema) + "\n";
    for (const auto &[id, release] : lock)
    {
        text += "\n[release." + toml_quote(id) + "]\n";
        const auto line = [&text](std::string_view key, std::string_view value, bool optional)
        {
            if (optional && value.empty())
                return;
            text += std::string(key) + " = " + toml_quote(value) + "\n";
        };
        line("version", release.version, false);
        line("tag", release.tag, true);
        line("commit", release.commit, true);
        line("url", release.url, false);
        line("filename", release.filename, false);
        line("sha256", release.sha256, false);
        text += "size = " + std::to_string(release.size) + "\n";
        line("upstream_checksum", release.upstream_checksum, true);
        line("source", release.source_key, false);
        line("resolved_at", release.resolved_at, true);
    }
    return text;
}

void write_custom_lock(const std::filesystem::path &path, const CustomLock &lock,
                       std::string_view custom_file)
{
    // The lock pins every tracked source and its digest: a crash or a full disk must
    // leave the old file or the new one, never a truncated one.
    write_file_atomically(path, format_custom_lock(lock, custom_file));
}

SourceArtifact custom_release_artifact(const CustomRelease &release)
{
    SourceArtifact artifact;
    artifact.url = release.url;
    artifact.filename = release.filename;
    artifact.hash_algo = "sha256";
    artifact.checksum = release.sha256;
    return artifact;
}

} // namespace alfs::core
