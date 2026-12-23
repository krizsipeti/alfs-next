#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/parser/DependencyResolver.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::core::BookSource;
using alfs::core::PackageNode;
using alfs::test::require;
namespace fs = std::filesystem;

/// @brief The Chapter 7 "Cleaning up and Saving the Temporary System" page, its text shortened.
///
/// @details The commands and their markup are the book's (with the version
/// filled in). The cleaning commands run in the chroot; the backup and restore
/// commands are for the host and marked `role="nodump"`. The size in the
/// text describes the whole temporary system.
constexpr std::string_view kToolsCleanupPage = R"XML(<sect1 id="ch-tools-cleanup">
  <title>Cleaning up and Saving the Temporary System</title>
  <sect2>
    <title>Cleaning</title>
    <para>First, remove the currently installed documentation files:</para>
<screen><userinput>rm -rf /usr/share/{info,man,doc}/*</userinput></screen>
    <para>Second, remove the libtool .la files:</para>
<screen><userinput>find /usr/{lib,libexec} -name \*.la -delete</userinput></screen>
    <para>The current system size is now about 3 GB, however the /tools directory is no
    longer needed. It uses about 1 GB of disk space. Delete it now:</para>
<screen><userinput>rm -rf /tools</userinput></screen>
  </sect2>
  <sect2>
    <title>Backup</title>
<screen role="nodump"><userinput>exit</userinput></screen>
<screen role="nodump"><userinput>mountpoint -q $LFS/dev/shm &amp;&amp; umount $LFS/dev/shm
umount $LFS/{sys,proc,run,dev}</userinput></screen>
<screen role="nodump"><userinput>cd $LFS
tar -cJpf $HOME/lfs-temp-tools-13.0.tar.xz .</userinput></screen>
  </sect2>
  <sect2>
    <title>Restore</title>
<screen role="nodump"><literal>cd $LFS
rm -rf ./*
tar -xpf $HOME/lfs-temp-tools-13.0.tar.xz</literal></screen>
  </sect2>
</sect1>)XML";

/// @brief The Chapter 8 "Cleaning Up" page, its text shortened; the commands are the book's.
constexpr std::string_view kSystemCleanupPage = R"XML(<sect1 id="ch-system-cleanup">
  <title>Cleaning Up</title>
  <para>Finally, clean up some extra files left over from running tests:</para>
  <screen><userinput>rm -rf /tmp/{*,.*}</userinput></screen>
  <para>Remove the libtool archives:</para>
<screen><userinput>find /usr/lib /usr/libexec -name \*.la -delete</userinput></screen>
  <para>The compiler built in Chapter 6 and Chapter 7 is still partially installed:</para>
<screen><userinput>find /usr -depth -name $(uname -m)-lfs-linux-gnu\* | xargs rm -rf</userinput></screen>
  <para>Finally, remove the temporary 'tester' user account:</para>
<screen><userinput>userdel -r tester</userinput></screen>
</sect1>)XML";

/// @brief Writes one file, creating its directory.
/// @param path File to write.
/// @param text Content.
/// @throws std::runtime_error If the file cannot be written.
void write_file(const fs::path &path, std::string_view text)
{
    fs::create_directories(path.parent_path());
    std::ofstream output(path);
    output << text;
    require(static_cast<bool>(output), "the fixture file " + path.string() + " is written");
}

/// @brief Writes a package page with one install command.
/// @param path Page file.
/// @param id Page id.
/// @throws std::runtime_error If the file cannot be written.
void write_package_page(const fs::path &path, std::string_view id)
{
    const std::string name(id);
    write_file(path, R"(<sect1 id=")" + name + R"("><title>)" + name +
                         R"(</title><sect2 role="package"/><sect2 role="installation">)" +
                         "<screen><userinput>echo " + name +
                         "</userinput></screen></sect2></sect1>");
}

/// @brief Writes a small LFS-style book: the end of Chapter 7, Chapter 8, and Chapter 9.
///
/// @param root Book directory.
/// @param with_cleanup False leaves both "Cleaning up" pages out of the book.
/// @throws std::runtime_error If a file cannot be written.
void write_book(const fs::path &root, bool with_cleanup)
{
    const std::string include =
        R"(  <xi:include xmlns:xi="http://www.w3.org/2001/XInclude" href=")";
    write_file(root / "index.xml", "<book>\n" + include + "chapter07/chapter07.xml\"/>\n" +
                                       include + "chapter08/chapter08.xml\"/>\n" + include +
                                       "chapter09/chapter09.xml\"/>\n</book>\n");
    write_file(root / "chapter07/chapter07.xml",
               "<chapter>\n" + include + "util-linux.xml\"/>\n" +
                   (with_cleanup ? include + "cleanup.xml\"/>\n" : "") + "</chapter>\n");
    write_package_page(root / "chapter07/util-linux.xml", "ch-tools-util-linux");
    write_file(root / "chapter07/cleanup.xml", kToolsCleanupPage);
    write_file(root / "chapter08/chapter08.xml",
               "<chapter>\n" + include + "man-pages.xml\"/>\n" + include + "sysvinit.xml\"/>\n" +
                   include + "stripping.xml\"/>\n" +
                   (with_cleanup ? include + "cleanup.xml\"/>\n" : "") + "</chapter>\n");
    write_package_page(root / "chapter08/man-pages.xml", "ch-system-man-pages");
    write_package_page(root / "chapter08/sysvinit.xml", "ch-system-sysvinit");
    write_file(root / "chapter08/stripping.xml",
               R"(<sect1 id="ch-system-stripping"><title>Stripping</title>
<screen><userinput>strip --strip-unneeded /usr/lib/libz.so.1</userinput></screen></sect1>)");
    write_file(root / "chapter08/cleanup.xml", kSystemCleanupPage);
    write_file(root / "chapter09/chapter09.xml",
               "<chapter>\n" + include + "bootscripts.xml\"/>\n</chapter>\n");
    write_package_page(root / "chapter09/bootscripts.xml", "ch-config-bootscripts");
}

/// @brief Returns a copy of the loaded node with an id, failing the test when it is missing.
/// @param nodes Loaded nodes.
/// @param node_id Book-prefixed node id.
/// @return The node.
/// @throws std::runtime_error If no node has the id.
PackageNode node_named(const std::vector<PackageNode> &nodes, const std::string &node_id)
{
    const auto node = std::ranges::find(nodes, node_id, &PackageNode::node_id);
    require(node != nodes.end(), "the book has the node " + node_id);
    return *node;
}

/// @brief Lists every command of a node's steps in order.
/// @param node Loaded node.
/// @return Commands.
/// @throws None.
std::vector<std::string> commands_of(const PackageNode &node)
{
    std::vector<std::string> commands;
    for (const alfs::core::BuildStep &step : node.steps)
        commands.insert(commands.end(), step.commands.begin(), step.commands.end());
    return commands;
}

/// @brief Loads a book directory and resolves its base-system plan.
/// @param book LFS or MLFS.
/// @param root Book directory.
/// @param nodes Receives the loaded nodes.
/// @return The resolved plan.
/// @throws std::runtime_error If the book cannot be loaded or resolved.
alfs::core::BuildPlan load_and_plan(BookSource book, const fs::path &root,
                                    std::vector<PackageNode> &nodes)
{
    nodes = alfs::parser::make_book_loader(book, "sysv")->load_book_directory(root);
    alfs::core::DistroConfig config;
    config.profile = book == BookSource::MLFS ? "mlfs" : "lfs";
    config.init_system = "sysv";
    return alfs::parser::DependencyResolver().resolve(nodes, config);
}

/// @brief Checks the commands and estimates of both "Cleaning up" pages.
///
/// @param nodes Nodes loaded from the book with both pages.
/// @param prefix Node prefix, `lfs:` or `mlfs:`.
/// @throws std::runtime_error If a check fails.
void check_cleanup_nodes(const std::vector<PackageNode> &nodes, const std::string &prefix)
{
    const PackageNode tools = node_named(nodes, prefix + "ch-tools-cleanup");
    require(tools.buildable && tools.auto_schedule,
            "the Chapter 7 cleanup page is built with the base system");
    require(tools.context == alfs::core::ExecContext::ChrootRoot,
            "the Chapter 7 cleanup page runs in the chroot");
    require(commands_of(tools) ==
                std::vector<std::string>{"rm -rf /usr/share/{info,man,doc}/*",
                                         R"(find /usr/{lib,libexec} -name \*.la -delete)",
                                         "rm -rf /tools"},
            "only the cleaning commands run, never the backup or restore on the host");
    require(tools.artifacts.empty(), "the Chapter 7 cleanup page has no sources");
    require(tools.estimated_disk_mb == 0.0 && tools.estimated_sbu == 0.0,
            "the system size in the page text is no estimate of the page itself");

    const PackageNode system = node_named(nodes, prefix + "ch-system-cleanup");
    require(system.buildable && system.auto_schedule,
            "the Chapter 8 cleanup page is built with the base system");
    require(system.context == alfs::core::ExecContext::ChrootRoot,
            "the Chapter 8 cleanup page runs in the chroot");
    require(commands_of(system) ==
                std::vector<std::string>{
                    "rm -rf /tmp/{*,.*}", R"(find /usr/lib /usr/libexec -name \*.la -delete)",
                    R"(find /usr -depth -name $(uname -m)-lfs-linux-gnu\* | xargs rm -rf)",
                    "if id -u tester >/dev/null 2>&1; then userdel --force -r tester; fi"},
            "the Chapter 8 cleanup removes the tester account only while it exists, so a "
            "cascade rebuild can run the page again, and forced, so a rootless build "
            "removes its home");
    require(std::ranges::none_of(system.steps, [](const alfs::core::BuildStep &step)
                                 { return step.allow_failure; }),
            "a failing cleanup command fails the page");

    const PackageNode stripping = node_named(nodes, prefix + "ch-system-stripping");
    require(stripping.buildable && !stripping.auto_schedule,
            "the Stripping page stays out of the base system: build --strip replaces it");
}

/// @brief Checks where the plan builds both pages and what depends on them.
///
/// @details Base nodes are chained in book order, so each cleanup page
/// follows the last package before it and the next base package depends on
/// it: a cascade rebuild of earlier packages runs the page again.
///
/// @param plan Plan resolved from the book with both pages.
/// @param prefix Node prefix, `lfs:` or `mlfs:`.
/// @throws std::runtime_error If a check fails.
void check_plan_order(const alfs::core::BuildPlan &plan, const std::string &prefix)
{
    const std::vector<std::string> expected = {
        prefix + "ch-tools-util-linux", prefix + "ch-tools-cleanup",
        prefix + "ch-system-man-pages", prefix + "ch-system-sysvinit",
        prefix + "ch-system-cleanup",   prefix + "ch-config-bootscripts"};
    require(plan.execution_order == expected,
            "the cleanup pages run at their book positions and Stripping is not planned");
    const auto dependencies_of = [&](const std::string &id)
    {
        return plan.nodes.at(prefix + id).resolved_dependencies;
    };
    require(dependencies_of("ch-tools-cleanup") ==
                std::vector<std::string>{prefix + "ch-tools-util-linux"},
            "the Chapter 7 cleanup follows the last temporary tool");
    require(dependencies_of("ch-system-man-pages") ==
                std::vector<std::string>{prefix + "ch-tools-cleanup"},
            "the first Chapter 8 package is built after the Chapter 7 cleanup");
    require(dependencies_of("ch-system-cleanup") ==
                std::vector<std::string>{prefix + "ch-system-sysvinit"},
            "the Chapter 8 cleanup follows the last Chapter 8 package");
    require(dependencies_of("ch-config-bootscripts") ==
                std::vector<std::string>{prefix + "ch-system-cleanup"},
            "Chapter 9 is built after the Chapter 8 cleanup");
}

/// @brief Checks that adding the pages changes only the hashes of the nodes right after them.
///
/// @details Node hashes are content-addressed: the nodes after each page get
/// it as their predecessor, so a plan made before the pages were scheduled
/// rebuilds from there on `--resume`; every other node keeps its hash.
///
/// @param with Plan resolved from the book with both pages.
/// @param without Plan resolved from the same book without them.
/// @param prefix Node prefix, `lfs:` or `mlfs:`.
/// @throws std::runtime_error If a check fails.
void check_node_hashes(const alfs::core::BuildPlan &with, const alfs::core::BuildPlan &without,
                       const std::string &prefix)
{
    const auto hash_in = [&](const alfs::core::BuildPlan &plan, const std::string &id)
    {
        return plan.nodes.at(prefix + id).compute_node_hash();
    };
    require(without.execution_order.size() + 2 == with.execution_order.size(),
            "the two cleanup pages are the only added nodes");
    for (const std::string id : {"ch-tools-util-linux", "ch-system-sysvinit"})
        require(hash_in(with, id) == hash_in(without, id),
                "a node before a cleanup page keeps its hash: " + id);
    for (const std::string id : {"ch-system-man-pages", "ch-config-bootscripts"})
        require(hash_in(with, id) != hash_in(without, id),
                "the node right after a cleanup page gets a new predecessor: " + id);
}

/// @brief Checks that other books never schedule such a page or guard its commands.
/// @throws std::runtime_error If a check fails.
void check_other_books()
{
    const auto blfs_page = alfs::parser::make_book_loader(BookSource::BLFS, "sysv")
                               ->parse_package_xml(std::string(kSystemCleanupPage));
    require(blfs_page.has_value() && blfs_page->buildable && !blfs_page->auto_schedule,
            "a companion-book page without a package runs only when selected");
    require(commands_of(*blfs_page).back() == "userdel -r tester",
            "a companion-book page keeps its account removal as written");
}

/// @brief Checks the cleanup nodes, their place in the plan, and the node hashes of one base book.
/// @param book LFS or MLFS.
/// @param with_pages Book checkout with the "Cleaning up" pages.
/// @param without_pages The same book without them.
/// @throws std::runtime_error If a check fails.
void check_base_book(BookSource book, const fs::path &with_pages, const fs::path &without_pages)
{
    const std::string prefix = book == BookSource::MLFS ? "mlfs:" : "lfs:";
    std::vector<PackageNode> nodes;
    const alfs::core::BuildPlan with = load_and_plan(book, with_pages, nodes);
    check_cleanup_nodes(nodes, prefix);
    check_plan_order(with, prefix);
    std::vector<PackageNode> nodes_without;
    const alfs::core::BuildPlan without = load_and_plan(book, without_pages, nodes_without);
    check_node_hashes(with, without, prefix);
}
} // namespace

/// @brief Verifies that LFS and MLFS plans run the books' "Cleaning up" pages.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const alfs::test::TempDir temp("alfs-next-cleanup-pages");
    write_book(temp / "with", true);
    write_book(temp / "without", false);
    cases.run("lfs_book",
              [&] { check_base_book(BookSource::LFS, temp / "with", temp / "without"); });
    cases.run("mlfs_book",
              [&] { check_base_book(BookSource::MLFS, temp / "with", temp / "without"); });
    cases.run("other_books", check_other_books);
    return cases.finish();
}
