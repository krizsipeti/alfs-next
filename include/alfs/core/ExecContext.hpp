#pragma once

#include <nlohmann/json.hpp>

namespace alfs::core
{

/// @brief Sandbox context a build step runs in (see `NamespaceJail`).
///
/// @details `HostCrossUser` runs against the read-only host with the target
/// rootfs writable; `ChrootRoot` (UID/GID 0) and `ChrootUnprivileged`
/// (UID/GID 65534) run with the target rootfs bound to `/`.
enum class ExecContext
{
    HostCrossUser,
    ChrootRoot,
    ChrootUnprivileged
};

// NOLINTNEXTLINE(*-avoid-c-arrays): the macro declares the mapping table.
NLOHMANN_JSON_SERIALIZE_ENUM(ExecContext,
                             {{ExecContext::HostCrossUser, "host_cross_user"},
                              {ExecContext::ChrootRoot, "chroot_root"},
                              {ExecContext::ChrootUnprivileged, "chroot_unprivileged"}})

} // namespace alfs::core
