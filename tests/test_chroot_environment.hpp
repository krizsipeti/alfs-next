#pragma once

#include <array>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <sys/wait.h>

namespace test_helpers
{
    inline void prepare_chroot_bash(const std::filesystem::path &rootfs)
    {
        namespace fs = std::filesystem;
        const fs::path bash = fs::canonical("/bin/bash");
        fs::create_directories(rootfs / "bin");
        fs::copy_file(bash, rootfs / "bin/bash", fs::copy_options::overwrite_existing);

        FILE *dependencies = popen("ldd /bin/bash", "r");
        if (!dependencies)
            throw std::runtime_error("Unable to inspect bash runtime dependencies.");

        std::array<char, 4096> buffer{};
        int status = 0;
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
        status = pclose(dependencies);
        if (status == -1 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
            throw std::runtime_error("Unable to inspect bash runtime dependencies.");

        for (const fs::path &directory : {
                 fs::path("dev/shm"), fs::path("etc"), fs::path("proc"),
                 fs::path("root"), fs::path("run"), fs::path("sources"),
                 fs::path("sys"), fs::path("tmp")})
            fs::create_directories(rootfs / directory);
    }
}
