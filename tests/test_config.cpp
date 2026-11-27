#include "alfs/core/Config.hpp"
#include "alfs/parser/BookFetcher.hpp"
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>

int main()
{
    using namespace alfs::core;

    const auto config_path = std::filesystem::temp_directory_path() /
                             ("alfs-next-config-" +
                              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                              ".toml");
    {
        std::ofstream config_file(config_path);
        if (!config_file)
        {
            std::cerr << "Failed to create temporary config file\n";
            return 1;
        }
        config_file << R"(
[books]
lfs_dir = "./books/lfs"
blfs_dir = "./books/blfs"
glfs_dir = "./books/glfs"
lfs_repo = "https://git.linuxfromscratch.org/lfs.git"
blfs_repo = "https://git.linuxfromscratch.org/blfs.git"
glfs_repo = "https://github.com/glfs-book/glfs"
lfs_branch = ""
blfs_branch = ""
glfs_branch = ""
)";
    }

    auto config = DistroConfig::load_from_file(config_path.string());
    assert(config.slfs_dir == "./books/slfs");
    assert(config.slfs_repo == "https://github.com/glfs-book/slfs");
    assert(config.slfs_branch.empty());

    config.slfs_dir = "./custom/slfs";
    config.slfs_branch = "test-branch";
    config.save_to_file(config_path.string());

    auto saved_config = DistroConfig::load_from_file(config_path.string());
    assert(saved_config.slfs_dir == "./custom/slfs");
    assert(saved_config.slfs_repo == "https://github.com/glfs-book/slfs");
    assert(saved_config.slfs_branch == "test-branch");

    const auto repos = alfs::parser::BookFetcher::default_repos(saved_config);
    assert(repos.size() == 4);
    assert(repos.back().name == "SLFS");
    assert(repos.back().target_dir == "./custom/slfs");
    assert(repos.back().repo_url == "https://github.com/glfs-book/slfs");

    std::filesystem::remove(config_path);
    std::cout << "All config tests passed!\n";
    return 0;
}
