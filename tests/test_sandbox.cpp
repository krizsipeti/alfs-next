#include "alfs/runner/NamespaceJail.hpp"
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>

int main()
{
    namespace fs = std::filesystem;
    const auto temp_root = fs::temp_directory_path() /
                           ("alfs-next-sandbox-" +
                            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto rootfs = temp_root / "rootfs";
    fs::create_directories(rootfs / "etc");
    fs::create_directories(rootfs / "sources");

    alfs::runner::NamespaceJail sandbox(rootfs);
    const int status = sandbox.run_in_context(
        alfs::core::ExecContext::HostCrossUser,
        "test ! -w /etc/hostname && printf isolated > \"$LFS/etc/sandbox-result\"",
        {}, rootfs / "sources");
    assert(status == 0);

    std::ifstream result(rootfs / "etc" / "sandbox-result");
    std::string contents;
    result >> contents;
    assert(contents == "isolated");

    fs::remove_all(temp_root);
    std::cout << "Sandbox containment test passed!\n";
    return 0;
}
