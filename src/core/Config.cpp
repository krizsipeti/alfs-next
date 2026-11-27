#include "alfs/core/Config.hpp"
#include <fstream>
#include <stdexcept>
#include <toml++/toml.hpp>

namespace alfs::core
{
    DistroConfig DistroConfig::load_from_file(const std::string &path)
    {
        DistroConfig cfg;
        auto tbl = toml::parse_file(path);

        if (auto distro = tbl["distro"].as_table())
        {
            cfg.name = distro->get("name")->value_or(cfg.name);
            cfg.target_arch = distro->get("target_arch")->value_or(cfg.target_arch);
            cfg.init_system = distro->get("init_system")->value_or(cfg.init_system);
            cfg.jobs = distro->get("jobs")->value_or(cfg.jobs);
        }

        if (auto books = tbl["books"].as_table())
        {
            cfg.lfs_dir = books->get("lfs_dir")->value_or(cfg.lfs_dir);
            cfg.blfs_dir = books->get("blfs_dir")->value_or(cfg.blfs_dir);
            cfg.glfs_dir = books->get("glfs_dir")->value_or(cfg.glfs_dir);
            if (auto slfs_dir = books->get("slfs_dir"))
                cfg.slfs_dir = slfs_dir->value_or(cfg.slfs_dir);

            cfg.lfs_repo = books->get("lfs_repo")->value_or(cfg.lfs_repo);
            cfg.blfs_repo = books->get("blfs_repo")->value_or(cfg.blfs_repo);
            cfg.glfs_repo = books->get("glfs_repo")->value_or(cfg.glfs_repo);
            if (auto slfs_repo = books->get("slfs_repo"))
                cfg.slfs_repo = slfs_repo->value_or(cfg.slfs_repo);

            cfg.lfs_branch = books->get("lfs_branch")->value_or(cfg.lfs_branch);
            cfg.blfs_branch = books->get("blfs_branch")->value_or(cfg.blfs_branch);
            cfg.glfs_branch = books->get("glfs_branch")->value_or(cfg.glfs_branch);
            if (auto slfs_branch = books->get("slfs_branch"))
                cfg.slfs_branch = slfs_branch->value_or(cfg.slfs_branch);
        }

        if (auto deps = tbl["dependencies"].as_table())
        {
            cfg.include_recommended = deps->get("include_recommended")->value_or(cfg.include_recommended);
            cfg.include_optional = deps->get("include_optional")->value_or(cfg.include_optional);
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
                           {"target_arch", target_arch},
                           {"init_system", init_system},
                           {"jobs", jobs}}},
            {"books", toml::table{
                          {"lfs_dir", lfs_dir},
                          {"blfs_dir", blfs_dir},
                          {"glfs_dir", glfs_dir},
                          {"slfs_dir", slfs_dir},
                          {"lfs_repo", lfs_repo},
                          {"blfs_repo", blfs_repo},
                          {"glfs_repo", glfs_repo},
                          {"slfs_repo", slfs_repo},
                          {"lfs_branch", lfs_branch},
                          {"blfs_branch", blfs_branch},
                          {"glfs_branch", glfs_branch},
                          {"slfs_branch", slfs_branch}}},
            {"dependencies", toml::table{{"include_recommended", include_recommended}, {"include_optional", include_optional}}},
            {"selection", toml::table{{"packages", std::move(pkgs)}}}};

        std::ofstream out(path);
        if (!out)
        {
            throw std::runtime_error("Cannot open config file for writing: " + path);
        }
        out << root << "\n";
    }
} // namespace alfs::core
