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
    void require(bool condition, const char *message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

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

    alfs::core::BuildPlan lfs_plan;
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

    alfs::core::BuildPlan mlfs_plan;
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

    fs::remove_all(temp_root);
    std::cout << "Book bootstrap extraction test passed!\n";
    return 0;
}
