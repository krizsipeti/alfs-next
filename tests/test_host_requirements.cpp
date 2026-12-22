#include "alfs/core/Config.hpp"
#include "alfs/core/Subprocess.hpp"
#include "alfs/parser/HostRequirements.hpp"
#include "alfs/runner/NamespaceJail.hpp"

#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::parser::HostRequirements;
using alfs::test::require;

/// @brief Writes a book whose Host System Requirements page holds a script.
/// @param root Book directory; created.
/// @param script Script text; XML text, so no `&` or `<`.
/// @throws std::runtime_error If the page cannot be written.
void write_book(const std::filesystem::path &root, const std::string &script)
{
    std::filesystem::create_directories(root / "chapter02");
    std::ofstream xml(root / "chapter02" / "hostreqs.xml");
    xml << "<!DOCTYPE sect1 [<!ENTITY min-kernel \"5.10\">]>"
           "<sect1><screen role=\"nodump\"><userinput><literal>"
        << script << "</literal></userinput></screen></sect1>";
    xml.close();
    require(xml.good(), "the host requirements page is written");
}

/// @brief Runs a book's script the way `build` and `check` do: in the Bubblewrap sandbox.
/// @param root Book directory.
/// @return Exit code, output, and whether the host passed.
/// @throws std::runtime_error If the script cannot be read or started.
alfs::parser::HostRequirementsResult run_book(const std::filesystem::path &root)
{
    return HostRequirements::run_script(HostRequirements::extract_script(root),
                                        alfs::runner::bubblewrap_program_path());
}

/// @brief Tells whether a call throws a given exception type.
/// @param call Call to make.
/// @return True when @p call threw an @p Exception.
/// @throws Whatever @p call throws other than @p Exception.
template <typename Exception, typename Call>
bool throws(Call call)
{
    try
    {
        call();
    }
    catch (const Exception &)
    {
        return true;
    }
    return false;
}

/// @brief Checks reading the script from a book and judging its output.
/// @throws std::runtime_error If a script is read or judged wrongly.
void test_extract_and_judge()
{
    const alfs::test::TempDir directory("alfs-host-requirements");

    write_book(directory / "passing",
               "#!/bin/bash\nver_check() { :; }\nprintf 'OK: host check passed\\n'\npwd\n");
    const auto passed = run_book(directory / "passing");
    require(passed.passed && passed.exit_code == 0, "a script without errors passes");
    require(passed.output.find("OK: host check passed") != std::string::npos,
            "the output is captured");
    require(passed.output.find("/alfs-host-check-") != std::string::npos,
            "the script runs in its temporary directory: " + passed.output);

    write_book(directory / "failing", "#!/bin/bash\nver_check() { :; }\n"
                                      "printf 'ERROR: missing host requirement\\n'\nexit 0\n");
    const auto failed = run_book(directory / "failing");
    require(!failed.passed && failed.exit_code == 0, "an ERROR: line fails the check");
    require(failed.output.find("ERROR: missing host requirement") != std::string::npos,
            "the error is in the output");

    write_book(directory / "nonzero", "#!/bin/bash\nver_check() { :; }\nexit 7\n");
    const auto nonzero = run_book(directory / "nonzero");
    require(!nonzero.passed && nonzero.exit_code == 7, "a nonzero exit fails the check");

    std::filesystem::create_directories(directory / "missing");
    require(throws<std::runtime_error>(
                [&] { (void)HostRequirements::extract_script(directory / "missing"); }),
            "a book without the page is refused");
    require(throws<std::runtime_error>(
                []
                {
                    (void)HostRequirements::run_script("#!/bin/bash\necho hello\n",
                                                       alfs::runner::bubblewrap_program_path());
                }),
            "a script that is not version-check.sh is refused");
}

/// @brief Checks the sandbox: the script reads the host, writes only its own directory, has
/// no network, and never runs without Bubblewrap.
/// @throws std::runtime_error If the script escapes the sandbox.
void test_sandbox()
{
    const alfs::test::TempDir home("alfs-host-requirements-home");
    const std::string script =
        "#!/bin/bash\nver_check() { :; }\n"
        "[ -x /bin/sh ] && echo 'OK: host visible'\n"
        "touch '" +
        (home / "escaped").string() +
        "' 2>/dev/null || echo 'OK: host read-only'\n"
        "touch ./scratch && echo 'OK: workdir writable'\n"
        "[ \"$(tail -n +3 /proc/net/dev | wc -l)\" -le 1 ] && echo 'OK: no network'\n"
        // Host sockets (session bus, agents) live in /run: only the directories
        // leading to the working directory may appear there.
        "shopt -s nullglob dotglob\n"
        "run_hidden=yes\n"
        "for entry in /run/*; do\n"
        "  case \"$PWD/\" in \"$entry\"/*) ;; *) run_hidden=no ;; esac\n"
        "done\n"
        "[ \"$run_hidden\" = yes ] && echo 'OK: host /run hidden'\n";
    const auto sandboxed =
        HostRequirements::run_script(script, alfs::runner::bubblewrap_program_path());
    require(sandboxed.passed, "the sandboxed script passes: " + sandboxed.output);
    for (const char *line : {"OK: host visible", "OK: host read-only", "OK: workdir writable",
                             "OK: no network", "OK: host /run hidden"})
        require(sandboxed.output.find(line) != std::string::npos,
                std::string(line) + " in: " + sandboxed.output);
    require(!std::filesystem::exists(home / "escaped"), "the script cannot write to the host");

    require(throws<std::invalid_argument>([&] { (void)HostRequirements::run_script(script, {}); }),
            "the script never runs without the sandbox");
    require(!std::filesystem::exists(home / "escaped"), "a refused script does not run");
}

/// @brief Checks that `alfs-builder check` runs the book's script in the sandbox too.
/// @throws std::runtime_error If the command fails or the script writes to the host.
void test_check_command()
{
    const alfs::test::TempDir directory("alfs-host-requirements-check");
    const std::filesystem::path escaped = directory / "escaped";
    std::string script = "#!/bin/bash\nver_check() { :; }\n";
    script += "touch '" + escaped.string() + "' 2>/dev/null || echo 'OK: host read-only'\n";
    script += "if [ \"$(tail -n +3 /proc/net/dev | wc -l)\" -le 1 ]; then\n";
    script += "    echo 'OK: no network'\nfi\n";
    write_book(directory / "book", script);
    const std::string config_path = (directory / "distro.toml").string();
    alfs::core::DistroConfig config;
    config.lfs_dir = (directory / "book").string();
    config.save_to_file(config_path);

    alfs::core::SubprocessRequest request;
    request.argv = {ALFS_BUILDER_PATH, "check", "--book", "lfs", "--config", config_path};
    request.timeout = std::chrono::minutes(2);
    const alfs::core::SubprocessResult run = alfs::core::run_subprocess(request);
    require(run.exit_code == 0, "check passes: " + run.output);
    require(run.output.find("Checking host requirements using the LFS book") != std::string::npos,
            "check names the book: " + run.output);
    require(run.output.find("OK: host read-only") != std::string::npos &&
                run.output.find("OK: no network") != std::string::npos,
            "the book's script runs in the sandbox: " + run.output);
    require(!std::filesystem::exists(escaped), "the book's script cannot write to the host");
}
} // namespace

/// @brief Runs the host requirements tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("extract_and_judge", test_extract_and_judge);
    cases.run("sandbox", test_sandbox);
    cases.run("check_command", test_check_command);
    return cases.finish();
}
