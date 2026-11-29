#include "alfs/core/Config.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/parser/BookFetcher.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/parser/DependencyResolver.hpp"
#include "alfs/tui/ConfigMenu.hpp"
#include "alfs/runner/Executor.hpp"
#include <CLI/CLI.hpp>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <iostream>
#include <vector>

int main(int argc, char **argv)
{
    CLI::App app{"alfs-next: Modern Unified LFS/MLFS/BLFS/GLFS/SLFS Builder"};
    app.set_help_flag("-h,--help", "Print this help message and exit");
    app.require_subcommand(1);

    std::string cfg_path = "distro.toml";
    bool fetch_books = false;
    bool update_books = false;

    auto *fetch_cmd = app.add_subcommand("fetch", "Clone or update LFS/MLFS/BLFS/GLFS/SLFS XML book repositories");
    fetch_cmd->add_option("-c,--config", cfg_path, "Path to distro.toml");
    fetch_cmd->add_flag("-u,--update", update_books, "Pull latest commits if repositories already exist");

    auto *menu_cmd = app.add_subcommand("menu", "Interactive TUI package & distro configurator");
    menu_cmd->add_option("-c,--config", cfg_path, "Path to distro.toml");
    menu_cmd->add_flag("--fetch-books", fetch_books, "Clone missing XML books before opening menu");

    std::string plan_out = "build-plan.json";
    std::string rules_path = "rules/cycle_breakers.toml";
    auto *plan_cmd = app.add_subcommand("plan", "Resolve multi-book XML into deterministic build-plan.json");
    plan_cmd->add_option("-c,--config", cfg_path, "Input distro.toml");
    plan_cmd->add_option("-o,--out", plan_out, "Output build-plan.json");
    plan_cmd->add_option("-r,--rules", rules_path, "Cycle breaker TOML rules");
    plan_cmd->add_flag("--fetch-books", fetch_books, "Clone missing XML books before resolving plan");

    std::string plan_in = "build-plan.json";
    alfs::runner::BuildOptions build_opts;
    int jobs_override = 0;
    auto *build_cmd = app.add_subcommand("build", "Execute build-plan.json inside isolated namespaces");
    build_cmd->add_option("-p,--plan", plan_in, "Input build-plan.json");
    build_cmd->add_option("-c,--config", cfg_path, "Optional build configuration for default options");
    build_cmd->add_option("--rootfs", build_opts.rootfs_dir, "Target LFS rootfs directory");
    build_cmd->add_option("--output", build_opts.output_file, "Output rootfs archive (.tar.zst)");
    build_cmd->add_option("-j,--jobs", jobs_override, "Parallel build jobs (overrides config)")
        ->check(CLI::PositiveNumber);
    build_cmd->add_flag("--tests", build_opts.run_tests, "Run package test suites");
    build_cmd->add_flag("--dry-run", build_opts.dry_run, "Print commands without executing");
    build_cmd->add_flag("--resume", build_opts.resume,
                        "Resume from completed build nodes in logs/build-state.json");

    CLI11_PARSE(app, argc, argv);

    try
    {
        if (*fetch_cmd)
        {
            alfs::core::DistroConfig cfg;
            if (std::filesystem::exists(cfg_path))
            {
                cfg = alfs::core::DistroConfig::load_from_file(cfg_path);
            }
            alfs::parser::BookFetcher::sync_all(cfg, update_books);
        }
        else if (*menu_cmd)
        {
            alfs::core::DistroConfig cfg;
            if (std::filesystem::exists(cfg_path))
            {
                cfg = alfs::core::DistroConfig::load_from_file(cfg_path);
            }
            if (fetch_books)
            {
                alfs::parser::BookFetcher::sync_all(cfg, false);
            }
            alfs::parser::BookFetcher::validate_repositories(cfg);
            std::vector<alfs::core::PackageNode> all_pkgs;
            for (auto [dir, src] : {
                     std::pair{cfg.lfs_dir, alfs::core::BookSource::LFS},
                     std::pair{cfg.mlfs_dir, alfs::core::BookSource::MLFS},
                     std::pair{cfg.blfs_dir, alfs::core::BookSource::BLFS},
                     std::pair{cfg.glfs_dir, alfs::core::BookSource::GLFS},
                     std::pair{cfg.slfs_dir, alfs::core::BookSource::SLFS}})
            {
                auto loader = alfs::parser::make_book_loader(src, cfg.init_system);
                auto loaded = loader->load_book_directory(dir);
                all_pkgs.insert(all_pkgs.end(), loaded.begin(), loaded.end());
            }
            if (alfs::tui::ConfigMenu::run(cfg, all_pkgs))
            {
                cfg.save_to_file(cfg_path);
                std::cout << "Saved configuration to " << cfg_path << "\n";
            }
        }
        else if (*plan_cmd)
        {
            auto cfg = alfs::core::DistroConfig::load_from_file(cfg_path);
            if (fetch_books)
            {
                alfs::parser::BookFetcher::sync_all(cfg, false);
            }
            alfs::parser::BookFetcher::validate_repositories(cfg);
            std::vector<alfs::core::PackageNode> all_pkgs;
            for (auto [dir, src] : {
                     std::pair{cfg.lfs_dir, alfs::core::BookSource::LFS},
                     std::pair{cfg.mlfs_dir, alfs::core::BookSource::MLFS},
                     std::pair{cfg.blfs_dir, alfs::core::BookSource::BLFS},
                     std::pair{cfg.glfs_dir, alfs::core::BookSource::GLFS},
                     std::pair{cfg.slfs_dir, alfs::core::BookSource::SLFS}})
            {
                auto loader = alfs::parser::make_book_loader(src, cfg.init_system);
                auto loaded = loader->load_book_directory(dir);
                all_pkgs.insert(all_pkgs.end(), loaded.begin(), loaded.end());
            }
            alfs::parser::DependencyResolver resolver;
            resolver.load_cycle_breakers(rules_path);
            auto plan = resolver.resolve(all_pkgs, cfg);
            for (const auto &repo : alfs::parser::BookFetcher::default_repos(cfg))
            {
                if (std::filesystem::exists(std::filesystem::path(repo.target_dir) / ".git"))
                {
                    std::string key = repo.name;
                    std::transform(key.begin(), key.end(), key.begin(),
                                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                    plan.book_revisions[key] = alfs::parser::BookFetcher::current_revision(repo);
                }
            }
            alfs::core::save_build_plan(plan, plan_out);
            std::cout << "Generated " << plan_out << " with "
                      << plan.execution_order.size() << " build steps.\n";
            for (const auto &warning : plan.warnings)
                std::cerr << "[WARN] " << warning << "\n";
        }
        else if (*build_cmd)
        {
            if (std::filesystem::exists(cfg_path))
            {
                const auto cfg = alfs::core::DistroConfig::load_from_file(cfg_path);
                build_opts.jobs = jobs_override > 0 ? jobs_override : cfg.jobs;
                build_opts.run_tests = cfg.run_tests || build_opts.run_tests;
            }
            else if (jobs_override > 0)
            {
                build_opts.jobs = jobs_override;
            }
            auto plan = alfs::core::load_build_plan(plan_in);
            alfs::runner::Executor exec(build_opts);
            return exec.execute_plan(plan) ? 0 : 1;
        }
    }
    catch (const std::exception &ex)
    {
        std::cerr << "Fatal error: " << ex.what() << "\n";
        return 1;
    }
    return 0;
}
