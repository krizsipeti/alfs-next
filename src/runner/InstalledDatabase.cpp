#include "alfs/runner/InstalledDatabase.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <string_view>
#include <system_error>
#include <unistd.h>

namespace alfs::runner
{
    namespace
    {
        /// @brief Finds the first dotted numeric version token in display or archive text.
        ///
        /// @param text Package name or archive filename to inspect.
        /// @return Dotted numeric version token, or an empty string.
        /// @throws None.
        std::string find_version_token(std::string_view text)
        {
            for (std::size_t start = 0; start < text.size(); ++start)
            {
                if (std::isdigit(static_cast<unsigned char>(text[start])) == 0)
                    continue;

                std::size_t end = start;
                bool has_separator = false;
                while (end < text.size())
                {
                    if (std::isdigit(static_cast<unsigned char>(text[end])) != 0)
                    {
                        ++end;
                        continue;
                    }
                    if (text[end] == '.' && end + 1 < text.size() &&
                        std::isdigit(static_cast<unsigned char>(text[end + 1])) != 0)
                    {
                        has_separator = true;
                        ++end;
                        continue;
                    }
                    break;
                }
                if (has_separator)
                    return std::string(text.substr(start, end - start));
            }
            return {};
        }

        /// @brief Removes common source archive suffixes before version scanning.
        ///
        /// @param filename Source archive filename.
        /// @return Filename without its recognized archive suffix.
        /// @throws None.
        std::string archive_stem(std::string_view filename)
        {
            std::string stem(filename);
            constexpr std::array<std::string_view, 9> suffixes = {
                ".tar.gz", ".tar.xz", ".tar.bz2", ".tar.zst", ".tar.lz",
                ".tar.lzma", ".tgz", ".zip", ".tar"};
            for (const std::string_view suffix : suffixes)
            {
                if (stem.ends_with(suffix))
                {
                    stem.resize(stem.size() - suffix.size());
                    return stem;
                }
            }
            return stem;
        }
    } // namespace

    /// @brief Locates the target-resident installed package database.
    ///
    /// @param rootfs_dir Target root filesystem directory.
    /// @return Path to `var/lib/alfs/installed.json` under rootfs_dir.
    /// @throws None.
    std::filesystem::path installed_db_path(
        const std::filesystem::path &rootfs_dir)
    {
        return rootfs_dir / "var" / "lib" / "alfs" / "installed.json";
    }

    /// @brief Loads target package state, treating a missing file as an empty database.
    ///
    /// @param rootfs_dir Target root filesystem directory.
    /// @return Parsed database or a default database if no file exists.
    /// @throws std::runtime_error If the existing database cannot be opened or parsed.
    InstalledDatabase load_installed_database(
        const std::filesystem::path &rootfs_dir)
    {
        const std::filesystem::path path = installed_db_path(rootfs_dir);
        if (!std::filesystem::exists(path))
            return {};

        std::ifstream input(path);
        if (!input)
            throw std::runtime_error(
                "Cannot read installed package database: " + path.string());

        nlohmann::json contents;
        input >> contents;
        if (!contents.is_object())
            throw std::runtime_error(
                "Installed package database must contain a JSON object: " +
                path.string());
        return contents.get<InstalledDatabase>();
    }

    /// @brief Writes target package state through a temporary file and atomic rename.
    ///
    /// @param rootfs_dir Target root filesystem directory.
    /// @param db Database contents to persist.
    /// @throws std::runtime_error If the database cannot be written or replaced.
    void save_installed_database(
        const std::filesystem::path &rootfs_dir,
        const InstalledDatabase &db)
    {
        const std::filesystem::path path = installed_db_path(rootfs_dir);
        std::filesystem::create_directories(path.parent_path());
        const std::filesystem::path temporary_path =
            path.string() + ".tmp-" +
            std::to_string(static_cast<long long>(getpid()));

        std::ofstream output(temporary_path, std::ios::trunc);
        if (!output)
            throw std::runtime_error(
                "Cannot write installed package database: " +
                temporary_path.string());
        output << nlohmann::json(db).dump(2) << '\n';
        output.close();
        if (!output)
        {
            std::error_code cleanup_error;
            std::filesystem::remove(temporary_path, cleanup_error);
            throw std::runtime_error(
                "Failed while writing installed package database: " +
                temporary_path.string());
        }

        std::error_code rename_error;
        std::filesystem::rename(temporary_path, path, rename_error);
        if (rename_error)
        {
            std::error_code cleanup_error;
            std::filesystem::remove(temporary_path, cleanup_error);
            throw std::runtime_error(
                "Unable to update installed package database: " +
                rename_error.message());
        }
    }

    /// @brief Resolves a package version from explicit metadata or package naming.
    ///
    /// @param node Package node containing an optional version, name, and source list.
    /// @return Version text, or an empty string if no version is discoverable.
    /// @throws None.
    std::string infer_node_version(const core::PackageNode &node)
    {
        if (!node.version.empty())
            return node.version;

        std::string version = find_version_token(node.name);
        if (!version.empty())
            return version;

        const auto primary_archive = std::find_if(
            node.artifacts.begin(), node.artifacts.end(),
            [](const core::SourceArtifact &artifact)
            {
                return !artifact.is_patch && !artifact.filename.empty();
            });
        if (primary_archive == node.artifacts.end())
            return {};

        const std::filesystem::path filename(primary_archive->filename);
        return find_version_token(archive_stem(filename.filename().string()));
    }
} // namespace alfs::runner
