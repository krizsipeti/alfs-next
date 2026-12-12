#include "alfs/core/Config.hpp"
#include "alfs/core/BuildPlan.hpp"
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

    /// @brief Parses TOML settings and records explicitly supplied system fields.
    ///
    /// @param path Path to the TOML configuration file.
    /// @return Parsed settings and explicit-field metadata.
    /// @throws std::runtime_error If TOML parsing fails.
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
            read_value(*books, "custom_file", cfg.custom_file);
        }

        if (auto deps = tbl["dependencies"].as_table())
        {
            read_value(*deps, "include_recommended", cfg.include_recommended);
            read_value(*deps, "include_optional", cfg.include_optional);
            read_value(*deps, "mta", cfg.mta);
        }

        if (auto build = tbl["build"].as_table())
        {
            read_value(*build, "run_tests", cfg.run_tests);
            const auto *test_level_node = build->get("test_level");
            const bool test_level_configured = test_level_node != nullptr;
            if (test_level_node != nullptr)
            {
                const auto test_level = test_level_node->value<std::string>();
                if (!test_level)
                {
                    throw std::runtime_error(
                        "Invalid [build].test_level: expected a string value");
                }
                cfg.test_level = *test_level;
            }
            if (!test_level_configured && cfg.run_tests)
            {
                cfg.test_level = "all";
            }
            if (cfg.test_level != "none" && cfg.test_level != "critical" &&
                cfg.test_level != "all")
            {
                throw std::runtime_error(
                    "Invalid [build].test_level '" + cfg.test_level +
                    "': expected none, critical, or all");
            }
            cfg.run_tests = cfg.test_level != "none";
            read_value(*build, "cache_dir", cfg.cache_dir);
            read_value(*build, "source_cache_dir", cfg.source_cache_dir);
            read_value(*build, "del_la_files", cfg.del_la_files);
            read_value(*build, "strip", cfg.strip_binaries);
            read_value(*build, "save_temp_system", cfg.save_temp_system);
            read_value(*build, "temp_system_output", cfg.temp_system_output);
            read_value(*build, "track_files", cfg.track_files);
            read_value(*build, "track_method", cfg.track_method);
            if (cfg.track_method != "auto" && cfg.track_method != "overlay" &&
                cfg.track_method != "snapshot")
                throw std::runtime_error("Invalid [build].track_method '" + cfg.track_method +
                                         "'; expected auto, overlay, or snapshot.");
            read_value(*build, "package_format", cfg.package_format);
            read_value(*build, "package_dir", cfg.package_dir);
            if (cfg.package_format != "none" &&
                cfg.package_format != "tar.zst" &&
                cfg.package_format != "deb" &&
                cfg.package_format != "pacman")
            {
                throw std::runtime_error(
                    "Invalid [build].package_format '" + cfg.package_format +
                    "': expected none, tar.zst, deb, or pacman");
            }
            read_value(*build, "optimize_preset", cfg.optimize_preset);
            read_value(*build, "cflags", cfg.cflags);
            read_value(*build, "cxxflags", cfg.cxxflags);
            read_value(*build, "ldflags", cfg.ldflags);
            read_value(*build, "rustflags", cfg.rustflags);
        }

        if (auto mirrors_table = tbl["mirrors"].as_table())
        {
            cfg.mirrors.clear();
            for (const auto &[suffix, node] : *mirrors_table)
            {
                if (const auto target = node.value<std::string>();
                    target && !suffix.str().empty())
                {
                    cfg.mirrors.insert_or_assign(
                        std::string(suffix.str()), *target);
                }
            }
        }

        if (auto system = tbl["system"].as_table())
        {
            cfg.hostname_configured = system->get("hostname") != nullptr;
            cfg.timezone_configured = system->get("timezone") != nullptr;
            cfg.locale_configured = system->get("locale") != nullptr;
            cfg.keymap_configured = system->get("keymap") != nullptr;
            read_value(*system, "hostname", cfg.hostname);
            read_value(*system, "timezone", cfg.timezone);
            read_value(*system, "locale", cfg.locale);
            read_value(*system, "keymap", cfg.keymap);
            read_value(*system, "paper_size", cfg.paper_size);
            cfg.kernel_config_configured = system->get("kernel_config") != nullptr;
            read_value(*system, "kernel_config", cfg.kernel_config);
            cfg.root_device_configured = system->get("root_device") != nullptr;
            cfg.root_fstype_configured = system->get("root_fstype") != nullptr;
            read_value(*system, "root_device", cfg.root_device);
            read_value(*system, "root_fstype", cfg.root_fstype);
            cfg.network_device_configured =
                system->get("network_device") != nullptr;
            cfg.ip_address_configured = system->get("ip_address") != nullptr;
            cfg.gateway_configured = system->get("gateway") != nullptr;
            cfg.dns_server_configured = system->get("dns_server") != nullptr;
            cfg.domain_name_configured = system->get("domain_name") != nullptr;
            read_value(*system, "network_device", cfg.network_device);
            read_value(*system, "ip_address", cfg.ip_address);
            read_value(*system, "gateway", cfg.gateway);
            read_value(*system, "dns_server", cfg.dns_server);
            read_value(*system, "domain_name", cfg.domain_name);
        }

        if (auto image = tbl["image"].as_table())
        {
            read_value(*image, "output", cfg.image_output);
            read_value(*image, "format", cfg.image_format);
            read_value(*image, "boot_mode", cfg.image_boot_mode);
            read_value(*image, "size", cfg.image_size);
            read_value(*image, "esp_size_mb", cfg.image_esp_size_mb);
            read_value(*image, "generate_initramfs", cfg.image_generate_initramfs);
            read_value(*image, "kernel_cmdline", cfg.image_kernel_cmdline);
            if (cfg.image_format != "raw" && cfg.image_format != "qcow2")
                throw std::runtime_error("Image format must be raw or qcow2.");
            if (cfg.image_boot_mode != "hybrid" && cfg.image_boot_mode != "uefi" &&
                cfg.image_boot_mode != "bios")
                throw std::runtime_error("Image boot mode must be hybrid, uefi, or bios.");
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

    /// @brief Writes all current distribution settings and synchronizes the legacy test flag.
    ///
    /// @param path Destination path for the configuration file.
    /// @throws std::runtime_error If the test level is invalid or the file cannot be opened.
    void DistroConfig::save_to_file(const std::string &path)
    {
        if (test_level != "none" && test_level != "critical" && test_level != "all")
        {
            throw std::runtime_error(
                "Invalid [build].test_level '" + test_level +
                "': expected none, critical, or all");
        }
        run_tests = test_level != "none";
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
                          {"slfs_branch", slfs_branch},
                          {"custom_file", custom_file}}},
            {"dependencies", toml::table{
                                 {"include_recommended", include_recommended},
                                 {"include_optional", include_optional},
                                 {"mta", mta}}},
            {"build", toml::table{
                          {"test_level", test_level},
                          {"run_tests", run_tests},
                          {"cache_dir", cache_dir},
                          {"source_cache_dir", source_cache_dir},
                          {"del_la_files", del_la_files},
                          {"strip", strip_binaries},
                          {"save_temp_system", save_temp_system},
                          {"temp_system_output", temp_system_output},
                          {"track_files", track_files},
                          {"track_method", track_method},
                          {"package_format", package_format},
                          {"package_dir", package_dir},
                          {"optimize_preset", optimize_preset},
                          {"cflags", cflags},
                          {"cxxflags", cxxflags},
                          {"ldflags", ldflags},
                          {"rustflags", rustflags}}},
            {"system", toml::table{
                           {"hostname", hostname},
                           {"timezone", timezone},
                           {"locale", locale},
                           {"keymap", keymap},
                           {"paper_size", paper_size},
                           {"kernel_config", kernel_config},
                           {"root_device", root_device},
                           {"root_fstype", root_fstype},
                           {"network_device", network_device},
                           {"ip_address", ip_address},
                           {"gateway", gateway},
                           {"dns_server", dns_server},
                           {"domain_name", domain_name}}},
            {"image", toml::table{{"output", image_output}, {"format", image_format},
                                   {"boot_mode", image_boot_mode}, {"size", image_size},
                                   {"esp_size_mb", static_cast<std::int64_t>(image_esp_size_mb)},
                                   {"generate_initramfs", image_generate_initramfs},
                                   {"kernel_cmdline", image_kernel_cmdline}}},
            {"selection", toml::table{{"packages", std::move(pkgs)}}}};

        if (!mirrors.empty())
        {
            toml::table mirror_table;
            for (const auto &[prefix, replacement] : mirrors)
            {
                if (prefix.empty())
                    continue;
                mirror_table.insert(prefix, replacement);
            }
            root.insert("mirrors", std::move(mirror_table));
        }

        std::ofstream out(path);
        if (!out)
        {
            throw std::runtime_error("Cannot open config file for writing: " + path);
        }
        out << root << "\n";
    }

    /// @brief Copies only explicitly configured system values onto a build plan.
    ///
    /// @param system System settings stored in the loaded build plan.
    void DistroConfig::apply_system_overrides(SystemConfig &system) const
    {
        if (hostname_configured)
            system.hostname = hostname;
        if (timezone_configured)
            system.timezone = timezone;
        if (locale_configured)
            system.locale = locale;
        if (keymap_configured)
            system.keymap = keymap;
        if (kernel_config_configured)
            system.kernel_config = kernel_config;
        if (root_device_configured)
            system.root_device = root_device;
        if (root_fstype_configured)
            system.root_fstype = root_fstype;
        if (network_device_configured)
            system.network_device = network_device;
        if (ip_address_configured)
            system.ip_address = ip_address;
        if (gateway_configured)
            system.gateway = gateway;
        if (dns_server_configured)
            system.dns_server = dns_server;
        if (domain_name_configured)
            system.domain_name = domain_name;
    }

    /// @brief Resolves the selected optimization preset into concrete environment flags.
    ///
    /// @return Flags for none, safe, native, or custom optimization.
    /// @throws std::runtime_error If optimize_preset is not supported.
    OptimizationFlags DistroConfig::effective_optimization_flags() const
    {
        if (optimize_preset == "none")
            return {};
        if (optimize_preset == "safe")
        {
            return {
                "-O2 -pipe",
                "-O2 -pipe",
                "-Wl,-O1,--as-needed",
                "-C opt-level=2"};
        }
        if (optimize_preset == "native")
        {
            return {
                "-O3 -pipe -march=native",
                "-O3 -pipe -march=native",
                "-Wl,-O1,--as-needed",
                "-C target-cpu=native -C opt-level=3"};
        }
        if (optimize_preset == "custom")
        {
            return {cflags, cxxflags, ldflags, rustflags};
        }
        throw std::runtime_error(
            "Unsupported optimization preset '" + optimize_preset +
            "'; expected none, safe, native, or custom.");
    }
} // namespace alfs::core
