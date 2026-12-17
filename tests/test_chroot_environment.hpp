#pragma once

#include <array>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>

#include <sys/wait.h>

namespace test_helpers
{
/// @brief Copies the shared libraries a host program needs into a rootfs.
/// @param rootfs Test root filesystem.
/// @param program Host program to inspect with ldd.
/// @throws std::runtime_error If ldd fails.
inline void copy_runtime_dependencies(const std::filesystem::path &rootfs,
                                      const std::filesystem::path &program)
{
    namespace fs = std::filesystem;
    const std::string command = "ldd '" + program.string() + "'";
    FILE *dependencies = popen(command.c_str(), "r");
    if (!dependencies)
        throw std::runtime_error("Unable to inspect runtime dependencies of " + program.string());

    std::array<char, 4096> buffer{};
    while (fgets(buffer.data(), static_cast<int>(buffer.size()), dependencies))
    {
        const std::string line(buffer.data());
        std::string dependency;
        const size_t arrow = line.find("=>");
        if (arrow != std::string::npos)
        {
            const size_t begin = line.find_first_not_of(" \t", arrow + 2);
            if (begin != std::string::npos)
                dependency = line.substr(begin, line.find_first_of(" \t\n", begin) - begin);
        }
        else
        {
            const size_t begin = line.find_first_not_of(" \t");
            if (begin != std::string::npos && line[begin] == '/')
                dependency = line.substr(begin, line.find_first_of(" \t\n", begin) - begin);
        }

        if (dependency.empty())
            continue;
        const fs::path source(dependency);
        if (!source.is_absolute() || !fs::is_regular_file(source))
            continue;
        const fs::path destination = rootfs / source.relative_path();
        fs::create_directories(destination.parent_path());
        fs::copy_file(source, destination, fs::copy_options::overwrite_existing);
    }
    const int status = pclose(dependencies);
    if (status == -1 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error("Unable to inspect runtime dependencies of " + program.string());
}

/// @brief Copies a host program and its libraries to `<rootfs>/usr/bin/<name>`.
/// @param rootfs Test root filesystem.
/// @param name Program name, looked up in /usr/bin and /bin.
/// @throws std::runtime_error If the program is missing or ldd fails.
inline void copy_host_program(const std::filesystem::path &rootfs, const std::string &name)
{
    namespace fs = std::filesystem;
    for (const fs::path &directory : {fs::path("/usr/bin"), fs::path("/bin")})
    {
        std::error_code ec;
        const fs::path program = fs::canonical(directory / name, ec);
        if (ec || !fs::is_regular_file(program))
            continue;
        fs::create_directories(rootfs / "usr/bin");
        fs::copy_file(program, rootfs / "usr/bin" / name, fs::copy_options::overwrite_existing);
        copy_runtime_dependencies(rootfs, program);
        return;
    }
    throw std::runtime_error("Host program not found: " + name);
}

inline void prepare_chroot_bash(const std::filesystem::path &rootfs)
{
    namespace fs = std::filesystem;
    const fs::path bash = fs::canonical("/bin/bash");
    fs::create_directories(rootfs / "bin");
    fs::copy_file(bash, rootfs / "bin/bash", fs::copy_options::overwrite_existing);
    copy_runtime_dependencies(rootfs, bash);

    for (const fs::path &directory :
         {fs::path("dev/shm"), fs::path("etc"), fs::path("proc"), fs::path("root"), fs::path("run"),
          fs::path("sources"), fs::path("sys"), fs::path("tmp")})
        fs::create_directories(rootfs / directory);
}
} // namespace test_helpers
