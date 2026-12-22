#include "alfs/core/Config.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/parser/BookArtifactHelpers.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

namespace fs = std::filesystem;
using alfs::core::PackageNode;

/// @brief Scratch directory removed on destruction.
struct TemporaryDirectory
{
    fs::path path = alfs::test::make_temp_dir("alfs-next-overlay");
    TemporaryDirectory() { fs::create_directories(path); }
    ~TemporaryDirectory()
    {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    TemporaryDirectory(TemporaryDirectory &&) = delete;
    TemporaryDirectory &operator=(TemporaryDirectory &&) = delete;
};

/// @brief Writes @p text to @p path, creating parent directories.
void write_file(const fs::path &path, const std::string &text)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path) << text;
}

/// @brief A BLFS-format page: download, MD5 sum, required dependencies and one command.
///
/// @param id Page id.
/// @param doctype Internal DOCTYPE subset, without the brackets.
/// @param version Version text, usually an entity reference.
/// @param md5 MD5 sum text, usually an entity reference.
/// @param required `<xref>` elements of the required dependencies.
std::string blfs_page(const std::string &id, const std::string &doctype, const std::string &version,
                      const std::string &md5, const std::string &required = "")
{
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE sect1 PUBLIC "
           "\"-//OASIS//DTD DocBook XML V4.5//EN\" \"docbookx.dtd\" [\n" +
           doctype + "\n]>\n<sect1 id=\"" + id + "\" xreflabel=\"" + id + "-" + version +
           "\">\n  <title>" + id + "-" + version +
           "</title>\n  <sect2 role=\"package\">\n    <itemizedlist><listitem><para>Download "
           "(HTTP): <ulink url=\"https://downloads.test/" +
           id + "-" + version +
           ".tar.xz\"/></para></listitem>\n    <listitem><para>Download MD5 "
           "sum: " +
           md5 + "</para></listitem></itemizedlist>\n    <para role=\"required\">" + required +
           "</para>\n  </sect2>\n  <sect2 role=\"installation\">\n    "
           "<screen><userinput>echo build " +
           id + " " + version + "</userinput></screen>\n  </sect2>\n</sect1>\n";
}

/// @brief A small BLFS book with one part, one chapter and two pages.
void write_book(const fs::path &root)
{
    write_file(root / "packages.ent", "<!ENTITY libfoo-version \"1.0\">\n"
                                      "<!ENTITY libbar-version \"2.0\">\n");
    write_file(root / "general.ent", "<!ENTITY downloads \"https://downloads.test\">\n");
    write_file(root / "index.xml", R"(<book xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="general/general.xml"/>
</book>)");
    write_file(
        root / "general" / "general.xml",
        R"(<part xmlns:xi="http://www.w3.org/2001/XInclude"><title>General Libraries and Utilities</title>
  <xi:include href="genlib/genlib.xml"/>
</part>)");
    write_file(
        root / "general" / "genlib" / "genlib.xml",
        R"(<chapter xmlns:xi="http://www.w3.org/2001/XInclude"><title>General Libraries</title>
  <xi:include href="libfoo.xml"/>
  <xi:include href="libbar.xml"/>
</chapter>)");
    const std::string doctype = "  <!ENTITY % general-entities SYSTEM \"../../general.ent\">\n"
                                "  %general-entities;";
    write_file(
        root / "general" / "genlib" / "libfoo.xml",
        blfs_page("libfoo", doctype, "&libfoo-version;", "11111111111111111111111111111111"));
    write_file(
        root / "general" / "genlib" / "libbar.xml",
        blfs_page("libbar", doctype, "&libbar-version;", "22222222222222222222222222222222"));
}

/// @brief An overlay: a replacement for libbar, a new package in the book's chapter,
///        one in a directory the book does not have, and a page repeating an id.
void write_overlay(const fs::path &root)
{
    write_file(root / "packages.ent", "<!ENTITY libbar-version \"3.0\">\n"
                                      "<!ENTITY newpkg-version \"0.5\">\n"
                                      "<!ENTITY % ignored \"parameter entity\">\n"
                                      "<!ENTITY newpkg-url \"&downloads;/newpkg\">\n");
    // As in the helper repository: the DOCTYPE names a general.ent the overlay lacks.
    const std::string doctype = "  <!ENTITY % general-entities SYSTEM \"../../general.ent\">\n"
                                "  %general-entities;\n";
    write_file(
        root / "general" / "genlib" / "libbar.xml",
        blfs_page("libbar", doctype, "&libbar-version;", "33333333333333333333333333333333"));
    write_file(
        root / "general" / "genlib" / "newpkg.xml",
        blfs_page("newpkg",
                  doctype + R"(  <!ENTITY newpkg-md5sum "44444444444444444444444444444444">)",
                  "&newpkg-version;", "&newpkg-md5sum;",
                  R"(<xref linkend="libfoo"/> and <xref linkend="libbar"/>)"));
    write_file(root / "extras" / "tools" / "extra.xml",
               blfs_page("extra", doctype + "  <!ENTITY extra-version \"9\">", "&extra-version;",
                         "55555555555555555555555555555555", "<xref linkend=\"newpkg\"/>"));
    write_file(root / "zz" / "newpkg-copy.xml",
               blfs_page("newpkg", doctype, "7.7", "66666666666666666666666666666666"));
}

/// @brief Loaded nodes with the loader's warnings.
struct Loaded
{
    std::vector<PackageNode> nodes;
    std::vector<std::string> warnings;
};

/// @brief Loads the fixture book with @p overlays.
Loaded load(const fs::path &book, const std::vector<fs::path> &overlays)
{
    auto loader = alfs::parser::make_book_loader(alfs::core::BookSource::BLFS);
    alfs::core::BookOverrides overrides;
    overrides.overlay_dirs = overlays;
    loader->set_overrides(overrides);
    Loaded loaded;
    loaded.nodes = loader->load_book_directory(book);
    loaded.warnings = loader->warnings();
    return loaded;
}

/// @brief Returns the node with xml id @p id; asserts that exactly one exists.
/// @throws std::runtime_error If a check fails.
const PackageNode &node(const std::vector<PackageNode> &nodes, std::string_view id)
{
    require(std::ranges::count(nodes, id, &PackageNode::xml_id) == 1,
            "exactly one node has the xml id");
    return *std::ranges::find(nodes, id, &PackageNode::xml_id);
}

/// @brief The node's commands joined by newlines.
std::string commands_of(const PackageNode &package)
{
    std::string text;
    for (const auto &step : package.steps)
        for (const auto &command : step.commands)
            text += command + "\n";
    return text;
}

/// @brief Tells whether a warning contains @p text.
bool warned(const Loaded &loaded, const std::string &text)
{
    return std::ranges::any_of(loaded.warnings, [&](const std::string &warning)
                               { return warning.find(text) != std::string::npos; });
}

/// @brief Checks the book without an overlay.
/// @throws std::runtime_error If a check fails.
void test_without_overlay(const fs::path &book)
{
    const Loaded plain = load(book, {});
    require(plain.warnings.empty(), "the book alone loads without warnings");
    require(commands_of(node(plain.nodes, "libbar")).find("echo build libbar 2.0") !=
                std::string::npos,
            "without an overlay the book's libbar 2.0 is built");
    require(std::ranges::count(plain.nodes, "newpkg", &PackageNode::xml_id) == 0,
            "without an overlay there is no newpkg");
}

/// @brief Checks replacement, new pages, menu paths, entities and dependencies.
/// @throws std::runtime_error If a check fails.
void test_overlay_pages(const fs::path &book, const fs::path &overlay)
{
    const Loaded loaded = load(book, {overlay});

    // The overlay page replaces the book's, with a warning, and its version wins.
    const PackageNode &libbar = node(loaded.nodes, "libbar");
    require(commands_of(libbar).find("echo build libbar 3.0") != std::string::npos,
            "the overlay page replaces the book's libbar with version 3.0");
    require(libbar.artifacts.size() == 1, "the replaced page has one artifact");
    require(libbar.artifacts.front().filename == "libbar-3.0.tar.xz",
            "the artifact file name follows the overlay version");
    require(libbar.artifacts.front().checksum == "33333333333333333333333333333333",
            "the artifact checksum comes from the overlay page");
    require(warned(loaded, "replaces the book's page 'libbar'"),
            "replacing a book page is warned about");
    require(libbar.menu_path ==
                (std::vector<std::string>{"General Libraries and Utilities", "General Libraries"}),
            "the replaced page keeps the book's menu path");

    // A new page: version from the overlay packages.ent, MD5 from its DOCTYPE,
    // the menu of the book's chapter for its directory, and book dependencies.
    const PackageNode &newpkg = node(loaded.nodes, "newpkg");
    require(newpkg.node_id == "blfs:newpkg", "a new page gets a blfs: node id");
    require(commands_of(newpkg).find("echo build newpkg 0.5") != std::string::npos,
            "a new page takes its version from the overlay packages.ent");
    require(newpkg.artifacts.size() == 1, "the new page has one artifact");
    require(newpkg.artifacts.front().hash_algo == "md5", "the new page's checksum is an MD5");
    require(newpkg.artifacts.front().checksum == "44444444444444444444444444444444",
            "the new page's MD5 comes from its DOCTYPE entity");
    require(newpkg.menu_path == libbar.menu_path,
            "a new page in a book directory gets that chapter's menu path");
    require(newpkg.dependencies.required == (std::vector<std::string>{"libfoo", "libbar"}),
            "a new page's xref dependencies name book pages");
    require(newpkg.buildable, "a new page is buildable");

    // A directory the book does not have: the menu comes from the directories.
    const PackageNode &extra = node(loaded.nodes, "extra");
    require(extra.menu_path == (std::vector<std::string>{"Overlay", "extras", "tools"}),
            "a directory unknown to the book gets an Overlay menu path");
    require(extra.dependencies.required == std::vector<std::string>{"newpkg"},
            "a page in an unknown directory keeps its dependencies");
    require(commands_of(extra).find("echo build extra 9") != std::string::npos,
            "the page in the unknown directory is built with its version");

    // The second page with the id newpkg is ignored with a warning.
    require(warned(loaded, "repeats the id 'newpkg'"), "a repeated id is warned about");
    require(commands_of(newpkg).find("7.7") == std::string::npos,
            "the second page with a repeated id is ignored");

    // The book's own pages stay.
    require(commands_of(node(loaded.nodes, "libfoo")).find("echo build libfoo 1.0") !=
                std::string::npos,
            "the book's own pages stay");
}

/// @brief Checks that a later overlay wins and that a missing overlay is an error.
/// @throws std::runtime_error If a check fails.
void test_overlay_order_and_errors(const fs::path &book, const fs::path &overlay,
                                   const fs::path &scratch)
{
    const fs::path second = scratch / "second-overlay";
    write_file(second / "packages.ent", "<!ENTITY libbar-version \"4.0\">\n");
    const Loaded loaded = load(book, {overlay, second});
    require(commands_of(node(loaded.nodes, "libbar")).find("echo build libbar 4.0") !=
                std::string::npos,
            "a later overlay wins");

    bool threw = false;
    try
    {
        (void)load(book, {scratch / "missing"});
    }
    catch (const std::runtime_error &error)
    {
        threw = std::string(error.what()).find("blfs_overlay") != std::string::npos;
    }
    require(threw, "a missing overlay directory is an error naming blfs_overlay");
}

/// @brief Checks the configuration key and the plan staleness hash.
/// @throws std::runtime_error If a check fails.
void test_config(const fs::path &overlay, const fs::path &scratch)
{
    const fs::path config_path = scratch / "distro.toml";
    write_file(config_path, "[books]\nblfs_overlay = [\"" + overlay.string() + "\"]\n");
    const alfs::core::DistroConfig config =
        alfs::core::DistroConfig::load_from_file(config_path.string());
    require(config.blfs_overlay == std::vector<std::string>{overlay.string()},
            "blfs_overlay loads as a list");
    require(config.to_toml().find("blfs_overlay") != std::string::npos, "blfs_overlay is saved");
    require(alfs::core::DistroConfig().to_toml().find("blfs_overlay") == std::string::npos,
            "no overlay writes no blfs_overlay key");

    write_file(config_path, "[books]\nblfs_overlay = \"" + overlay.string() + "\"\n");
    bool threw = false;
    try
    {
        (void)alfs::core::DistroConfig::load_from_file(config_path.string());
    }
    catch (const std::runtime_error &)
    {
        threw = true;
    }
    require(threw, "a blfs_overlay that is not a list is refused");

    // Editing an overlay page makes a saved plan stale.
    const std::string before = alfs::core::plan_config_hash(config);
    require(alfs::core::plan_config_hash(config) == before,
            "the config hash is stable while the overlay is unchanged");
    write_file(overlay / "extras" / "tools" / "extra.xml", "<sect1 id=\"extra\"/>");
    require(alfs::core::plan_config_hash(config) != before,
            "editing an overlay page changes the config hash");
}

/// @brief Checks unreadable overlay entries: a closed subdirectory is skipped, an
///        unreadable page is an error that names it (in the hash and in the loader).
/// @throws std::runtime_error If a check fails.
void test_unreadable_entries(const fs::path &book, const fs::path &scratch)
{
    if (::geteuid() == 0)
        return; // root reads everything; the permission checks cannot fail
    const fs::path overlay = scratch / "closed-overlay";
    write_file(overlay / "closed" / "hidden.xml", "<sect1 id=\"hidden\"/>");
    fs::permissions(overlay / "closed", fs::perms::none);
    alfs::core::DistroConfig config;
    config.blfs_overlay = {overlay.string()};
    const std::string hash = alfs::core::plan_config_hash(config);
    require(std::ranges::none_of(load(book, {overlay}).nodes, [](const PackageNode &package)
                                 { return package.xml_id == "hidden"; }),
            "a page in a closed subdirectory is skipped");

    const fs::path page = overlay / "unreadable.xml";
    write_file(page, "<sect1 id=\"unreadable\"/>");
    fs::permissions(page, fs::perms::none);
    const auto error_of = [](const auto &action)
    {
        try
        {
            action();
        }
        catch (const std::runtime_error &error)
        {
            return std::string(error.what());
        }
        return std::string();
    };
    const std::string hash_error = error_of([&] { (void)alfs::core::plan_config_hash(config); });
    require(hash_error.find(page.string()) != std::string::npos,
            "an unreadable page is named in the config hash error");
    const std::string load_error = error_of([&] { (void)load(book, {overlay}); });
    require(load_error.find(page.string()) != std::string::npos,
            "an unreadable page is named in the loader error");
    require(!hash.empty(), "the overlay hashes before the page is made unreadable");

    fs::permissions(overlay / "closed", fs::perms::owner_all);
    fs::permissions(page, fs::perms::owner_read | fs::perms::owner_write);
}

/// @brief Checks that make-ca gets Mozilla's CA list as a source instead of downloading it.
/// @param book Fixture book.
/// @param scratch Scratch directory for the overlay.
/// @throws std::runtime_error If a check fails.
void test_make_ca_offline(const fs::path &book, const fs::path &scratch)
{
    const fs::path overlay = scratch / "make-ca-overlay";
    std::string page = blfs_page("make-ca", "", "1.16", "77777777777777777777777777777777");
    const std::string command = "echo build make-ca 1.16";
    page.replace(page.find(command), command.size(), "/usr/sbin/make-ca -g");
    write_file(overlay / "general" / "genlib" / "make-ca.xml", page);
    const Loaded loaded = load(book, {overlay});
    const PackageNode &make_ca = node(loaded.nodes, "make-ca");
    require(commands_of(make_ca).find("/usr/sbin/make-ca -C /sources/certdata.txt") !=
                    std::string::npos &&
                commands_of(make_ca).find("make-ca -g") == std::string::npos,
            "make-ca uses the certdata.txt source instead of downloading it");
    require(std::ranges::count(make_ca.artifacts, std::string("certdata.txt"),
                               &alfs::core::SourceArtifact::filename) == 1,
            "make-ca gets certdata.txt as one artifact");
    require(make_ca.artifacts.back().url == alfs::parser::book_artifact_helpers::kCertdataUrl &&
                make_ca.artifacts.back().checksum.empty(),
            "certdata.txt comes from Mozilla's URL without a checksum");
    require(commands_of(node(loaded.nodes, "libfoo")).find("certdata") == std::string::npos,
            "other pages are left without certdata");
}

/// @brief Checks that pages whose book needs the Internet for building get network access.
/// @param book Fixture book.
/// @param scratch Scratch directory for the overlay.
/// @throws std::runtime_error If a check fails.
void test_build_network(const fs::path &book, const fs::path &scratch)
{
    const fs::path overlay = scratch / "network-overlay";
    const std::string marker = "    <para role=\"required\">";
    for (const auto &[id, note] : std::vector<std::pair<std::string, std::string>>{
             {"netpkg", "An Internet connection is needed for building\n          this package."},
             {"mesapkg", "An Internet connection is needed for building the Nouveau Vulkan\n       "
                         "   driver."},
             {"testnet", "An Internet connection is needed for some tests of this package."}})
    {
        std::string page = blfs_page(id, "", "1.0", "88888888888888888888888888888888");
        page.insert(page.find(marker), "    <note><para>" + note + "</para></note>\n");
        write_file(overlay / "general" / "genlib" / (id + ".xml"), page);
    }
    const Loaded loaded = load(book, {overlay});
    require(node(loaded.nodes, "netpkg").needs_network,
            "a build-Internet note marks the page as needing the network");
    require(node(loaded.nodes, "mesapkg").needs_network,
            "Mesa's Nouveau Vulkan note marks the page as needing the network");
    require(!node(loaded.nodes, "testnet").needs_network,
            "an Internet note about the tests does not mark the page");
    require(!node(loaded.nodes, "libfoo").needs_network,
            "a page without a note does not need the network");
}

/// @brief Checks that a command split into revision-specific parts of one screen stays one step.
/// @param book Fixture book.
/// @param scratch Scratch directory for the overlay.
/// @throws std::runtime_error If a check fails.
void test_split_command(const fs::path &book, const fs::path &scratch)
{
    const fs::path overlay = scratch / "split-overlay";
    std::string page = blfs_page("splitpkg", "", "1.0", "99999999999999999999999999999999");
    const std::string screen = "<screen><userinput>echo build splitpkg 1.0</userinput></screen>";
    page.replace(page.find(screen), screen.size(),
                 "<screen><userinput>./configure --prefix=/usr \\</userinput>"
                 "<userinput revision='sysv'>\n    --disable-logind \\</userinput>"
                 "<userinput>\n    --disable-static &amp;&amp;\nmake</userinput></screen>\n"
                 "<screen><userinput>echo one</userinput><userinput>echo two</userinput></screen>");
    write_file(overlay / "general" / "genlib" / "splitpkg.xml", page);
    const Loaded loaded = load(book, {overlay});
    const PackageNode &split = node(loaded.nodes, "splitpkg");
    require(
        split.steps.size() == 3,
        "a command split across revision-specific parts is one step, the other parts their own");
    require(split.steps[0].commands.front() ==
                "./configure --prefix=/usr \\\n    --disable-static &&\nmake",
            "the split command is merged into one step");
    require(split.steps[1].commands.front() == "echo one" &&
                split.steps[2].commands.front() == "echo two",
            "the parts that do not continue stay separate");
}

/// @brief Checks that a heredoc whose body follows `<userinput>` in `<screen>` is completed.
/// @param book Fixture book.
/// @param scratch Scratch directory for the overlay.
/// @throws std::runtime_error If a check fails.
void test_screen_heredoc(const fs::path &book, const fs::path &scratch)
{
    const fs::path overlay = scratch / "heredoc-overlay";
    std::string page = blfs_page("heredocpkg", "", "1.0", "11111111111111111111111111111111");
    const std::string screen = "<screen><userinput>echo build heredocpkg 1.0</userinput></screen>";
    page.replace(page.find(screen), screen.size(),
                 "<screen><userinput>cat &gt; /etc/heredoc.conf &lt;&lt; \"EOF\"</userinput>\n"
                 "<literal># sample\nkey=value</literal>\nEOF</screen>");
    write_file(overlay / "general" / "genlib" / "heredocpkg.xml", page);
    const Loaded loaded = load(book, {overlay});
    const PackageNode &pkg = node(loaded.nodes, "heredocpkg");
    require(pkg.steps.size() == 1, "a here-document in a screen is one step");
    require(pkg.steps[0].commands.front() ==
                "cat > /etc/heredoc.conf << \"EOF\"\n# sample\nkey=value\nEOF",
            "the here-document is completed through its delimiter");
}
} // namespace

/// @brief Runs the BLFS overlay tests.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const TemporaryDirectory scratch;
    const fs::path book = scratch.path / "blfs";
    const fs::path overlay = scratch.path / "overlay";
    write_book(book);
    write_overlay(overlay);
    cases.run("without_overlay", [&] { test_without_overlay(book); });
    cases.run("overlay_pages", [&] { test_overlay_pages(book, overlay); });
    cases.run("overlay_order_and_errors",
              [&] { test_overlay_order_and_errors(book, overlay, scratch.path); });
    cases.run("config", [&] { test_config(overlay, scratch.path); });
    cases.run("unreadable_entries", [&] { test_unreadable_entries(book, scratch.path); });
    cases.run("make_ca_offline", [&] { test_make_ca_offline(book, scratch.path); });
    cases.run("build_network", [&] { test_build_network(book, scratch.path); });
    cases.run("split_command", [&] { test_split_command(book, scratch.path); });
    cases.run("screen_heredoc", [&] { test_screen_heredoc(book, scratch.path); });
    return cases.finish();
}
