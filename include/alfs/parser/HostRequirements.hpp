#pragma once

#include <filesystem>
#include <string>
#include <vector>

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

    /// @brief Runs a version-check.sh script and judges its output.
    ///
    /// @details With @p bubblewrap, the script runs in a sandbox that sees
    /// the host read-only, has no network, a private /tmp, and only its own
    /// working directory writable: the script comes from a build plan, and
    /// it only needs to inspect the host's tools.
    ///
    /// @param script Script text; must be the book's version-check.sh.
    /// @param bubblewrap Bubblewrap program to run it in, or empty to run it directly.
    /// @return Exit code, output, and whether the host passed.
    /// @throws std::runtime_error If the script is not recognized or cannot be started.
    static HostRequirementsResult run_script(const std::string &script,
                                             const std::filesystem::path &bubblewrap = {});
    static HostRequirementsResult run(const std::filesystem::path &book_root);
};
} // namespace alfs::parser
