#include "alfs/core/BuildPlan.hpp"
#include "alfs/parser/BookLoader.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

/// @brief Writes minimal Chapter 4 input fixtures for bootstrap extraction.
///
/// @param root Temporary book root receiving the XML fixtures.
/// @param layout_commands Chapter 4 directory creation screens.
/// @param environment Chapter 4 shell environment screens.
/// @return None.
/// @throws None.
void write_book(const std::filesystem::path &root, const std::string &layout_commands,
                const std::string &environment)
{
    std::filesystem::create_directories(root / "chapter04");
    std::ofstream layout(root / "chapter04" / "creatingminlayout.xml");
    layout << "<sect1>\n" << layout_commands << "\n</sect1>\n";
    std::ofstream setting(root / "chapter04" / "settingenviron.xml");
    setting << "<sect1>\n" << environment << "\n</sect1>\n";
}

/// @brief Writes Chapter 7 screens including ownership operations to filter.
///
/// @param root Temporary book root receiving the Chapter 7 XML fixtures.
/// @return None.
/// @throws None.
void write_chroot_setup(const std::filesystem::path &root)
{
    std::filesystem::create_directories(root / "chapter07");
    std::ofstream creatingdirs(root / "chapter07" / "creatingdirs.xml");
    creatingdirs << "<sect1>"
                 << "<screen><userinput>mkdir -pv /{boot,home,mnt,opt,srv}</userinput></screen>"
                 << "<screen><userinput>exec /usr/bin/bash --login</userinput></screen>"
                 << "<screen revision=\"sysv\"><userinput>ignored-sysv</userinput></screen>"
                 << "</sect1>";

    std::ofstream createfiles(root / "chapter07" / "createfiles.xml");
    createfiles
        << "<sect1>"
        << "<screen><userinput>ln -sv /proc/self/mounts /etc/mtab</userinput></screen>"
        << "<screen><userinput>cat &gt; /etc/hosts &lt;&lt; \"EOF\"\n"
        << "<literal>127.0.0.1 localhost $(hostname)</literal>\nEOF</userinput></screen>"
        << "<screen><userinput>cat &gt; /etc/passwd &lt;&lt; \"EOF\"\n"
        << "<literal>root:x:0:0:root:/root:/bin/bash\n"
        << "tester:x:1000:1000:tester:/home/tester:/bin/bash</literal>\nEOF</userinput></screen>"
        << "<screen><userinput>cat &gt; /etc/group &lt;&lt; \"EOF\"\n"
        << "<literal>root:x:0:\nutmp:x:43:</literal>\nEOF</userinput></screen>"
        << "<screen><userinput>passwd root</userinput></screen>"
        << "<screen><userinput>install -o tester -g tester -d /home/tester</userinput></screen>"
        << "<screen><userinput>touch /var/log/{btmp,lastlog,faillog,wtmp}</userinput></screen>"
        << "<screen><userinput>chgrp -v utmp /var/log/lastlog</userinput></screen>"
        << "<screen><userinput>chown -v tester:tester /var/log/lastlog</userinput></screen>"
        << "<screen><userinput>chmod -v 664 /var/log/lastlog</userinput></screen>"
        << "<screen role=\"nodump\"><userinput>ignored-nodump</userinput></screen>"
        << "</sect1>";
}

/// @brief Creates a Chapter 4 layout fixture with two directory commands.
///
/// @param first First directory command.
/// @param second Second directory command.
/// @return XML screens containing both commands and filtering cases.
/// @throws None.
std::string layout_xml(const std::string &first, const std::string &second)
{
    return "<screen><userinput>" + first +
           "</userinput></screen>\n"
           "<screen><userinput>" +
           second +
           "</userinput></screen>\n"
           "<screen><userinput>chown -R root:root "
           "$LFS/{usr,lib,var,etc,bin,sbin,tools}</userinput></screen>\n"
           "<screen role=\"nodump\"><userinput>ignored-nodump</userinput></screen>\n"
           "<screen revision=\"sysv\"><userinput>ignored-revision</userinput></screen>";
}

/// @brief Creates a Chapter 4 shell environment fixture.
///
/// @param targets Target-triple shell assignments.
/// @param exports Environment variables to export.
/// @return XML screen containing the `.bashrc` heredoc.
/// @throws None.
std::string environment_xml(const std::string &targets, const std::string &exports)
{
    return "<screen><userinput>cat &gt; ~/.bash_profile &lt;&lt; \"EOF\"\n"
           "<literal>ignored-profile</literal>\nEOF</userinput></screen>\n"
           "<screen><userinput>cat &gt; ~/.bashrc &lt;&lt; \"EOF\"\n"
           "<literal>set +h\numask 022\nLFS=/mnt/lfs\nLC_ALL=POSIX\n" +
           targets + "\nPATH=/usr/bin\nCONFIG_SITE=$LFS/usr/share/config.site\n" + exports +
           "</literal>\nEOF</userinput></screen>\n"
           "<screen role=\"nodump\"><userinput>cat &gt; ~/.bashrc &lt;&lt; \"EOF\"\n"
           "<literal>ignored-env</literal>\nEOF</userinput></screen>";
}
} // namespace

/// @brief Verifies bootstrap setup extraction and rootless-safe command filtering.
///
/// @return Zero when all bootstrap assertions pass.
/// @throws std::runtime_error If any extraction assertion fails.
int main()
{
    namespace fs = std::filesystem;
    const fs::path temp_root = alfs::test::make_temp_dir("alfs-next-bootstrap");
    const fs::path lfs_root = temp_root / "lfs";
    const fs::path mlfs_root = temp_root / "mlfs";
    const fs::path i686_root = temp_root / "lfs-i686";

    write_book(lfs_root, layout_xml("mkdir -pv $LFS/{etc,var}", "mkdir -pv $LFS/tools"),
               environment_xml("LFS_TGT=$(uname -m)-lfs-linux-gnu",
                               "export LFS LC_ALL LFS_TGT PATH CONFIG_SITE"));
    write_book(
        mlfs_root,
        layout_xml("mkdir -pv $LFS/{lib64,etc,var}", "mkdir -pv $LFS/usr/{bin,lib{,32},sbin}"),
        environment_xml("LFS_TGT=x86_64-lfs-linux-gnu\n"
                        "LFS_TGT32=i686-lfs-linux-gnu\n"
                        "LFS_TGTX32=x86_64-lfs-linux-gnux32",
                        "export LFS LC_ALL LFS_TGT LFS_TGT32 LFS_TGTX32 PATH"));
    write_chroot_setup(lfs_root);
    write_chroot_setup(mlfs_root);
    write_book(i686_root,
               layout_xml("mkdir -pv $LFS/tools",
                          "case $(uname -m) in\n  x86_64) mkdir -pv $LFS/lib64 ;;\nesac"),
               environment_xml("LFS_TGT=$(uname -m)-lfs-linux-gnu",
                               "export LFS LC_ALL LFS_TGT PATH CONFIG_SITE"));
    write_chroot_setup(i686_root);

    // Chapter 4 runs on the build host, where uname -m reports x86_64: a 32-bit
    // plan gets its own architecture, an x86_64 plan the book's text.
    alfs::core::BuildPlan i686_plan;
    i686_plan.system.hostname = "test-host";
    i686_plan.target_arch = "i686";
    alfs::parser::BookLoader::extract_bootstrap_setup(i686_root, "systemd", i686_plan);
    require(i686_plan.host_cross_env_script.find("\nLFS_TGT=i686-lfs-linux-gnu\n") !=
                std::string::npos,
            "an i686 plan cross-compiles for i686-lfs-linux-gnu");
    require(i686_plan.bootstrap_layout_commands.size() == 2 &&
                i686_plan.bootstrap_layout_commands[1] ==
                    "case i686 in\n  x86_64) mkdir -pv $LFS/lib64 ;;\nesac",
            "an i686 plan creates no $LFS/lib64");
    alfs::core::BuildPlan x86_64_plan;
    x86_64_plan.system.hostname = "test-host";
    alfs::parser::BookLoader::extract_bootstrap_setup(i686_root, "systemd", x86_64_plan);
    require(x86_64_plan.bootstrap_layout_commands.size() == 2 &&
                x86_64_plan.bootstrap_layout_commands[1].starts_with("case $(uname -m) in"),
            "an x86_64 plan keeps the book's layout commands");

    alfs::core::BuildPlan lfs_plan;
    lfs_plan.system.hostname = "test-host";
    alfs::parser::BookLoader::extract_bootstrap_setup(lfs_root, "systemd", lfs_plan);
    require(lfs_plan.bootstrap_layout_commands.size() == 2,
            "LFS bootstrap layout should contain only the two mkdir blocks");
    require(lfs_plan.bootstrap_layout_commands[0] == "mkdir -pv $LFS/{etc,var}",
            "LFS bootstrap should preserve the first mkdir block");
    require(lfs_plan.bootstrap_layout_commands[1] == "mkdir -pv $LFS/tools",
            "LFS bootstrap should preserve the tools mkdir block");
    require(std::ranges::none_of(lfs_plan.bootstrap_layout_commands, [](const std::string &command)
                                 { return command.find("chown") != std::string::npos; }),
            "LFS bootstrap must filter out chown commands");
    require(lfs_plan.host_cross_env_script.find("set +h") != std::string::npos,
            "LFS environment should disable bash hashing");
    require(lfs_plan.host_cross_env_script.find("umask 022") != std::string::npos,
            "LFS environment should set umask");
    require(lfs_plan.host_cross_env_script.find("LFS=$LFS") != std::string::npos,
            "LFS environment should retain the runtime LFS path");
    require(lfs_plan.host_cross_env_script.find("LFS_TGT=$(uname -m)-lfs-linux-gnu") !=
                std::string::npos,
            "LFS environment should include its target triple");
    require(lfs_plan.host_cross_env_script.find("\nPATH=/usr/bin\n") != std::string::npos &&
                lfs_plan.host_cross_env_script.find("/usr/sbin") == std::string::npos,
            "LFS environment should keep the book's PATH=/usr/bin");
    require(!lfs_plan.host_cross_env_script.ends_with("export CONFIG_SITE"),
            "LFS already exports CONFIG_SITE; no second export should be added");
    require(lfs_plan.host_cross_env_script.find("ignored-env") == std::string::npos,
            "Nodump environment blocks should be excluded");
    require(lfs_plan.host_cross_env_script.find("ignored-profile") == std::string::npos,
            "The bash profile heredoc should not be extracted");
    require(!lfs_plan.chroot_setup_commands.empty(),
            "LFS Chapter 7 setup commands should be extracted");
    require(lfs_plan.chroot_setup_commands.front() == "mkdir -pv /{boot,home,mnt,opt,srv}",
            "LFS Chapter 7 directory setup should be extracted first");
    require(std::ranges::any_of(lfs_plan.chroot_setup_commands, [](const std::string &command)
                                { return command == "ln -snfv /proc/self/mounts /etc/mtab"; }),
            "Chapter 7 symbolic links should be force-replaced on retries");
    require(std::ranges::any_of(lfs_plan.chroot_setup_commands,

                                [](const std::string &command)
                                {
                                    return command.find("/etc/passwd") != std::string::npos &&
                                           command.find("tester:x:1000") != std::string::npos;
                                }),
            "Chapter 7 setup should retain the passwd file including tester");
    require(std::ranges::any_of(lfs_plan.chroot_setup_commands, [](const std::string &command)
                                { return command.find("utmp:x:43") != std::string::npos; }),
            "Chapter 7 setup should retain the group file including utmp");
    require(std::ranges::any_of(lfs_plan.chroot_setup_commands, [](const std::string &command)
                                { return command.find("touch /var/log/") != std::string::npos; }),
            "Chapter 7 setup should retain log-file creation commands");
    require(std::ranges::any_of(lfs_plan.chroot_setup_commands,

                                [](const std::string &command)
                                {
                                    return command.starts_with("install -d /home/tester") &&
                                           command.find("ALFS_OWNERSHIP_LOG") != std::string::npos;
                                }),
            "Chapter 7 setup should normalize install and preserve its ownership metadata");
    require(std::ranges::none_of(
                lfs_plan.chroot_setup_commands, [](const std::string &command)
                { return command.starts_with("chgrp ") || command.starts_with("chown "); }),
            "Chapter 7 setup should replace unmapped chgrp and chown calls");
    require(std::ranges::any_of(lfs_plan.chroot_setup_commands,

                                [](const std::string &command)
                                {
                                    return command.find("/var/log/lastlog") != std::string::npos &&
                                           command.find("account='utmp'") != std::string::npos &&
                                           command.find("ALFS_OWNERSHIP_LOG") != std::string::npos;
                                }),
            "Chapter 7 setup should record utmp ownership for lastlog");
    require(std::ranges::any_of(lfs_plan.chroot_setup_commands, [](const std::string &command)
                                { return command == "chmod -v 664 /var/log/lastlog"; }),
            "Chapter 7 setup should retain chmod commands after ownership filtering");
    require(std::ranges::any_of(
                lfs_plan.chroot_setup_commands, [](const std::string &command)
                { return command.find("127.0.0.1 localhost test-host") != std::string::npos; }),
            "Chapter 7 hosts content should use the configured hostname");
    require(std::ranges::none_of(lfs_plan.chroot_setup_commands,
                                 [](const std::string &command)
                                 {
                                     return command.find("exec /usr/bin/bash --login") !=
                                                std::string::npos ||
                                            command.starts_with("passwd") ||
                                            command.find("ignored-") != std::string::npos;
                                 }),
            "Chapter 7 setup should filter interactive, nodump, and other-revision commands");

    alfs::core::BuildPlan mlfs_plan;
    mlfs_plan.system.hostname = "test-host";
    alfs::parser::BookLoader::extract_bootstrap_setup(mlfs_root, "systemd", mlfs_plan);
    require(mlfs_plan.bootstrap_layout_commands.size() == 2,
            "MLFS bootstrap layout should contain only the two mkdir blocks");
    require(mlfs_plan.bootstrap_layout_commands[0] == "mkdir -pv $LFS/{lib64,etc,var}",
            "MLFS bootstrap should preserve the first mkdir block");
    require(std::ranges::none_of(mlfs_plan.bootstrap_layout_commands, [](const std::string &command)
                                 { return command.find("chown") != std::string::npos; }),
            "MLFS bootstrap must filter out chown commands");
    require(mlfs_plan.host_cross_env_script.find("LFS_TGT32=i686-lfs-linux-gnu") !=
                std::string::npos,
            "MLFS environment should include its 32-bit target triple");
    require(mlfs_plan.host_cross_env_script.find("LFS_TGTX32=x86_64-lfs-linux-gnux32") !=
                std::string::npos,
            "MLFS environment should include its x32 target triple");
    require(mlfs_plan.host_cross_env_script.find(
                "export LFS LC_ALL LFS_TGT LFS_TGT32 LFS_TGTX32 PATH") != std::string::npos,
            "MLFS environment should export all target triples");
    require(mlfs_plan.host_cross_env_script.ends_with("\nexport CONFIG_SITE"),
            "MLFS sets CONFIG_SITE without exporting it; it should be exported");
    require(mlfs_plan.chroot_setup_commands == lfs_plan.chroot_setup_commands,
            "MLFS should extract the same matching Chapter 7 setup commands");

    fs::remove_all(temp_root);
    std::cout << "Book bootstrap extraction test passed!\n";
    return 0;
}
