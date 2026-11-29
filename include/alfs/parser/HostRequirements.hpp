#pragma once

#include <filesystem>
#include <string>

namespace alfs::parser
{
    struct HostRequirementsResult
    {
        int exit_code = -1;
        std::string output;
        bool passed = false;
    };

    class HostRequirements
    {
    public:
        static HostRequirementsResult run(const std::filesystem::path &book_root);
    };
} // namespace alfs::parser
