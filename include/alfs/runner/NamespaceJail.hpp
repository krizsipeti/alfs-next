#pragma once
#include "alfs/core/PackageNode.hpp"
#include <filesystem>
#include <string>
#include <map>

namespace alfs::runner
{
    class NamespaceJail
    {
    public:
        /// @brief Létrehozza a sandboxot a cél rootfs könyvtárával.
        ///
        /// @param rootfs_dir A build írásra kijelölt célfájlrendszere.
        explicit NamespaceJail(std::filesystem::path rootfs_dir);

        /// @brief Futtat egy parancssorozatot Bubblewrap izolált végrehajtási kontextusában.
        ///
        /// @param context HostCrossUser vagy chroot végrehajtási kontextus.
        /// @param script A bash alatt végrehajtandó parancssorozat.
        /// @param env A parancs környezeti változói.
        /// @param workdir A sandboxon belüli munkakönyvtár.
        /// @param env_preamble Opcionális host-cross környezeti előkészítés.
        /// @return A folyamat kilépési kódja, vagy -1 nem normál kilépéskor.
        /// @throws std::runtime_error Ha a folyamat indítása vagy várakozása sikertelen.
        int run_in_context(
            core::ExecContext context,
            const std::string &script,
            const std::map<std::string, std::string> &env,
            const std::filesystem::path &workdir,
            const std::string &env_preamble = "") const;

    private:
        std::filesystem::path rootfs_dir_;
    };
} // namespace alfs::runner
