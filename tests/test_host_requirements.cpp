#include "alfs/parser/HostRequirements.hpp"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace
{
    std::filesystem::path make_book(const std::string &script)
    {
        const auto root = std::filesystem::temp_directory_path() /
                          ("alfs-host-requirements-" +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(root / "chapter02");
        std::ofstream xml(root / "chapter02" / "hostreqs.xml");
        xml << "<!DOCTYPE sect1 [<!ENTITY min-kernel \"5.10\">]>"
               "<sect1><screen role=\"nodump\"><userinput><literal>"
            << script
            << "</literal></userinput></screen></sect1>";
        assert(xml.good());
        return root;
    }

    void remove_book(const std::filesystem::path &root)
    {
        std::error_code error;
        std::filesystem::remove_all(root, error);
        assert(!error);
    }
}

int main()
{
    const auto passing_book = make_book(
        "#!/bin/bash\nver_check() { :; }\nprintf 'OK: host check passed\\n'\npwd\n");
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

    const auto missing_book = std::filesystem::temp_directory_path() /
                              ("alfs-host-requirements-missing-" +
                               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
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
}
