#include "alfs/core/Config.hpp"
#include <algorithm>
#include <fstream>
#include <stdexcept>
#include <toml++/toml.hpp>

namespace alfs::core
{
    namespace
    {
        template <typename T>
        void read_value(const toml::table &table, const char *key, T &destination)
        {
            if (const auto *node = table.get(key))
                destination = node->value_or(destination);
        }
    } // namespace

    DistroConfig DistroConfig::load_from_file(const std::string &path)
    {
        DistroConfig cfg;
        bool profile_configured = false;
        auto tbl = toml::parse_file(path);

        if (auto distro = tbl["distro"].as_table())
        {
            read_value(*distro, "name", cfg.name);
            if (const auto *profile = distro->get("profile"))
            {
                cfg.profile = profile->value_or(cfg.profile);
                profile_configured = true;
            }
            read_value(*distro, "target_arch", cfg.target_arch);
            read_value(*distro, "init_system", cfg.init_system);
            read_value(*distro, "jobs", cfg.jobs);
        }

        if (auto books = tbl["books"].as_table())
        {
            read_value(*books, "lfs_dir", cfg.lfs_dir);
            read_value(*books, "mlfs_dir", cfg.mlfs_dir);
            read_value(*books, "blfs_dir", cfg.blfs_dir);
            read_value(*books, "glfs_dir", cfg.glfs_dir);
            read_value(*books, "slfs_dir", cfg.slfs_dir);
            read_value(*books, "lfs_repo", cfg.lfs_repo);
            read_value(*books, "mlfs_repo", cfg.mlfs_repo);
            read_value(*books, "blfs_repo", cfg.blfs_repo);
            read_value(*books, "glfs_repo", cfg.glfs_repo);
            read_value(*books, "slfs_repo", cfg.slfs_repo);
            read_value(*books, "lfs_branch", cfg.lfs_branch);
            read_value(*books, "blfs_branch", cfg.blfs_branch);
            read_value(*books, "glfs_branch", cfg.glfs_branch);
            read_value(*books, "slfs_branch", cfg.slfs_branch);
        }

        if (auto deps = tbl["dependencies"].as_table())
        {
            read_value(*deps, "include_recommended", cfg.include_recommended);
            read_value(*deps, "include_optional", cfg.include_optional);
        }

        if (auto build = tbl["build"].as_table())
            read_value(*build, "run_tests", cfg.run_tests);

        if (auto system = tbl["system"].as_table())
        {
            read_value(*system, "hostname", cfg.hostname);
            read_value(*system, "timezone", cfg.timezone);
            read_value(*system, "locale", cfg.locale);
            read_value(*system, "keymap", cfg.keymap);
            read_value(*system, "paper_size", cfg.paper_size);
            cfg.kernel_config_configured = system->get("kernel_config") != nullptr;
            read_value(*system, "kernel_config", cfg.kernel_config);
            read_value(*system, "root_device", cfg.root_device);
            read_value(*system, "root_fstype", cfg.root_fstype);
        }

        if (auto arr = tbl["selection"]["packages"].as_array())
        {
            cfg.selected_packages.clear();
            for (const auto &elem : *arr)
            {
                if (auto val = elem.value<std::string>())
                {
                    cfg.selected_packages.push_back(*val);
                }
            }
        }

        if (!profile_configured &&
            std::any_of(cfg.selected_packages.begin(), cfg.selected_packages.end(),
                        [](const std::string &package) { return package.starts_with("glfs:"); }))
        {
            cfg.profile = "glfs";
        }

        return cfg;
    }

    void DistroConfig::save_to_file(const std::string &path) const
    {
        toml::array pkgs;
        for (const auto &p : selected_packages)
        {
            pkgs.push_back(p);
        }

        toml::table root{
            {"distro", toml::table{
                           {"name", name},
                           {"profile", profile},
                           {"target_arch", target_arch},
                           {"init_system", init_system},
                           {"jobs", jobs}}},
            {"books", toml::table{
                          {"lfs_dir", lfs_dir},
                          {"mlfs_dir", mlfs_dir},
                          {"blfs_dir", blfs_dir},
                          {"glfs_dir", glfs_dir},
                          {"slfs_dir", slfs_dir},
                          {"lfs_repo", lfs_repo},
                          {"mlfs_repo", mlfs_repo},
                          {"blfs_repo", blfs_repo},
                          {"glfs_repo", glfs_repo},
                          {"slfs_repo", slfs_repo},
                          {"lfs_branch", lfs_branch},
                          {"blfs_branch", blfs_branch},
                          {"glfs_branch", glfs_branch},
                          {"slfs_branch", slfs_branch}}},
            {"dependencies", toml::table{{"include_recommended", include_recommended}, {"include_optional", include_optional}}},
            {"build", toml::table{{"run_tests", run_tests}}},
            {"system", toml::table{
                           {"hostname", hostname},
                           {"timezone", timezone},
                           {"locale", locale},
                           {"keymap", keymap},
                           {"paper_size", paper_size},
                           {"kernel_config", kernel_config},
                           {"root_device", root_device},
                           {"root_fstype", root_fstype}}},
            {"selection", toml::table{{"packages", std::move(pkgs)}}}};

        std::ofstream out(path);
        if (!out)
        {
            throw std::runtime_error("Cannot open config file for writing: " + path);
        }
        out << root << "\n";
    }
} // namespace alfs::core
