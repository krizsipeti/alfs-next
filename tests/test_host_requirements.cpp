#include "alfs/parser/HostRequirements.hpp"
#include "alfs/runner/NamespaceJail.hpp"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include "TestTempDir.hpp"

namespace
{
std::filesystem::path make_book(const std::string &script)
{
    const auto root = alfs::test::make_temp_dir("alfs-host-requirements");
    std::filesystem::create_directories(root / "chapter02");
    std::ofstream xml(root / "chapter02" / "hostreqs.xml");
    xml << "<!DOCTYPE sect1 [<!ENTITY min-kernel \"5.10\">]>"
           "<sect1><screen role=\"nodump\"><userinput><literal>"
        << script << "</literal></userinput></screen></sect1>";
    assert(xml.good());
    return root;
}

void remove_book(const std::filesystem::path &root)
{
    std::error_code error;
    std::filesystem::remove_all(root, error);
    assert(!error);
}
} // namespace

int main()
{
    const auto passing_book =
        make_book("#!/bin/bash\nver_check() { :; }\nprintf 'OK: host check passed\\n'\npwd\n");
    const auto passed = alfs::parser::HostRequirements::run(passing_book);
    assert(passed.passed);
    assert(passed.exit_code == 0);
    assert(passed.output.find("OK: host check passed") != std::string::npos);
    assert(passed.output.find("/alfs-host-check-") != std::string::npos);
    remove_book(passing_book);

    const auto failing_book = make_book(
        "#!/bin/bash\nver_check() { :; }\nprintf 'ERROR: missing host requirement\\n'\nexit 0\n");
    const auto failed = alfs::parser::HostRequirements::run(failing_book);
    assert(!failed.passed);
    assert(failed.exit_code == 0);
    assert(failed.output.find("ERROR: missing host requirement") != std::string::npos);
    remove_book(failing_book);

    const auto nonzero_book = make_book("#!/bin/bash\nver_check() { :; }\nexit 7\n");
    const auto nonzero = alfs::parser::HostRequirements::run(nonzero_book);
    assert(!nonzero.passed);
    assert(nonzero.exit_code == 7);
    remove_book(nonzero_book);

    const auto missing_book = alfs::test::make_temp_dir("alfs-host-requirements-missing");
    std::filesystem::create_directories(missing_book);
    bool missing_script_rejected = false;
    try
    {
        (void)alfs::parser::HostRequirements::run(missing_book);
    }
    catch (const std::runtime_error &)
    {
        missing_script_rejected = true;
    }
    assert(missing_script_rejected);
    remove_book(missing_book);

    // In the sandbox the script reads the host, writes only its own directory,
    // and has no network.
    const alfs::test::TempDir home("alfs-host-requirements-home");
    const std::string sandboxed_script =
        "#!/bin/bash\nver_check() { :; }\n"
        "[ -x /bin/sh ] && echo 'OK: host visible'\n"
        "touch '" +
        (home / "escaped").string() +
        "' 2>/dev/null || echo 'OK: host read-only'\n"
        "touch ./scratch && echo 'OK: workdir writable'\n"
        "[ \"$(tail -n +3 /proc/net/dev | wc -l)\" -le 1 ] && echo 'OK: no network'\n";
    const auto sandboxed = alfs::parser::HostRequirements::run_script(
        sandboxed_script, alfs::runner::bubblewrap_program_path());
    assert(sandboxed.passed);
    for (const char *line :
         {"OK: host visible", "OK: host read-only", "OK: workdir writable", "OK: no network"})
        assert(sandboxed.output.find(line) != std::string::npos);
    assert(!std::filesystem::exists(home / "escaped"));
}
