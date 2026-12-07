#include "alfs/parser/BookLoader.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace
{
    /// @brief Throws a descriptive failure when a bootstrap assertion is false.
    ///
    /// @param condition Whether the asserted condition holds.
    /// @param message Failure message displayed by the test.
    /// @return None.
    /// @throws std::runtime_error If the condition is false.
    void require(bool condition, const char *message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

    /// @brief Writes minimal Chapter 4 input fixtures for bootstrap extraction.
    ///
    /// @param root Temporary book root receiving the XML fixtures.
    /// @param layout_commands Chapter 4 directory creation screens.
    /// @param environment Chapter 4 shell environment screens.
    /// @return None.
    /// @throws None.
    void write_book(const std::filesystem::path &root,
                    const std::string &layout_commands,
                    const std::string &environment)
    {
        std::filesystem::create_directories(root / "chapter04");
        std::ofstream layout(root / "chapter04" / "creatingminlayout.xml");
        layout << "<sect1>\n"
               << layout_commands
               << "\n</sect1>\n";
        std::ofstream setting(root / "chapter04" / "settingenviron.xml");
        setting << "<sect1>\n"
                << environment
                << "\n</sect1>\n";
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
        creatingdirs
            << "<sect1>"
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
               "<screen><userinput>" + second +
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
    std::string environment_xml(const std::string &targets,
                                const std::string &exports)
    {
        return "<screen><userinput>cat &gt; ~/.bash_profile &lt;&lt; \"EOF\"\n"
               "<literal>ignored-profile</literal>\nEOF</userinput></screen>\n"
               "<screen><userinput>cat &gt; ~/.bashrc &lt;&lt; \"EOF\"\n"
               "<literal>set +h\numask 022\nLFS=/mnt/lfs\nLC_ALL=POSIX\n" +
               targets +
               "\nPATH=/usr/bin\nCONFIG_SITE=$LFS/usr/share/config.site\n" +
               exports +
               "</literal>\nEOF</userinput></screen>\n"
               "<screen role=\"nodump\"><userinput>cat &gt; ~/.bashrc &lt;&lt; \"EOF\"\n"
               "<literal>ignored-env</literal>\nEOF</userinput></screen>";
    }
}

/// @brief Verifies bootstrap setup extraction and rootless-safe command filtering.
///
/// @return Zero when all bootstrap assertions pass.
/// @throws std::runtime_error If any extraction assertion fails.
int main()
{
    namespace fs = std::filesystem;
    const fs::path temp_root = fs::temp_directory_path() /
        ("alfs-next-bootstrap-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path lfs_root = temp_root / "lfs";
    const fs::path mlfs_root = temp_root / "mlfs";

    write_book(
        lfs_root,
        layout_xml("mkdir -pv $LFS/{etc,var}", "mkdir -pv $LFS/tools"),
        environment_xml(
            "LFS_TGT=$(uname -m)-lfs-linux-gnu",
            "export LFS LC_ALL LFS_TGT PATH CONFIG_SITE"));
    write_book(
        mlfs_root,
        layout_xml("mkdir -pv $LFS/{lib64,etc,var}",
                   "mkdir -pv $LFS/usr/{bin,lib{,32},sbin}"),
        environment_xml(
            "LFS_TGT=x86_64-lfs-linux-gnu\n"
            "LFS_TGT32=i686-lfs-linux-gnu\n"
            "LFS_TGTX32=x86_64-lfs-linux-gnux32",
            "export LFS LC_ALL LFS_TGT LFS_TGT32 LFS_TGTX32 PATH"));
    write_chroot_setup(lfs_root);
    write_chroot_setup(mlfs_root);

    alfs::core::BuildPlan lfs_plan;
    lfs_plan.system.hostname = "test-host";
    alfs::parser::BookLoader::extract_bootstrap_setup(
        lfs_root, "systemd", lfs_plan);
    require(lfs_plan.bootstrap_layout_commands.size() == 2,
            "LFS bootstrap layout should contain only the two mkdir blocks");
    require(lfs_plan.bootstrap_layout_commands[0] == "mkdir -pv $LFS/{etc,var}",
            "LFS bootstrap should preserve the first mkdir block");
    require(lfs_plan.bootstrap_layout_commands[1] == "mkdir -pv $LFS/tools",
            "LFS bootstrap should preserve the tools mkdir block");
    require(std::none_of(
        lfs_plan.bootstrap_layout_commands.begin(),
        lfs_plan.bootstrap_layout_commands.end(),
        [](const std::string &command) { return command.find("chown") != std::string::npos; }),
        "LFS bootstrap must filter out chown commands");
    require(lfs_plan.host_cross_env_script.find("set +h") != std::string::npos,
            "LFS environment should disable bash hashing");
    require(lfs_plan.host_cross_env_script.find("umask 022") != std::string::npos,
            "LFS environment should set umask");
    require(lfs_plan.host_cross_env_script.find("LFS=$LFS") != std::string::npos,
            "LFS environment should retain the runtime LFS path");
    require(lfs_plan.host_cross_env_script.find(
                "LFS_TGT=$(uname -m)-lfs-linux-gnu") != std::string::npos,
            "LFS environment should include its target triple");
    require(lfs_plan.host_cross_env_script.find(
                "PATH=/usr/bin:/usr/sbin:/bin:/sbin") != std::string::npos,
            "LFS environment should preserve the sandbox system path");
    require(lfs_plan.host_cross_env_script.find("ignored-env") == std::string::npos,
            "Nodump environment blocks should be excluded");
    require(lfs_plan.host_cross_env_script.find("ignored-profile") == std::string::npos,
            "The bash profile heredoc should not be extracted");
    require(!lfs_plan.chroot_setup_commands.empty(),
            "LFS Chapter 7 setup commands should be extracted");
    require(lfs_plan.chroot_setup_commands.front() ==
                "mkdir -pv /{boot,home,mnt,opt,srv}",
            "LFS Chapter 7 directory setup should be extracted first");
    require(std::any_of(
                lfs_plan.chroot_setup_commands.begin(),
                lfs_plan.chroot_setup_commands.end(),
                [](const std::string &command)
                { return command == "ln -snfv /proc/self/mounts /etc/mtab"; }),
            "Chapter 7 symbolic links should be force-replaced on retries");
    require(std::any_of(
                lfs_plan.chroot_setup_commands.begin(),
                lfs_plan.chroot_setup_commands.end(),
                [](const std::string &command)
                { return command.find("/etc/passwd") != std::string::npos &&
                         command.find("tester:x:1000") != std::string::npos; }),
            "Chapter 7 setup should retain the passwd file including tester");
    require(std::any_of(
                lfs_plan.chroot_setup_commands.begin(),
                lfs_plan.chroot_setup_commands.end(),
                [](const std::string &command)
                { return command.find("utmp:x:43") != std::string::npos; }),
            "Chapter 7 setup should retain the group file including utmp");
    require(std::any_of(
                lfs_plan.chroot_setup_commands.begin(),
                lfs_plan.chroot_setup_commands.end(),
                [](const std::string &command)
                { return command.find("touch /var/log/") != std::string::npos; }),
            "Chapter 7 setup should retain log-file creation commands");
    require(std::any_of(
                lfs_plan.chroot_setup_commands.begin(),
                lfs_plan.chroot_setup_commands.end(),
                [](const std::string &command)
                { return command.starts_with("install -d /home/tester") &&
                         command.find("ALFS_OWNERSHIP_LOG") != std::string::npos; }),
            "Chapter 7 setup should normalize install and preserve its ownership metadata");
    require(std::none_of(
                lfs_plan.chroot_setup_commands.begin(),
                lfs_plan.chroot_setup_commands.end(),
                [](const std::string &command)
                { return command.starts_with("chgrp ") ||
                         command.starts_with("chown "); }),
            "Chapter 7 setup should replace unmapped chgrp and chown calls");
    require(std::any_of(
                lfs_plan.chroot_setup_commands.begin(),
                lfs_plan.chroot_setup_commands.end(),
                [](const std::string &command)
                { return command.find("/var/log/lastlog") != std::string::npos &&
                         command.find("account='utmp'") != std::string::npos &&
                         command.find("ALFS_OWNERSHIP_LOG") != std::string::npos; }),
            "Chapter 7 setup should record utmp ownership for lastlog");
    require(std::any_of(
                lfs_plan.chroot_setup_commands.begin(),
                lfs_plan.chroot_setup_commands.end(),
                [](const std::string &command)
                { return command == "chmod -v 664 /var/log/lastlog"; }),
            "Chapter 7 setup should retain chmod commands after ownership filtering");
    require(std::any_of(
                lfs_plan.chroot_setup_commands.begin(),
                lfs_plan.chroot_setup_commands.end(),
                [](const std::string &command)
                { return command.find("127.0.0.1 localhost test-host") != std::string::npos; }),
            "Chapter 7 hosts content should use the configured hostname");
    require(std::none_of(
                lfs_plan.chroot_setup_commands.begin(),
                lfs_plan.chroot_setup_commands.end(),
                [](const std::string &command)
                { return command.find("exec /usr/bin/bash --login") != std::string::npos ||
                         command.starts_with("passwd") ||
                         command.find("ignored-") != std::string::npos; }),
            "Chapter 7 setup should filter interactive, nodump, and other-revision commands");

    alfs::core::BuildPlan mlfs_plan;
    mlfs_plan.system.hostname = "test-host";
    alfs::parser::BookLoader::extract_bootstrap_setup(
        mlfs_root, "systemd", mlfs_plan);
    require(mlfs_plan.bootstrap_layout_commands.size() == 2,
            "MLFS bootstrap layout should contain only the two mkdir blocks");
    require(mlfs_plan.bootstrap_layout_commands[0] ==
                "mkdir -pv $LFS/{lib64,etc,var}",
            "MLFS bootstrap should preserve the first mkdir block");
    require(std::none_of(
        mlfs_plan.bootstrap_layout_commands.begin(),
        mlfs_plan.bootstrap_layout_commands.end(),
        [](const std::string &command) { return command.find("chown") != std::string::npos; }),
        "MLFS bootstrap must filter out chown commands");
    require(mlfs_plan.host_cross_env_script.find(
                "LFS_TGT32=i686-lfs-linux-gnu") != std::string::npos,
            "MLFS environment should include its 32-bit target triple");
    require(mlfs_plan.host_cross_env_script.find(
                "LFS_TGTX32=x86_64-lfs-linux-gnux32") != std::string::npos,
            "MLFS environment should include its x32 target triple");
    require(mlfs_plan.host_cross_env_script.find(
                "export LFS LC_ALL LFS_TGT LFS_TGT32 LFS_TGTX32 PATH") !=
                std::string::npos,
            "MLFS environment should export all target triples");
    require(mlfs_plan.chroot_setup_commands == lfs_plan.chroot_setup_commands,
            "MLFS should extract the same matching Chapter 7 setup commands");

    fs::remove_all(temp_root);
    std::cout << "Book bootstrap extraction test passed!\n";
    return 0;
}
