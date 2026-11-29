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
        static std::string extract_script(const std::filesystem::path &book_root);
        static HostRequirementsResult run_script(const std::string &script);
        static HostRequirementsResult run(const std::filesystem::path &book_root);
    };
} // namespace alfs::parser
