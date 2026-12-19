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
    /// @brief Reads the `version-check.sh` script from a book's Host System Requirements page.
    /// @param book_root LFS or MLFS book checkout.
    /// @return Script text.
    /// @throws std::runtime_error If the page cannot be read or holds no recognized script.
    static std::string extract_script(const std::filesystem::path &book_root);

    /// @brief Runs a version-check.sh script in a sandbox and judges its output.
    ///
    /// @details The script runs in Bubblewrap: it sees the host read-only,
    /// has no network, a private /tmp, and only its own temporary working
    /// directory writable. It comes from a build plan (`build`) or a book
    /// checkout (`check`) and only needs to inspect the host's tools, so it
    /// never runs outside the sandbox.
    ///
    /// @param script Script text; must be the book's version-check.sh.
    /// @param bubblewrap Bubblewrap program to run it in (`runner::bubblewrap_program_path()`).
    /// @return Exit code, output, and whether the host passed.
    /// @throws std::invalid_argument If @p bubblewrap is empty.
    /// @throws std::runtime_error If the script is not recognized or cannot be started.
    static HostRequirementsResult run_script(const std::string &script,
                                             const std::filesystem::path &bubblewrap);
};
} // namespace alfs::parser
