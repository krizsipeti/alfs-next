#include "alfs/parser/HostRequirements.hpp"
#include "alfs/parser/EntityResolver.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <pugixml.hpp>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>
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
                throw std::runtime_error("Cannot read host requirements page: " + host_requirements.string());

            const std::string raw_xml((std::istreambuf_iterator<char>(input)),
                                      std::istreambuf_iterator<char>());
            EntityResolver entities;
            entities.load_book_entities(book_root);
            entities.load_inline_doctype(raw_xml, host_requirements.parent_path());

            pugi::xml_document document;
            const std::string expanded_xml = entities.expand(raw_xml);
            const auto parsed = document.load_string(expanded_xml.c_str());
            if (!parsed)
                throw std::runtime_error("Cannot parse host requirements page: " + host_requirements.string());

            const pugi::xpath_node script_node =
                document.select_node("//screen[@role='nodump']/userinput/literal");
            if (!script_node)
                throw std::runtime_error(
                    "No version-check.sh script found in " + host_requirements.string());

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

        HostRequirementsResult execute_script(const std::string &script,
                                              const std::filesystem::path &working_directory)
        {
            const auto script_path = working_directory / "version-check.sh";
            {
                std::ofstream output(script_path);
                if (!output)
                    throw std::runtime_error("Unable to write the temporary version-check.sh script.");
                output << script;
                if (!output)
                    throw std::runtime_error("Unable to finish writing version-check.sh.");
            }

            int pipe_fds[2] = {-1, -1};
            if (pipe(pipe_fds) != 0)
                throw std::runtime_error("Unable to capture host requirements check output.");

            const pid_t pid = fork();
            if (pid < 0)
            {
                close(pipe_fds[0]);
                close(pipe_fds[1]);
                throw std::runtime_error("Unable to start the host requirements check.");
            }
            if (pid == 0)
            {
                close(pipe_fds[0]);
                if (dup2(pipe_fds[1], STDOUT_FILENO) < 0 ||
                    dup2(pipe_fds[1], STDERR_FILENO) < 0)
                    _exit(126);
                close(pipe_fds[1]);
                if (chdir(working_directory.c_str()) != 0)
                    _exit(126);
                const std::string script_arg = script_path.string();
                execlp("bash", "bash", script_arg.c_str(), static_cast<char *>(nullptr));
                std::perror("bash");
                _exit(127);
            }

            close(pipe_fds[1]);
            HostRequirementsResult result;
            std::array<char, 4096> buffer{};
            while (true)
            {
                const ssize_t count = read(pipe_fds[0], buffer.data(), buffer.size());
                if (count > 0)
                {
                    result.output.append(buffer.data(), static_cast<size_t>(count));
                    continue;
                }
                if (count == 0)
                    break;
                if (errno == EINTR)
                    continue;
                close(pipe_fds[0]);
                throw std::runtime_error("Unable to read host requirements check output.");
            }
            close(pipe_fds[0]);

            int status = 0;
            while (waitpid(pid, &status, 0) < 0)
            {
                if (errno != EINTR)
                    throw std::runtime_error("Unable to wait for the host requirements check.");
            }
            result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
            result.passed = result.exit_code == 0 &&
                            result.output.find("ERROR:") == std::string::npos &&
                            result.output.find("FATAL:") == std::string::npos;
            return result;
        }
    } // namespace

    HostRequirementsResult HostRequirements::run(const std::filesystem::path &book_root)
    {
        return run_script(extract_script(book_root));
    }

    std::string HostRequirements::extract_script(const std::filesystem::path &book_root)
    {
        return read_version_check_script(book_root);
    }

    HostRequirementsResult HostRequirements::run_script(const std::string &script)
    {
        if (!script.starts_with("#!/bin/bash") ||
            script.find("ver_check") == std::string::npos)
            throw std::runtime_error(
                "Build plan does not contain a recognized version-check.sh script.");

        TemporaryDirectory temporary_directory;
        return execute_script(script, temporary_directory.path());
    }
} // namespace alfs::parser
