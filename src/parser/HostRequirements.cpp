#include "alfs/parser/HostRequirements.hpp"

#include "alfs/core/Subprocess.hpp"
#include "alfs/parser/EntityResolver.hpp"

#include <pugixml.hpp>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <vector>

namespace alfs::parser
{
namespace
{
class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern =
            (std::filesystem::temp_directory_path() / "alfs-host-check-XXXXXX").string();
        std::vector<char> writable_pattern(pattern.begin(), pattern.end());
        writable_pattern.push_back('\0');
        char *created = mkdtemp(writable_pattern.data());
        if (!created)
            throw std::runtime_error("Unable to create a temporary directory for the host check.");
        path_ = created;
    }

    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    TemporaryDirectory(TemporaryDirectory &&) = delete;
    TemporaryDirectory &operator=(TemporaryDirectory &&) = delete;
    ~TemporaryDirectory()
    {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    const std::filesystem::path &path() const { return path_; }

private:
    std::filesystem::path path_;
};

std::string read_version_check_script(const std::filesystem::path &book_root)
{
    const auto host_requirements = book_root / "chapter02" / "hostreqs.xml";
    std::ifstream input(host_requirements);
    if (!input)
        throw std::runtime_error("Cannot read host requirements page: " +
                                 host_requirements.string());

    const std::string raw_xml((std::istreambuf_iterator<char>(input)),
                              std::istreambuf_iterator<char>());
    EntityResolver entities;
    entities.load_book_entities(book_root);
    entities.load_inline_doctype(raw_xml, host_requirements.parent_path());

    pugi::xml_document document;
    const std::string expanded_xml = entities.expand(raw_xml);
    const auto parsed = document.load_string(expanded_xml.c_str());
    if (!parsed)
        throw std::runtime_error("Cannot parse host requirements page: " +
                                 host_requirements.string());

    const pugi::xpath_node script_node =
        document.select_node("//screen[@role='nodump']/userinput/literal");
    if (!script_node)
        throw std::runtime_error("No version-check.sh script found in " +
                                 host_requirements.string());

    const char *script = script_node.node().text().get();
    if (!script || *script == '\0')
        throw std::runtime_error("The version-check.sh script is empty.");
    const std::string script_text = script;
    if (!script_text.starts_with("#!/bin/bash") ||
        script_text.find("ver_check") == std::string::npos)
        throw std::runtime_error(
            "The host requirements page does not contain a recognized version-check.sh script.");
    return script_text;
}

/// @brief Writes the script into a temporary directory and runs it there in Bubblewrap.
///
/// @details The sandbox sees the host read-only, has no network, its own /dev,
/// /proc, and /tmp, an empty /run (which hides the sockets the host keeps
/// there, such as the session bus or an ssh agent), and only
/// @p working_directory writable.
///
/// @param script Script text.
/// @param working_directory Temporary directory for the script and its output.
/// @param bubblewrap Bubblewrap program.
/// @return Exit code, output, and whether the host passed.
/// @throws std::runtime_error If the script cannot be written or the sandbox cannot be started.
HostRequirementsResult execute_script(const std::string &script,
                                      const std::filesystem::path &working_directory,
                                      const std::filesystem::path &bubblewrap)
{
    const auto script_path = working_directory / "version-check.sh";
    {
        std::ofstream output(script_path);
        if (!output)
            throw std::runtime_error("Unable to write the temporary version-check.sh script.");
        output << script;
        output.close();
        if (!output)
            throw std::runtime_error("Unable to finish writing version-check.sh.");
    }

    const std::string work = working_directory.string();
    core::SubprocessRequest request;
    request.argv = {bubblewrap.string(),
                    "--unshare-all",
                    "--die-with-parent",
                    "--new-session",
                    "--ro-bind",
                    "/",
                    "/",
                    "--dev",
                    "/dev",
                    "--proc",
                    "/proc",
                    "--tmpfs",
                    "/tmp",
                    "--tmpfs",
                    "/run",
                    "--bind",
                    work,
                    work,
                    "--chdir",
                    work,
                    "--",
                    "/bin/bash",
                    script_path.string()};
    request.working_directory = working_directory;
    const core::SubprocessResult run = core::run_subprocess(request);
    if (!run.start_error.empty())
        throw std::runtime_error("Cannot start the host requirements sandbox (" +
                                 bubblewrap.string() + "): " + run.start_error);
    HostRequirementsResult result;
    result.output = run.output;
    result.exit_code = run.exit_code;
    result.passed = result.exit_code == 0 && result.output.find("ERROR:") == std::string::npos &&
                    result.output.find("FATAL:") == std::string::npos;
    return result;
}
} // namespace

std::string HostRequirements::extract_script(const std::filesystem::path &book_root)
{
    return read_version_check_script(book_root);
}

HostRequirementsResult HostRequirements::run_script(const std::string &script,
                                                    const std::filesystem::path &bubblewrap)
{
    // There is no unsandboxed way: the script comes from a plan or a book checkout.
    if (bubblewrap.empty())
        throw std::invalid_argument(
            "version-check.sh runs only in a Bubblewrap sandbox, and no bwrap was given.");
    if (!script.starts_with("#!/bin/bash") || script.find("ver_check") == std::string::npos)
        throw std::runtime_error(
            "Build plan does not contain a recognized version-check.sh script.");

    const TemporaryDirectory temporary_directory;
    return execute_script(script, temporary_directory.path(), bubblewrap);
}
} // namespace alfs::parser
