#pragma once

/// @file OwnershipMap.hpp
/// @brief Location, creation, and adoption of the rootless ownership map of a target rootfs.
///
/// @details A rootless build cannot change owners, so its `ChrootRoot` steps record the owner
/// every `chown` asked for in a TSV map (`<path>\t<uid>\t<gid>`, the last row of a path wins),
/// which `export_rootfs`, `deploy`, `image`, and package manifests apply. The map lives in the
/// rootfs it describes, `var/lib/alfs/ownership-map.tsv`, so it travels with the rootfs into
/// archives, images, and deployments, and no `--logs` option can pair a rootfs with another
/// build's map. Builds made before the map moved there kept it as `ownership-map.tsv` in
/// their logs directory; ensure_ownership_map() moves such a map into its rootfs.

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace alfs::runner
{
/// @brief Path of the ownership map below a target rootfs.
inline constexpr std::string_view kOwnershipMapPath = "var/lib/alfs/ownership-map.tsv";

/// @brief File name of the map in the logs directory of a build made before the map moved
/// into the rootfs.
inline constexpr std::string_view kLegacyOwnershipMapName = "ownership-map.tsv";

/// @brief Creates the ownership map of a rootfs, if missing, for a sandbox run that records
/// owners into it.
///
/// @details Bubblewrap binds the map into the sandbox by its host path, so a symbolic link
/// that a build step put in place of `var`, `var/lib`, `var/lib/alfs`, or the map would lead
/// the bind onto a host file. Each component is therefore opened without following links
/// (missing directories are created, mode 0777 less the umask), and the map must be a regular
/// file; it is created empty and restricted to mode 0600. Nothing else runs in the rootfs
/// until the sandbox has bound the map: the rootfs lock is exclusive, and no sandbox process
/// outlives its run.
///
/// @param rootfs Target rootfs (an existing directory, its own links resolved).
/// @return Host path of the map, free of symbolic links below @p rootfs.
/// @throws std::runtime_error If a component is a symbolic link or of the wrong type, or the
///     map cannot be created.
[[nodiscard]] std::filesystem::path prepare_ownership_map(const std::filesystem::path &rootfs);

/// @brief Tells whether a rootfs has its own ownership map.
///
/// @details Something of any type at the map's path counts, so a planted link is reported
/// by the reader instead of being mistaken for a missing map. The lookup resolves inside
/// @p rootfs.
///
/// @param rootfs Target rootfs.
/// @return True when an entry exists at `var/lib/alfs/ownership-map.tsv`.
/// @throws std::runtime_error If `var/lib/alfs` or the map cannot be looked up.
[[nodiscard]] bool has_ownership_map(const std::filesystem::path &rootfs);

/// @brief Reads the ownership map of a rootfs.
///
/// @details Every component resolves inside @p rootfs, as the chroot would resolve it, so a
/// planted link never leads the read onto a host file.
///
/// @param rootfs Target rootfs.
/// @return The map's text, or no value when the rootfs has no map.
/// @throws std::runtime_error If something other than a regular file is at the map's path, or
///     the map cannot be read.
[[nodiscard]] std::optional<std::string> read_ownership_map(const std::filesystem::path &rootfs);

/// @brief What ensure_ownership_map() did.
enum class OwnershipMapAdoption
{
    /// The rootfs already had its map; nothing changed.
    Present,
    /// The map of an earlier build of this rootfs was moved from the logs directory into it.
    Moved,
    /// The rootfs got an empty map; the logs directory held no map.
    Created,
    /// The rootfs got an empty map; the map in the logs directory belongs to another build
    /// (or the logs directory cannot tell) and stays where it is, unread.
    CreatedBesideLegacy,
};

/// @brief Gives a staged rootfs its own ownership map before a build records into it.
///
/// @details A rootfs that has its map keeps it, and the logs directory is not read. Otherwise
/// `<log_dir>/ownership-map.tsv` is moved into the rootfs (written atomically, mode 0600, then
/// removed from the logs directory) when it belongs to this rootfs: the rootfs holds
/// `var/lib/alfs/installed.json` (it is an existing build, not a new one at the same path),
/// and `<log_dir>/build-state.json` names this rootfs (through links, too). Every other rootfs
/// gets an empty map, so a later build never adds another rootfs's rows to it. A `--resume`
/// across the upgrade thus keeps one map, in the rootfs. A crash during the move leaves the
/// map in the logs directory, where the next run finds it again.
///
/// @param rootfs Target rootfs (an existing directory, its own links resolved).
/// @param log_dir Logs directory of the build; empty when there is none.
/// @return What was done, for the caller's message.
/// @throws std::runtime_error If the map cannot be created, moved, or checked (see
///     prepare_ownership_map()).
OwnershipMapAdoption ensure_ownership_map(const std::filesystem::path &rootfs,
                                          const std::filesystem::path &log_dir);
} // namespace alfs::runner
