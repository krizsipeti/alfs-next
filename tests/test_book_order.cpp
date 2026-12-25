#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/parser/DependencyResolver.hpp"
#include "alfs/parser/EntityResolver.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

/// @brief Checks that configured placeholder values fill book commands.
///
/// @details A command runs when all of its placeholders have values and is
/// otherwise left out and reported; the values change the node hash. Prompt
/// screens without a command and Kerberos master-key prompts never run.
///
/// @throws std::runtime_error If a check fails.
void test_configured_placeholders()
{
    const std::string page = R"(<sect1 id="filled-page">
  <title>Filled</title>
  <sect2 role="package"><para>Package</para></sect2>
  <sect2 role="installation"><screen><userinput>make install</userinput></screen></sect2>
  <sect2 role="configuration">
    <screen role="root"><userinput>usermod -a -G kvm <replaceable>&lt;username&gt;</replaceable></userinput></screen>
    <screen role="root"><userinput>echo root: <replaceable>&lt;LOGIN&gt;</replaceable> &gt;&gt; /etc/aliases</userinput></screen>
    <screen role="root"><userinput>systemctl enable wpa_supplicant@<replaceable>wlan0</replaceable></userinput></screen>
    <screen role="root"><userinput>chown <replaceable>&lt;username&gt;</replaceable> <replaceable>&lt;/path/to/tree&gt;</replaceable></userinput></screen>
    <screen role="root"><userinput>kdb5_util create -r <replaceable>&lt;EXAMPLE.ORG&gt;</replaceable> -s</userinput></screen>
    <screen role="root"><userinput><prompt>kadmin.local:</prompt> ktadd host/<replaceable>&lt;EXAMPLE.ORG&gt;</replaceable></userinput></screen>
  </sect2>
</sect1>)";
    const auto commands_of = [](const alfs::core::PackageNode &package)
    {
        std::vector<std::string> commands;
        for (const auto &step : package.steps)
            commands.insert(commands.end(), step.commands.begin(), step.commands.end());
        return commands;
    };
    const auto load = [&page](std::map<std::string, std::string> replaceables)
    {
        auto node = alfs::parser::make_book_loader(alfs::core::BookSource::BLFS, "systemd", "A4",
                                                   {}, std::move(replaceables))
                        ->parse_package_xml(page);
        require(node.has_value(), "the placeholder page parses");
        return *node;
    };

    const alfs::core::PackageNode unset = load({});
    require(commands_of(unset) == std::vector<std::string>{"make install"},
            "without configured values only the plain install command is kept");
    require(unset.manual_placeholders ==
                std::vector<std::string>{"<username>", "<LOGIN>", "<wlan0>", "</path/to/tree>"},
            "without configured values every placeholder is left for the user");
    require(unset.user_placeholders == unset.manual_placeholders,
            "without configured values the user placeholders are the manual ones");

    // The loader gets every spelling of a value (PlaceholderRules::values_for()).
    const alfs::core::PackageNode filled = load({{"<username>", "pkr"},
                                                 {"<LOGIN>", "pkr"},
                                                 {"<wlan0>", "wlp2s0"},
                                                 {"<EXAMPLE.ORG>", "EXAMPLE.HU"}});
    require(commands_of(filled) ==
                std::vector<std::string>{"make install", "usermod -a -G kvm pkr",
                                         "echo root: pkr >> /etc/aliases",
                                         "systemctl enable wpa_supplicant@wlp2s0"},
            "configured placeholder values fill the book commands");
    require(filled.manual_placeholders == std::vector<std::string>{"</path/to/tree>"},
            "only the placeholder without a configured value stays manual");
    require(filled.user_placeholders ==
                std::vector<std::string>{"<username>", "<LOGIN>", "<wlan0>", "</path/to/tree>"},
            "the parse keeps every placeholder the user can configure");

    const alfs::core::PackageNode other = load({{"<username>", "anna"},
                                                {"<LOGIN>", "anna"},
                                                {"<wlan0>", "wlp2s0"},
                                                {"<EXAMPLE.ORG>", "EXAMPLE.HU"}});
    require(filled.compute_node_hash() != unset.compute_node_hash(),
            "configured placeholder values change the node hash");
    require(filled.compute_node_hash() != other.compute_node_hash(),
            "different placeholder values give different node hashes");
    // The parse-time placeholder list is not part of the plan's JSON.
    require(!nlohmann::json(filled).contains("user_placeholders"),
            "the parse-time placeholder list is not part of the plan JSON");
}

/// @brief Checks book traversal: entities, XIncludes, missing include diagnostics, the
///        execution order of each book, grouped packages, and the generated commands.
/// @throws std::runtime_error If a check fails.
void test_book_traversal()
{
    namespace fs = std::filesystem;
    const auto temp_root = alfs::test::make_temp_dir("alfs-next-book-order");
    fs::create_directories(temp_root);

    const auto entity_root = temp_root / "conditional-entities";
    fs::create_directories(entity_root);
    {
        std::ofstream entities(entity_root / "general.ent");
        entities << R"ENTITY(<!ENTITY % development "INCLUDE">
<!ENTITY % release "IGNORE">
<!ENTITY % systemd "INCLUDE">
<!ENTITY % sysv "IGNORE">
<!ENTITY % relnum "11.3">
<!ENTITY patch-root "https://linuxfromscratch.org">
<!ENTITY patch-url "&patch-root;/patches/blfs/&patch-version;">
<![ %development; [
  <![ %systemd; [
    <!ENTITY patch-version "svn">
  ]]>
]]>
<![ %release; [
  <![ %systemd; [
    <!ENTITY patch-version "%relnum;">
  ]]>
]]>
<!-- <!ENTITY patch-version "0.0"> -->
)ENTITY";
    }
    alfs::parser::EntityResolver conditional_entities;
    conditional_entities.load_book_entities(entity_root);
    require(conditional_entities.expand("&patch-root;") == "https://linuxfromscratch.org",
            "a plain entity expands to its value");
    const std::string expanded_patch_url = conditional_entities.expand("&patch-url;");
    require(expanded_patch_url == "https://linuxfromscratch.org/patches/blfs/svn",
            "the development branch selects the svn patch version");
    require(expanded_patch_url.find("11.3") == std::string::npos,
            "the ignored release branch does not set the patch version");
    require(expanded_patch_url.find("0.0") == std::string::npos,
            "a commented-out entity declaration is ignored");
    require(conditional_entities.expand("%relnum;") == "11.3",
            "a parameter entity expands to its value");

    const auto two_pass_root = temp_root / "two-pass-entities";
    fs::create_directories(two_pass_root);
    {
        std::ofstream general(two_pass_root / "general.ent");
        general << R"ENTITY(<![ %development; [
  <!ENTITY version "systemd">
]]>
)ENTITY";
        std::ofstream version(two_pass_root / "version.ent");
        version << R"ENTITY(<!ENTITY % development "INCLUDE">
)ENTITY";
    }
    alfs::parser::EntityResolver two_pass_entities;
    two_pass_entities.load_book_entities(two_pass_root);
    require(two_pass_entities.expand("&version;") == "systemd",
            "a conditional section switched on by a later file is applied");

    const auto default_dev_root = temp_root / "default-dev-entities";
    fs::create_directories(default_dev_root);
    {
        std::ofstream general(default_dev_root / "general.ent");
        general << R"ENTITY(<![ %development; [
  <!ENTITY version "dev-test">
]]>
)ENTITY";
    }
    alfs::parser::EntityResolver default_dev_entities;
    default_dev_entities.load_book_entities(default_dev_root);
    require(default_dev_entities.expand("&version;") == "dev-test",
            "the development branch is on by default");
    require(default_dev_entities.expand("&versiond;") == "dev-test",
            "versiond defaults to the version");
    require(default_dev_entities.expand("&releasedate;") == "development",
            "the release date defaults to development");
    // The default copyright range ends in the year the program was built.
    const std::string build_copyright = "1999-" + std::string(std::string_view(__DATE__).substr(7));
    require(default_dev_entities.expand("&copyrightdate;") == build_copyright,
            "the copyright range ends in the build year");

    const auto missing_version_ent_root = temp_root / "missing-version-ent";
    fs::create_directories(missing_version_ent_root);
    {
        std::ofstream general(missing_version_ent_root / "general.ent");
        general << "<!ENTITY dummy \"ok\">\n";
    }
    alfs::parser::EntityResolver systemd_fallback_entities;
    systemd_fallback_entities.load_book_entities(missing_version_ent_root);
    require(systemd_fallback_entities.expand("&version;") == "systemd",
            "a book without a version falls back to systemd");
    require(systemd_fallback_entities.expand("&versiond;") == "systemd",
            "a book without a versiond falls back to systemd");
    require(systemd_fallback_entities.expand("&releasedate;") == "development",
            "a book without a release date falls back to development");
    require(systemd_fallback_entities.expand("&copyrightdate;") == build_copyright,
            "a book without a copyright date ends in the build year");

    const auto sysv_fallback_root = temp_root / "sysv-fallback-ent";
    fs::create_directories(sysv_fallback_root);
    {
        std::ofstream general(sysv_fallback_root / "general.ent");
        general << R"ENTITY(<!ENTITY % systemd "IGNORE">
<!ENTITY % sysv "INCLUDE">
)ENTITY";
    }
    alfs::parser::EntityResolver sysv_fallback_entities;
    sysv_fallback_entities.load_book_entities(sysv_fallback_root);
    require(sysv_fallback_entities.expand("&version;") == "sysv",
            "a SysV book falls back to the sysv version");
    require(sysv_fallback_entities.expand("&versiond;") == "sysv",
            "a SysV book falls back to the sysv versiond");

    const auto explicit_version_root = temp_root / "explicit-version-ent";
    fs::create_directories(explicit_version_root);
    {
        std::ofstream version(explicit_version_root / "version.ent");
        version << R"ENTITY(<!ENTITY version "12.3-systemd">
<!ENTITY versiond "12.3-systemd">
<!ENTITY releasedate "March 1st, 2025">
<!ENTITY copyrightdate "1999-2025">
)ENTITY";
    }
    alfs::parser::EntityResolver explicit_version_entities;
    explicit_version_entities.load_book_entities(explicit_version_root);
    require(explicit_version_entities.expand("&version;") == "12.3-systemd",
            "an explicit version is kept");
    require(explicit_version_entities.expand("&releasedate;") == "March 1st, 2025",
            "an explicit release date is kept");

    // Page copies share the frozen book entities: overrides stay local, a
    // page DOCTYPE re-including the book's entity file replays it in order
    // (later declarations win), and repeated identical replays stay correct.
    const auto layered_root = temp_root / "layered-entities";
    fs::create_directories(layered_root / "chapter");
    {
        std::ofstream general(layered_root / "general.ent");
        general << R"ENTITY(<!ENTITY shared "book">
<![ %development; [
  <!ENTITY branch "development">
]]>
)ENTITY";
    }
    alfs::parser::EntityResolver layered_book;
    layered_book.load_book_entities(layered_root);
    const std::string page_doctype_prefix =
        "<!DOCTYPE sect1 [\n"
        "  <!ENTITY % general-entities SYSTEM \"../general.ent\">\n";
    for (int page = 0; page < 2; ++page)
    {
        alfs::parser::EntityResolver plain_page = layered_book;
        plain_page.load_inline_doctype(page_doctype_prefix + "]>\n<sect1/>",
                                       layered_root / "chapter");
        require(plain_page.expand("&shared;/&branch;") == "book/development",
                "a page re-including the book entities sees the book values");
    }
    alfs::parser::EntityResolver overriding_page = layered_book;
    overriding_page.load_inline_doctype("<!DOCTYPE sect1 [\n"
                                        "  <!ENTITY shared \"page\">\n"
                                        "  <!ENTITY % general-entities SYSTEM \"../general.ent\">\n"
                                        "  <!ENTITY local \"only-here\">\n"
                                        "]>\n<sect1/>",
                                        layered_root / "chapter");
    require(overriding_page.expand("&shared;") == "book",
            "the replayed book entity file overrides an earlier page declaration");
    require(overriding_page.expand("&local;") == "only-here", "a page keeps its own local entity");
    alfs::parser::EntityResolver late_override_page = layered_book;
    late_override_page.load_inline_doctype(page_doctype_prefix +
                                               "  <!ENTITY shared \"late\">\n]>\n<sect1/>",
                                           layered_root / "chapter");
    require(late_override_page.expand("&shared;") == "late",
            "a page declaration after the replay overrides the book entity");
    require(layered_book.expand("&shared;|&local;") == "book|&local;",
            "page overrides never reach the book entities");

    // Entity files written after the book was loaded, so only pages read them.
    std::ofstream(layered_root / "chapter" / "page.ent") << "<!ENTITY shared \"other\">\n";
    std::ofstream(layered_root / "chapter" / "loop.ent")
        << "<!ENTITY % again SYSTEM \"loop.ent\">\n<!ENTITY looped \"yes\">\n";
    std::ofstream(temp_root / "outside.ent") << "<!ENTITY secret \"leaked\">\n";
    const auto page_with = [](const std::string &system_id)
    {
        return "<!DOCTYPE sect1 [\n  <!ENTITY % file SYSTEM \"" + system_id + "\">\n]>\n<sect1/>";
    };
    // A page with a pinned entity never makes a no-op memo that an unpinned page reuses.
    alfs::parser::EntityResolver pinned_page = layered_book;
    pinned_page.pin_entity("shared", "book"); // the frozen value: the local layer stays empty
    pinned_page.load_inline_doctype(page_with("page.ent"), layered_root / "chapter");
    require(pinned_page.expand("&shared;") == "book", "a pinned entity keeps its frozen value");
    alfs::parser::EntityResolver unpinned_page = layered_book;
    unpinned_page.load_inline_doctype(page_with("page.ent"), layered_root / "chapter");
    require(unpinned_page.expand("&shared;") == "other",
            "an unpinned page reads the new entity file");
    // A file that includes itself is read once instead of recursing forever.
    alfs::parser::EntityResolver looping_page = layered_book;
    looping_page.load_inline_doctype(page_with("loop.ent"), layered_root / "chapter");
    require(looping_page.expand("&looped;") == "yes", "a self-including entity file is read once");
    // SYSTEM paths stay inside the book: neither "../.." out of it nor absolute.
    alfs::parser::EntityResolver escaping_page = layered_book;
    escaping_page.load_inline_doctype(page_with("../../outside.ent"), layered_root / "chapter");
    escaping_page.load_inline_doctype(page_with((temp_root / "outside.ent").string()),
                                      layered_root / "chapter");
    require(escaping_page.expand("&secret;") == "&secret;",
            "an entity file outside the book is not read");
    // Entities that multiply each other stop at the size limit instead of taking gigabytes.
    {
        std::string doctype =
            "<!DOCTYPE sect1 [\n  <!ENTITY lol0 \"" + std::string(1000, 'x') + "\">\n";
        for (int level = 1; level <= 7; ++level)
        {
            std::string value;
            for (int copy = 0; copy < 10; ++copy)
                value += "&lol" + std::to_string(level - 1) + ";";
            doctype += "  <!ENTITY lol" + std::to_string(level) + " \"" + value + "\">\n";
        }
        doctype += "]>\n<sect1/>";
        alfs::parser::EntityResolver bomb = layered_book;
        bomb.load_inline_doctype(doctype, layered_root / "chapter");
        const std::string expanded = bomb.expand("&lol7;");
        require(expanded.size() <= std::size_t{128} * 1024 * 1024,
                "nested entity expansion stops at the size limit");
        require(bomb.expand("&lol1;").size() == 10'000U,
                "a single entity level still expands in full");
    }

    {
        std::ofstream index(temp_root / "index.xml");
        index << R"(<book xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="chapter.xml"/>
</book>)";
        std::ofstream chapter(temp_root / "chapter.xml");
        chapter << R"(<chapter xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="second.xml"/>
  <xi:include href="first.xml"/>
</chapter>)";
        for (const auto &[filename, package_id] :
             {std::pair{"first.xml", "first"}, std::pair{"second.xml", "second"}})
        {
            std::ofstream package(temp_root / filename);
            package << "<sect1 id=\"" << package_id << "\">"
                    << "<title>" << package_id << "</title>"
                    << "<sect2 role=\"installation\"><screen><userinput>echo " << package_id
                    << "</userinput></screen></sect2></sect1>";
        }
    }

    const auto nodes = ([&]() { auto loader = alfs::parser::make_book_loader(alfs::core::BookSource::BLFS); return loader->load_book_directory(temp_root); })();
    require(nodes.size() == 2, "the book loads both packages");
    require(nodes[0].node_id == "blfs:second", "the first included package comes first");
    require(nodes[1].node_id == "blfs:first", "the second included package comes second");

    const auto missing_xml_root = temp_root / "missing-xml";
    fs::create_directories(missing_xml_root);
    {
        std::ofstream index(missing_xml_root / "index.xml");
        index << R"(<book xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="missing-package.xml"/>
</book>)";
    }
    bool missing_xml_reported = false;
    try
    {
        auto loader = alfs::parser::make_book_loader(alfs::core::BookSource::BLFS);
        (void)loader->load_book_directory(missing_xml_root);
    }
    catch (const std::runtime_error &error)
    {
        missing_xml_reported =
            std::string(error.what()).find("missing-package.xml") != std::string::npos;
    }
    require(missing_xml_reported, "a missing included file is reported by name");

    const auto parsing_root = temp_root / "parsing";
    fs::create_directories(parsing_root);
    {
        std::ofstream index(parsing_root / "index.xml");
        index << R"(<book xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="perl-uri.xml"/>
  <xi:include href="java.xml"/>
</book>)";
        std::ofstream perl_uri(parsing_root / "perl-uri.xml");
        perl_uri << R"(<sect2 xmlns:xi="http://www.w3.org/2001/XInclude" id="perl-uri">
  <title>URI</title>
  <sect3 role="package"/>
  <sect3 role="installation">
    <xi:include href="perl-install.xml"/>
  </sect3>
</sect2>)";
        std::ofstream perl_install(parsing_root / "perl-install.xml");
        perl_install << R"(<para>
  <screen><userinput>perl Makefile.PL &amp;&amp; make</userinput></screen>
  <screen role="root"><userinput>make install</userinput></screen>
</para>)";
        std::ofstream java(parsing_root / "java.xml");
        java << R"(<sect1 id="java"><title>Java</title>
  <sect2 role="package"><title>Java overview</title></sect2>
  <sect2 id="java-bin" role="package">
    <title>Binary JDK</title>
    <para role="required"><xref linkend="base-tool"/></para>
  </sect2>
  <sect2 role="installation">
    <title>Installation</title>
    <screen role="root"><userinput>install -d /opt/jdk</userinput></screen>
  </sect2>
</sect1>)";
    }

    const auto parsing_nodes =
        ([&]() { auto loader = alfs::parser::make_book_loader(alfs::core::BookSource::BLFS); return loader->load_book_directory(parsing_root); })();
    const auto perl_uri_node = std::ranges::find_if(parsing_nodes, [](const auto &node)
                                                    { return node.node_id == "blfs:perl-uri"; });
    require(perl_uri_node != parsing_nodes.end() && perl_uri_node->buildable,
            "a sect2 package page is found and buildable");
    require(perl_uri_node->steps.size() == 2,
            "the sect2 package keeps its package and install steps");
    require(perl_uri_node->steps.back().commands.front() == "make install",
            "the sect2 package installs with make install");
    const auto java_bin_node = std::ranges::find_if(parsing_nodes, [](const auto &node)
                                                    { return node.node_id == "blfs:java-bin"; });
    require(java_bin_node != parsing_nodes.end() && java_bin_node->buildable,
            "a package sect2 inside a sect1 is found and buildable");
    require(java_bin_node->dependencies.required == std::vector<std::string>{"base-tool"},
            "the inner package keeps its required dependency");
    require(java_bin_node->steps.size() == 1, "the inner package has one install step");
    require(java_bin_node->steps.front().commands.front() == "install -d /opt/jdk",
            "the inner package keeps its install command");

    const auto glfs_dbus_root = temp_root / "glfs-dbus";
    fs::create_directories(glfs_dbus_root);
    {
        std::ofstream index(glfs_dbus_root / "index.xml");
        index << R"(<book xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="dbus.xml"/>
</book>)";
        std::ofstream entities(glfs_dbus_root / "xent.ent");
        entities << R"ENTITY(<!ENTITY dbus-m64 "
<para>Install <application>D-Bus</application> in the system.</para>
<screen><userinput>mkdir build &amp;&amp; ninja</userinput></screen>">)ENTITY";
        std::ofstream dbus(glfs_dbus_root / "dbus.xml");
        dbus << R"(<sect1 id="dbus"><title>D-Bus</title>
  <sect2 role="package"/>
  <sect2 role="installation">&dbus-m64;</sect2>
</sect1>)";
    }

    const auto glfs_dbus_nodes =
        ([&]() { auto loader = alfs::parser::make_book_loader(alfs::core::BookSource::GLFS); return loader->load_book_directory(glfs_dbus_root); })();
    const auto glfs_dbus = std::ranges::find_if(glfs_dbus_nodes, [](const auto &node)
                                                { return node.node_id == "glfs:dbus"; });
    require(glfs_dbus != glfs_dbus_nodes.end() && glfs_dbus->buildable,
            "a GLFS page using an entity for its commands is buildable");
    require(glfs_dbus->steps.size() == 1, "the GLFS dbus page has one install step");
    require(glfs_dbus->steps.front().commands.front() == "mkdir build && ninja",
            "the GLFS dbus page expands the command entity");

    const auto lfs_root = temp_root / "lfs";
    fs::create_directories(lfs_root / "chapter04");
    fs::create_directories(lfs_root / "chapter05");
    fs::create_directories(lfs_root / "chapter08");
    {
        std::ofstream index(lfs_root / "index.xml");
        index << R"(<book xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="chapter04/chapter04.xml"/>
  <xi:include href="chapter05/chapter05.xml"/>
  <xi:include href="chapter08/chapter08.xml"/>
</book>)";
        std::ofstream preparation(lfs_root / "chapter04/chapter04.xml");
        preparation << R"(<chapter xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="prep.xml"/>
</chapter>)";
        std::ofstream prep_node(lfs_root / "chapter04/prep.xml");
        prep_node << R"(<sect1 id="manual-prep"><title>Manual preparation</title>
  <sect2 role="installation"><screen><userinput>echo manual</userinput></screen></sect2>
</sect1>)";
        std::ofstream toolchain(lfs_root / "chapter05/chapter05.xml");
        toolchain << R"(<chapter xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="pass1.xml"/>
  <xi:include href="recipe.xml"/>
</chapter>)";
        std::ofstream pass1(lfs_root / "chapter05/pass1.xml");
        pass1 << R"XML(<sect1 xmlns:xi="http://www.w3.org/2001/XInclude" id="toolchain-pass1">
  <title>Toolchain pass 1</title>
  <sect2 role="package">
    <xi:include href="../chapter08/system-binutils.xml"
      xpointer="xpointer(/sect1/sect2[1]/para[1])"/>
  </sect2>
  <sect2 role="installation"><screen><userinput>echo pass1</userinput></screen></sect2>
</sect1>)XML";
        std::ofstream recipe(lfs_root / "chapter05/recipe.xml");
        recipe << R"(<sect1 id="toolchain-recipe"><title>Toolchain recipe</title>
  <sect2 role="package"/>
  <sect2 role="installation">
    <screen><userinput>echo build</userinput></screen>
    <screen role="nodump"><userinput>echo example-only</userinput></screen>
  </sect2>
</sect1>)";
        std::ofstream system_chapter(lfs_root / "chapter08/chapter08.xml");
        system_chapter << R"(<chapter xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="system-prerequisite.xml"/>
  <xi:include href="system-binutils.xml"/>
</chapter>)";
        std::ofstream system_prerequisite(lfs_root / "chapter08/system-prerequisite.xml");
        system_prerequisite << R"(<sect1 id="system-prerequisite"><title>System prerequisite</title>
  <sect2 role="package"/>
  <sect2 role="installation"><screen><userinput>echo prerequisite</userinput></screen></sect2>
</sect1>)";
        std::ofstream system_binutils(lfs_root / "chapter08/system-binutils.xml");
        system_binutils << R"(<sect1 id="system-binutils"><title>System Binutils</title>
  <sect2 role="package"/>
  <sect2 role="installation"><screen><userinput>echo system-binutils</userinput></screen></sect2>
</sect1>)";
    }

    const auto lfs_nodes = ([&]() { auto loader = alfs::parser::make_book_loader(alfs::core::BookSource::LFS); return loader->load_book_directory(lfs_root); })();
    auto manual_node = std::ranges::find_if(lfs_nodes, [](const auto &node)
                                            { return node.node_id == "lfs:manual-prep"; });
    auto toolchain_node = std::ranges::find_if(lfs_nodes, [](const auto &node)
                                               { return node.node_id == "lfs:toolchain-recipe"; });
    require(manual_node != lfs_nodes.end() && !manual_node->buildable,
            "a page without a package section is not buildable");
    require(toolchain_node != lfs_nodes.end() && toolchain_node->buildable,
            "a chapter 5 recipe page is buildable");
    require(toolchain_node->context == alfs::core::ExecContext::HostCrossUser,
            "a chapter 5 package runs as the cross-build user on the host");

    const alfs::core::DistroConfig lfs_config;
    const auto lfs_plan = alfs::parser::DependencyResolver().resolve(lfs_nodes, lfs_config);
    auto plan_position = [&](const std::string &node_id)
    {
        const auto node = std::ranges::find(lfs_plan.execution_order, node_id);
        require(node != lfs_plan.execution_order.end(), "the LFS plan schedules the package");
        return std::distance(lfs_plan.execution_order.begin(), node);
    };
    require(plan_position("lfs:toolchain-pass1") < plan_position("lfs:toolchain-recipe"),
            "chapter 5 packages keep the book order");
    require(plan_position("lfs:toolchain-recipe") < plan_position("lfs:system-prerequisite"),
            "the chapter 5 recipe is built before chapter 8 packages");
    require(plan_position("lfs:system-prerequisite") < plan_position("lfs:system-binutils"),
            "a page partly included elsewhere keeps its book position");

    const auto mlfs_nodes = ([&]() { auto loader = alfs::parser::make_book_loader(alfs::core::BookSource::MLFS); return loader->load_book_directory(lfs_root); })();
    const auto mlfs_toolchain = std::ranges::find_if(
        mlfs_nodes, [](const auto &node) { return node.node_id == "mlfs:toolchain-recipe"; });
    require(mlfs_toolchain != mlfs_nodes.end() && mlfs_toolchain->buildable,
            "an MLFS chapter 5 recipe page is buildable");
    require(mlfs_toolchain->context == alfs::core::ExecContext::HostCrossUser,
            "an MLFS chapter 5 package runs as the cross-build user on the host");
    require(toolchain_node->steps.size() == 1,
            "the recipe keeps only the command that is not nodump");
    alfs::core::DistroConfig mlfs_config;
    mlfs_config.profile = "mlfs";
    const auto mlfs_plan = alfs::parser::DependencyResolver().resolve(mlfs_nodes, mlfs_config);
    auto mlfs_plan_position = [&](const std::string &node_id)
    {
        const auto node = std::ranges::find(mlfs_plan.execution_order, node_id);
        require(node != mlfs_plan.execution_order.end(), "the MLFS plan schedules the package");
        return std::distance(mlfs_plan.execution_order.begin(), node);
    };
    require(mlfs_plan_position("mlfs:toolchain-pass1") <
                mlfs_plan_position("mlfs:toolchain-recipe"),
            "MLFS chapter 5 packages keep the book order");
    require(mlfs_plan_position("mlfs:toolchain-recipe") <
                mlfs_plan_position("mlfs:system-prerequisite"),
            "the MLFS chapter 5 recipe is built before chapter 8 packages");
    require(mlfs_plan_position("mlfs:system-prerequisite") <
                mlfs_plan_position("mlfs:system-binutils"),
            "an MLFS page partly included elsewhere keeps its book position");

    const auto steam_root = temp_root / "steam";
    fs::create_directories(steam_root);
    {
        std::ofstream index(steam_root / "index.xml");
        index << R"(<book xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="steam.xml"/>
  <xi:include href="steamdeps.xml"/>
  <xi:include href="curl.xml"/>
  <xi:include href="libva.xml"/>
  <xi:include href="zenity.xml"/>
  <xi:include href="xorg-server.xml"/>
</book>)";
        std::ofstream steam(steam_root / "steam.xml");
        steam << R"(<sect1 xmlns:xi="http://www.w3.org/2001/XInclude" id="steam">
  <title>Steam</title>
  <sect2 role="package">
    <bridgehead renderas="sect3">Steam Dependencies</bridgehead>
    <para><xref linkend="steamdeps"/></para>
  </sect2>
  <sect2 role="installation"><screen><userinput>echo steam</userinput></screen></sect2>
</sect1>)";
        std::ofstream steam_dependencies(steam_root / "steamdeps.xml");
        steam_dependencies << R"(<sect1 id="steamdeps">
  <title>Steam Dependencies</title>
  <para role="required"><xref linkend="curl"/></para>
  <para role="recommended"><ulink url="https://example.test/libva.html">libva</ulink></para>
  <para role="optional"><ulink url="https://example.test/zenity.html">Zenity</ulink></para>
</sect1>)";
        for (const auto *package_id : {"curl", "libva", "zenity"})
        {
            std::ofstream package(steam_root / (std::string(package_id) + ".xml"));
            package << "<sect1 id=\"" << package_id << "\"><title>" << package_id
                    << R"(</title><sect2 role="package"/><sect2 role="installation">)"
                    << "<screen><userinput>echo " << package_id
                    << "</userinput></screen></sect2></sect1>";
        }
        std::ofstream xorg_server(steam_root / "xorg-server.xml");
        xorg_server << R"(<sect1 id="xorg-server">
  <title>Xorg Server</title>
  <sect2 role="package">
    <para role="required"><xref linkend="curl"/> (both required for <xref linkend="openrc"/>)</para>
    <bridgehead>Dependencies</bridgehead>
    <para><xref linkend="openrc"/></para>
  </sect2>
  <sect2 role="installation"><screen><userinput>echo xorg-server</userinput></screen></sect2>
</sect1>)";
    }

    auto steam_nodes = ([&]() { auto loader = alfs::parser::make_book_loader(alfs::core::BookSource::GLFS); return loader->load_book_directory(steam_root); })();
    const auto steam = std::ranges::find_if(steam_nodes, [](const auto &node)
                                            { return node.node_id == "glfs:steam"; });
    require(steam != steam_nodes.end(), "the steam page is found");
    require(steam->dependencies.required == std::vector<std::string>{"curl"},
            "steam takes the required dependency of the page it links to");
    require(steam->dependencies.recommended == std::vector<std::string>{"libva"},
            "steam takes the recommended dependency of the page it links to");
    require(steam->dependencies.optional == std::vector<std::string>{"zenity"},
            "steam takes the optional dependency of the page it links to");
    const auto xorg_server = std::ranges::find_if(steam_nodes, [](const auto &node)
                                                  { return node.node_id == "glfs:xorg-server"; });
    require(xorg_server != steam_nodes.end(), "the xorg-server page is found");
    require(xorg_server->dependencies.required == std::vector<std::string>{"curl"},
            "links in a condition note or an untyped paragraph are not dependencies");

    alfs::core::PackageNode dependency_test_base;
    dependency_test_base.node_id = "mlfs:dependency-test-base";
    dependency_test_base.xml_id = "dependency-test-base";
    dependency_test_base.book = alfs::core::BookSource::MLFS;
    dependency_test_base.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
    steam_nodes.push_back(dependency_test_base);
    alfs::core::DistroConfig steam_config;
    steam_config.profile = "glfs";
    steam_config.selected_packages = {"glfs:steam"};
    steam_config.include_optional = true;
    const auto steam_plan = alfs::parser::DependencyResolver().resolve(steam_nodes, steam_config);
    require(steam_plan.nodes.contains("glfs:curl"),
            "the plan builds the borrowed required dependency");
    require(steam_plan.nodes.contains("glfs:libva"),
            "the plan builds the borrowed recommended dependency");
    require(steam_plan.nodes.contains("glfs:zenity"),
            "the plan builds the borrowed optional dependency");
    require(!steam_plan.nodes.contains("glfs:steamdeps"),
            "the linked dependency page itself is not scheduled");

    const auto glfs_root = temp_root / "glfs";
    fs::create_directories(glfs_root);
    {
        std::ofstream index(glfs_root / "index.xml");
        index << R"(<book xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="core.xml"/>
</book>)";
        std::ofstream core(glfs_root / "core.xml");
        core << R"(<part xmlns:xi="http://www.w3.org/2001/XInclude">
  <title>Core System</title>
  <xi:include href="graphics.xml"/>
</part>)";
        std::ofstream graphics(glfs_root / "graphics.xml");
        graphics << R"(<chapter xmlns:xi="http://www.w3.org/2001/XInclude">
  <title>Graphics</title>
  <xi:include href="manual.xml"/>
  <xi:include href="consumer.xml"/>
  <xi:include href="input-drivers.xml"/>
</chapter>)";
        std::ofstream manual(glfs_root / "manual.xml");
        manual << R"(<sect1 id="manual-setup">
  <title>Manual setup</title>
  <sect2 id="manual-env">
    <title>Environment setup</title>
    <screen><userinput>export MANUAL_SETUP=1</userinput></screen>
  </sect2>
</sect1>)";
        std::ofstream package(glfs_root / "consumer.xml");
        package << R"(<sect1 id="consumer">
  <title>Consumer</title>
  <sect2 role="package">
    <para role="required"><xref linkend="manual-env"/></para>
  </sect2>
  <sect2 role="installation">
    <screen><userinput>echo consumer</userinput></screen>
  </sect2>
</sect1>)";
        std::ofstream input_drivers(glfs_root / "input-drivers.xml");
        input_drivers
            << R"(<sect1 id="xorg7-input-driver" xmlns:xi="http://www.w3.org/2001/XInclude">
  <title>Xorg Input Drivers</title>
  <sect2 role="package"><title>Introduction</title></sect2>
  <xi:include href="libevdev.xml"/>
  <xi:include href="xorg-evdev-driver.xml"/>
</sect1>)";
        std::ofstream libevdev(glfs_root / "libevdev.xml");
        libevdev << R"(<sect2 id="libevdev">
  <title>libevdev</title>
  <sect3 role="package"><para role="required"><xref linkend="manual-env"/></para></sect3>
  <sect3 role="installation"><screen><userinput>echo libevdev</userinput></screen></sect3>
</sect2>)";
        std::ofstream evdev(glfs_root / "xorg-evdev-driver.xml");
        evdev << R"(<sect2 id="xorg-evdev-driver">
  <title>Xorg Evdev Driver</title>
  <sect3 role="package"><para role="required"><xref linkend="libevdev"/></para></sect3>
  <sect3 role="installation"><screen><userinput>echo evdev</userinput></screen></sect3>
</sect2>)";
    }

    const auto glfs_nodes = ([&]() { auto loader = alfs::parser::make_book_loader(alfs::core::BookSource::GLFS); return loader->load_book_directory(glfs_root); })();
    const auto manual_env = std::ranges::find_if(glfs_nodes, [](const auto &node)
                                                 { return node.node_id == "glfs:manual-env"; });
    const auto manual_setup = std::ranges::find_if(glfs_nodes, [](const auto &node)
                                                   { return node.node_id == "glfs:manual-setup"; });
    require(manual_env != glfs_nodes.end() && manual_env->buildable && !manual_env->auto_schedule,
            "a manual sub-section is buildable but not scheduled on its own");
    require(manual_env->steps.size() == 1, "the manual sub-section has one step");
    require(manual_env->menu_path == std::vector<std::string>({"Core System", "Graphics"}),
            "the manual sub-section keeps its menu path");
    require(manual_setup != glfs_nodes.end() && manual_setup->buildable &&
                !manual_setup->auto_schedule,
            "a manual page is buildable but not scheduled on its own");

    const auto input_driver_group = std::ranges::find_if(
        glfs_nodes, [](const auto &node) { return node.node_id == "glfs:xorg7-input-driver"; });
    const auto libevdev = std::ranges::find_if(glfs_nodes, [](const auto &node)
                                               { return node.node_id == "glfs:libevdev"; });
    const auto evdev = std::ranges::find_if(glfs_nodes, [](const auto &node)
                                            { return node.node_id == "glfs:xorg-evdev-driver"; });
    require(input_driver_group != glfs_nodes.end() && !input_driver_group->buildable,
            "a driver group page is not buildable");
    require(libevdev != glfs_nodes.end() && libevdev->buildable,
            "a driver group member is buildable");
    require(evdev != glfs_nodes.end() && evdev->buildable,
            "a second driver group member is buildable");
    require(libevdev->menu_path ==
                std::vector<std::string>({"Core System", "Graphics", "Xorg Input Drivers"}),
            "a driver group member sits under the group in the menu");
    require(evdev->menu_path ==
                std::vector<std::string>({"Core System", "Graphics", "Xorg Input Drivers"}),
            "the second driver group member sits under the group in the menu");

    auto glfs_loader = alfs::parser::make_book_loader(alfs::core::BookSource::GLFS);
    const auto prose_sbu = glfs_loader->parse_package_xml(R"(<sect1 id="sbu-prose">
  <title>SBU prose</title>
  <sect2 role="package">
    <para>Estimated build time: 0.4 SBU</para>
  </sect2>
</sect1>)");
    const auto less_than_sbu = glfs_loader->parse_package_xml(R"(<sect1 id="sbu-less-than">
  <title>SBU less than</title>
  <sect2 role="package">
    <para>Estimated build time: less than 0.1 SBU</para>
  </sect2>
</sect1>)");
    const auto segmented_sbu = glfs_loader->parse_package_xml(R"(<sect1 id="sbu-segmented">
  <title>SBU segmented list</title>
  <sect2 role="package">
    <segmentedlist>
      <segtitle>Package</segtitle>
      <segtitle>Estimated Build Time</segtitle>
      <seglistitem><seg>Example</seg><seg>about 2.3 SBU</seg></seglistitem>
    </segmentedlist>
  </sect2>
</sect1>)");
    const auto table_sbu = glfs_loader->parse_package_xml(R"(<sect1 id="sbu-table">
  <title>SBU table</title>
  <sect2 role="package">
    <table><tgroup cols="2">
      <thead><row><entry>Package</entry><entry>Estimated build time</entry></row></thead>
      <tbody><row><entry>Example</entry><entry>1.2 - 1.5 SBU</entry></row></tbody>
    </tgroup></table>
  </sect2>
</sect1>)");
    const auto approximate_sbu = glfs_loader->parse_package_xml(R"(<sect1 id="sbu-approx">
  <title>SBU approximate</title>
  <sect2 role="package"><para>Approx. 1.5 SBU</para></sect2>
</sect1>)");
    const auto admonition_sbu = glfs_loader->parse_package_xml(R"(<sect1 id="sbu-admonition">
  <title>SBU admonition</title>
  <sect2 role="package">
    <note><para>Estimated build time: 99 SBU</para></note>
  </sect2>
</sect1>)");
    const auto fallback_sbu = glfs_loader->parse_package_xml(R"(<sect1 id="sbu-fallback">
  <title>SBU fallback</title>
  <para>Estimated build time: 0.6 SBU</para>
</sect1>)");
    require(prose_sbu && std::abs(prose_sbu->estimated_sbu - 0.4) < 1e-9,
            "a prose build time is read");
    require(less_than_sbu && std::abs(less_than_sbu->estimated_sbu - 0.1) < 1e-9,
            "a less-than build time is read as its bound");
    require(segmented_sbu && std::abs(segmented_sbu->estimated_sbu - 2.3) < 1e-9,
            "a build time in a segmented list is read");
    require(table_sbu && std::abs(table_sbu->estimated_sbu - 1.5) < 1e-9,
            "a build time range in a table is read as its upper bound");
    require(approximate_sbu && std::abs(approximate_sbu->estimated_sbu - 1.5) < 1e-9,
            "an approximate build time is read");
    require(admonition_sbu && admonition_sbu->estimated_sbu == 0.0,
            "a build time inside an admonition is ignored");
    require(fallback_sbu && std::abs(fallback_sbu->estimated_sbu - 0.6) < 1e-9,
            "a build time outside the package section is used as a fallback");

    const auto disk_mb = glfs_loader->parse_package_xml(R"(<sect1 id="disk-mb">
  <title>Disk MB</title>
  <sect2 role="package">
    <para>Estimated disk space required: 120 MB</para>
  </sect2>
</sect1>)");
    const auto disk_less_than = glfs_loader->parse_package_xml(R"(<sect1 id="disk-less-than">
  <title>Disk less than</title>
  <sect2 role="package"><para>Disk space: less than 1 MB</para></sect2>
</sect1>)");
    const auto disk_gb = glfs_loader->parse_package_xml(R"(<sect1 id="disk-gb">
  <title>Disk GB</title>
  <sect2 role="package"><para>About 1.5 GB disk space required</para></sect2>
</sect1>)");
    const auto disk_range = glfs_loader->parse_package_xml(R"(<sect1 id="disk-range">
  <title>Disk range</title>
  <sect2 role="package"><para>Estimated disk space: 12 - 18 MB</para></sect2>
</sect1>)");
    const auto disk_kb = glfs_loader->parse_package_xml(R"(<sect1 id="disk-kb">
  <title>Disk KB</title>
  <sect2 role="package"><para>Estimated disk space: 512 KB</para></sect2>
</sect1>)");
    const auto disk_kib = glfs_loader->parse_package_xml(R"(<sect1 id="disk-kib">
  <title>Disk KiB</title>
  <sect2 role="package"><para>Disk space: 512 KiB</para></sect2>
</sect1>)");
    const auto disk_segmented = glfs_loader->parse_package_xml(R"(<sect1 id="disk-segmented">
  <title>Disk segmented list</title>
  <sect2 role="package">
    <segmentedlist>
      <segtitle>Package</segtitle>
      <segtitle>Estimated Disk Space</segtitle>
      <seglistitem><seg>Example</seg><seg>about 2 GB</seg></seglistitem>
    </segmentedlist>
  </sect2>
</sect1>)");
    const auto disk_table = glfs_loader->parse_package_xml(R"(<sect1 id="disk-table">
  <title>Disk table</title>
  <sect2 role="package">
    <informaltable><tgroup cols="2">
      <thead><row><entry>Package</entry><entry>Disk Space</entry></row></thead>
      <tbody><row><entry>Example</entry><entry>256 MiB</entry></row></tbody>
    </tgroup></informaltable>
  </sect2>
</sect1>)");
    const auto disk_admonition = glfs_loader->parse_package_xml(R"(<sect1 id="disk-admonition">
  <title>Disk admonition</title>
  <sect2 role="package">
    <note><para>Estimated disk space required: 99 GB</para></note>
  </sect2>
</sect1>)");
    const auto disk_inactive_revision = glfs_loader->parse_package_xml(R"(<sect1 id="disk-inactive">
  <title>Disk inactive revision</title>
  <sect2 role="package">
    <para revision="sysv">Estimated disk space required: 99 GB</para>
  </sect2>
</sect1>)");
    const auto disk_decimal_comma = glfs_loader->parse_package_xml(R"(<sect1 id="disk-comma">
  <title>Disk decimal comma</title>
  <sect2 role="package"><para>Estimated disk space required: 4,2 MB</para></sect2>
</sect1>)");
    const auto disk_thousands = glfs_loader->parse_package_xml(R"(<sect1 id="disk-thousands">
  <title>Disk thousands</title>
  <sect2 role="package"><para>Estimated disk space required: 1,200 MB</para></sect2>
</sect1>)");
    const auto disk_unitless_first = glfs_loader->parse_package_xml(R"(<sect1 id="disk-unitless">
  <title>Disk number without unit first</title>
  <sect2 role="package">
    <para>Estimated disk space required: 2 passes, x264 files, 1.5x then 35 MB (with tests)</para>
  </sect2>
</sect1>)");
    const auto disk_range_units = glfs_loader->parse_package_xml(R"(<sect1 id="disk-range-units">
  <title>Disk range with units</title>
  <sect2 role="package"><para>Estimated disk space required: 900 MB to 1.2 GB</para></sect2>
</sect1>)");
    const auto disk_no_unit = glfs_loader->parse_package_xml(R"(<sect1 id="disk-no-unit">
  <title>Disk without unit</title>
  <sect2 role="package"><para>Estimated disk space required: 12 MBytes or 3 units</para></sect2>
</sect1>)");
    require(disk_decimal_comma && std::abs(disk_decimal_comma->estimated_disk_mb - 4.2) < 1e-9,
            "a decimal comma disk size is read");
    require(disk_thousands && std::abs(disk_thousands->estimated_disk_mb - 1200.0) < 1e-9,
            "a thousands separator disk size is read");
    require(disk_unitless_first && std::abs(disk_unitless_first->estimated_disk_mb - 35.0) < 1e-9,
            "a disk size after unitless numbers is read");
    require(disk_range_units &&
                std::abs(disk_range_units->estimated_disk_mb - (1.2 * 1024.0)) < 1e-9,
            "a disk size range with units is read as its upper bound");
    require(disk_no_unit && disk_no_unit->estimated_disk_mb == 0.0,
            "a disk size without a unit is ignored");
    require(disk_mb && std::abs(disk_mb->estimated_disk_mb - 120.0) < 1e-9,
            "a disk size in MB is read");
    require(disk_less_than && std::abs(disk_less_than->estimated_disk_mb - 1.0) < 1e-9,
            "a less-than disk size is read as its bound");
    require(disk_gb && std::abs(disk_gb->estimated_disk_mb - 1536.0) < 1e-9,
            "a disk size in GB is converted to MB");
    require(disk_range && std::abs(disk_range->estimated_disk_mb - 18.0) < 1e-9,
            "a disk size range is read as its upper bound");
    require(disk_kb && std::abs(disk_kb->estimated_disk_mb - 0.5) < 1e-9,
            "a disk size in KB is converted to MB");
    require(disk_kib && std::abs(disk_kib->estimated_disk_mb - 0.5) < 1e-9,
            "a disk size in KiB is converted to MB");
    require(disk_segmented && std::abs(disk_segmented->estimated_disk_mb - 2048.0) < 1e-9,
            "a disk size in a segmented list is read");
    require(disk_table && std::abs(disk_table->estimated_disk_mb - 256.0) < 1e-9,
            "a disk size in a table is read");
    require(disk_admonition && disk_admonition->estimated_disk_mb == 0.0,
            "a disk size inside an admonition is ignored");
    require(disk_inactive_revision && disk_inactive_revision->estimated_disk_mb == 0.0,
            "a disk size for another init system is ignored");
    require(disk_mb &&
                nlohmann::json(*disk_mb).get<alfs::core::PackageNode>().estimated_disk_mb == 120.0,
            "the disk size survives a JSON round trip");

    const auto grouped_package = glfs_loader->parse_package_xml(R"(<sect1 id="xorg7-lib">
  <title>Xorg Libraries</title>
  <sect2 role="package">
    <itemizedlist>
          <listitem><para><ulink url="https://example.test/lib/"/></para></listitem>
    </itemizedlist>
  </sect2>
  <sect2>
    <title>Downloading Xorg Libraries</title>
    <screen><userinput>cat &gt; xorg-list &lt;&lt; "EOF"
    <literal>
libX11-1.tar.xz
    libXext-2.tar.xz
    </literal>
EOF</userinput></screen>
    <screen><userinput>mkdir x7lib &amp;&amp; cd x7lib &amp;&amp; wget -i ../xorg-list -B https://example.test/lib/</userinput></screen>
  </sect2>
  <sect2 role="installation">
        <screen><userinput>for package in $(grep -v '^#' ../xorg-list); do build "$package"; done</userinput></screen>
        <screen><userinput>for package in $(grep -v '^#' ../xorg-list); do build32 "$package"; done</userinput></screen>
  </sect2>
</sect1>)");
    require(grouped_package.has_value(), "the grouped package page parses");
    require(grouped_package->artifacts.size() == 2,
            "the grouped package lists both member archives");
    require(grouped_package->artifacts[0].url == "https://example.test/lib/libX11-1.tar.xz",
            "the member archive URL keeps the book's directory");
    require(grouped_package->steps.size() == 6,
            "the grouped package has one step per member and phase");
    require(grouped_package->steps[1].commands[0].find("wget -i") != std::string::npos,
            "the grouped package keeps the download step");
    require(grouped_package->steps[2].resume_unit == "package:libX11-1.tar.xz",
            "the first member step resumes by archive name");
    require(grouped_package->steps[2].commands[0].starts_with("cd /sources/x7lib &&"),
            "member steps run in the group's source directory");
    require(grouped_package->steps[2].commands[0].find("for package in 'libX11-1.tar.xz'") !=
                std::string::npos,
            "the first member step builds only its archive");
    require(grouped_package->steps[3].resume_unit == "package:libXext-2.tar.xz",
            "the second member step resumes by archive name");
    require(grouped_package->steps[3].commands[0].find("for package in 'libXext-2.tar.xz'") !=
                std::string::npos,
            "the second member step builds only its archive");
    require(grouped_package->steps[4].resume_unit == "package:libX11-1.tar.xz:phase-2",
            "the second phase of the first member resumes separately");
    require(grouped_package->steps[5].resume_unit == "package:libXext-2.tar.xz:phase-2",
            "the second phase of the second member resumes separately");
    require(std::all_of(grouped_package->artifacts.begin(), grouped_package->artifacts.end(),
                        [](const auto &artifact)
                        {
                            return artifact.hash_algo.empty() && artifact.checksum.empty() &&
                                   artifact.filename.find(' ') == std::string::npos;
                        }),
            "member archives have no checksum and no spaces in their names");
    const auto restored_grouped_package =
        nlohmann::json(*grouped_package).get<alfs::core::PackageNode>();
    require(restored_grouped_package.steps[2].resume_unit == "package:libX11-1.tar.xz",
            "the member resume unit survives a JSON round trip");

    auto blfs_loader = alfs::parser::make_book_loader(alfs::core::BookSource::BLFS);
    const auto blfs_grouped_package = blfs_loader->parse_package_xml(R"(<sect1 id="blfs-grouped">
  <title>BLFS grouped packages</title>
  <sect2 role="package">
    <itemizedlist>
      <listitem><para><ulink url="https://example.test/blfs/"/></para></listitem>
    </itemizedlist>
  </sect2>
  <sect2>
    <title>Downloading BLFS grouped packages</title>
    <screen><userinput>mkdir blfs-grouped &amp;&amp; cd blfs-grouped</userinput></screen>
    <screen><userinput>cat &gt; blfs-list.md5 &lt;&lt; "EOF"
    <literal>
0123456789abcdef0123456789abcdef  lib-alpha.tar.xz
fedcba9876543210fedcba9876543210  lib-beta.tar.xz
    </literal>
EOF</userinput></screen>
  </sect2>
  <sect2 role="installation">
    <screen><userinput>bash -e</userinput></screen>
    <screen><userinput>for package in $(grep -v '^#' ../blfs-list.md5); do tar -xf $package; done</userinput></screen>
    <screen><userinput>exit</userinput></screen>
    <screen><userinput>for package in $(grep -v '^#' ../blfs-list.md5); do ./configure --prefix=/usr &amp;&amp; make; done</userinput></screen>
    <screen><userinput>exit</userinput></screen>
  </sect2>
</sect1>)");
    require(blfs_grouped_package.has_value(), "the BLFS grouped package page parses");
    const auto &blfs_grouped = *blfs_grouped_package;
    require(blfs_grouped.artifacts.size() == 2,
            "the BLFS grouped package lists both member archives");
    const auto find_grouped_artifact =
        [&](const std::string &filename) -> const alfs::core::SourceArtifact *
    {
        const auto artifact =
            std::ranges::find_if(blfs_grouped.artifacts, [&](const auto &candidate)
                                 { return candidate.filename == filename; });
        return artifact == blfs_grouped.artifacts.end() ? nullptr : &*artifact;
    };
    const auto *alpha_artifact = find_grouped_artifact("lib-alpha.tar.xz");
    const auto *beta_artifact = find_grouped_artifact("lib-beta.tar.xz");
    require(alpha_artifact != nullptr && alpha_artifact->hash_algo == "md5" &&
                alpha_artifact->checksum == "0123456789abcdef0123456789abcdef",
            "the first member archive takes its md5 checksum from the book");
    require(beta_artifact != nullptr && beta_artifact->hash_algo == "md5" &&
                beta_artifact->checksum == "fedcba9876543210fedcba9876543210",
            "the second member archive takes its md5 checksum from the book");
    const auto has_loop_for_filename = [&](const std::string &filename)
    {
        return std::ranges::any_of(
            blfs_grouped.steps,
            [&](const auto &step)
            {
                return std::any_of(step.commands.begin(), step.commands.end(),
                                   [&](const std::string &command)
                                   {
                                       return command.find("for package in '" + filename + "'") !=
                                              std::string::npos;
                                   });
            });
    };
    require(has_loop_for_filename("lib-alpha.tar.xz"), "the first member gets its own build loop");
    require(has_loop_for_filename("lib-beta.tar.xz"), "the second member gets its own build loop");
    require(std::ranges::none_of(blfs_grouped.steps,
                                 [](const auto &step)
                                 {
                                     return std::any_of(
                                         step.commands.begin(), step.commands.end(),
                                         [](const std::string &command)
                                         {
                                             return command.find("bash -e") != std::string::npos ||
                                                    command.find("exit") != std::string::npos;
                                         });
                                 }),
            "member build loops neither start a new shell nor exit");

    const auto while_read_group = glfs_loader->parse_package_xml(R"(<sect1 id="while-read-group">
  <title>While-read grouped packages</title>
  <sect2 role="package">
    <itemizedlist>
      <listitem><para><ulink url="https://example.test/frameworks/"/></para></listitem>
    </itemizedlist>
  </sect2>
  <sect2>
    <title>Downloading framework packages</title>
    <screen><userinput>mkdir frameworks &amp;&amp; cd frameworks</userinput></screen>
    <screen><userinput>cat &gt; frameworks.md5 &lt;&lt; "EOF"
    <literal>
0123456789abcdef0123456789abcdef  framework-one.tar.xz
    </literal>
EOF</userinput></screen>
  </sect2>
  <sect2 role="installation">
    <screen><userinput>bash -e</userinput></screen>
    <screen><userinput>while read -r line; do tar -xf "$line"; done &lt; frameworks.md5
exit</userinput></screen>
    <screen><userinput>exit</userinput></screen>
  </sect2>
</sect1>)");
    require(while_read_group.has_value(), "the while-read group page parses");
    require(std::any_of(while_read_group->steps.begin(), while_read_group->steps.end(),
                        [](const auto &step)
                        {
                            return std::any_of(step.commands.begin(), step.commands.end(),
                                               [](const std::string &command)
                                               {
                                                   return command.find("while read -r line") !=
                                                          std::string::npos;
                                               });
                        }),
            "the while-read loop is kept");
    require(std::none_of(while_read_group->steps.begin(), while_read_group->steps.end(),
                         [](const auto &step)
                         {
                             return std::any_of(
                                 step.commands.begin(), step.commands.end(),
                                 [](const std::string &command)
                                 {
                                     return command.find("bash -e") != std::string::npos ||
                                            command.find("exit") != std::string::npos;
                                 });
                         }),
            "the while-read loop neither starts a new shell nor exits");

    alfs::core::PackageNode base;
    base.node_id = "mlfs:base";
    base.xml_id = "base";
    base.book = alfs::core::BookSource::MLFS;
    base.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
    alfs::core::DistroConfig config;
    config.profile = "glfs";
    config.selected_packages = {"glfs:consumer"};
    const alfs::parser::DependencyResolver resolver;
    auto resolver_nodes = glfs_nodes;
    resolver_nodes.push_back(base);
    const auto plan = resolver.resolve(resolver_nodes, config);
    require(plan.execution_order.size() == 3,
            "the plan schedules the base, the manual section and the consumer");
    require(plan.execution_order[1] == "glfs:manual-env",
            "a dependency on a manual sub-section schedules it");
    require(plan.execution_order[2] == "glfs:consumer", "the consumer is built last");
    config.selected_packages = {"glfs:xorg-evdev-driver"};
    const auto driver_plan = resolver.resolve(resolver_nodes, config);
    require(std::ranges::find(driver_plan.execution_order, "glfs:libevdev") !=
                driver_plan.execution_order.end(),
            "the selected driver brings its required group member");
    require(std::ranges::find(driver_plan.execution_order, "glfs:xorg-evdev-driver") !=
                driver_plan.execution_order.end(),
            "the selected driver is scheduled");
    require(std::ranges::find(driver_plan.execution_order, "glfs:xorg-input-drivers") ==
                driver_plan.execution_order.end(),
            "the driver group page itself is not scheduled");

    const auto mlfs_material_root = temp_root / "mlfs-materials";
    for (const std::string_view chapter : {"chapter03", "chapter05", "chapter06", "chapter08"})
        fs::create_directories(mlfs_material_root / chapter);
    {
        std::ofstream packages(mlfs_material_root / "chapter03" / "packages.xml");
        packages << R"(<sect1><variablelist>
  <varlistentry><term>GCC (16.2.0):</term><listitem>
    <para>Home page: <ulink url="https://gcc.gnu.org"/></para>
    <para>Download: <ulink url="https://downloads.test/gcc-16.2.0.tar.xz"/></para>
    <para>MD5 sum: 11111111111111111111111111111111</para>
  </listitem></varlistentry>
  <varlistentry><term>MPFR (4.2.2):</term><listitem>
    <para>Home page: <ulink url="https://www.mpfr.org"/></para>
    <para>Download: <ulink url="https://downloads.test/mpfr-4.2.2.tar.xz"/></para>
    <para>MD5 sum: 66666666666666666666666666666666</para>
  </listitem></varlistentry>
  <varlistentry><term>GMP (6.3.0):</term><listitem>
    <para>Home page: <ulink url="https://gmplib.org"/></para>
    <para>Download: <ulink url="https://downloads.test/gmp-6.3.0.tar.xz"/></para>
    <para>MD5 sum: 77777777777777777777777777777777</para>
  </listitem></varlistentry>
  <varlistentry><term>MPC (1.4.0):</term><listitem>
    <para>Home page: <ulink url="https://www.multiprecision.org/mpc/"/></para>
    <para>Download: <ulink url="https://downloads.test/mpc-1.4.0.tar.gz"/></para>
    <para>MD5 sum: 88888888888888888888888888888888</para>
  </listitem></varlistentry>
  <varlistentry><term>Elfutils (0.197):</term><listitem>
    <para>Home page: <ulink url="https://sourceware.org/elfutils"/></para>
    <para>Download: <ulink url="https://downloads.test/elfutils-0.197.tar.xz"/></para>
    <para>MD5 sum: 22222222222222222222222222222222</para>
  </listitem></varlistentry>
  <varlistentry><term>Xz Utils (5.8.4):</term><listitem>
    <para>Home page: <ulink url="https://tukaani.org/xz/"/></para>
    <para>Download: <ulink url="https://downloads.test/xz-5.8.4.tar.xz"/></para>
    <para>MD5 sum: 33333333333333333333333333333333</para>
  </listitem></varlistentry>
  <varlistentry><term>Patch (2.8.1):</term><listitem>
    <para>Home page: <ulink url="https://savannah.gnu.org/projects/patch"/></para>
    <para>Download: <ulink url="https://downloads.test/patch-2.8.1.tar.xz"/></para>
    <para>MD5 sum: 44444444444444444444444444444444</para>
  </listitem></varlistentry>
  <varlistentry><term>Meson (1.0.0):</term><listitem>
    <para>Home page: <ulink url="https://mesonbuild.com/archive.tar.xz"/></para>
    <para>Download: <ulink url="https://downloads.test/meson-1.0.0.tar.gz"/></para>
    <para>MD5 sum: 55555555555555555555555555555555</para>
  </listitem></varlistentry>
  <varlistentry><term>Linux (7.3.4):</term><listitem>
    <para>Home page: <ulink url="https://kernel.org"/></para>
    <para>Download: <ulink url="https://downloads.test/linux-7.3.4.tar.xz"/></para>
    <para>MD5 sum: 793753003d61c5f9b9cbfd9582d90fc6</para>
    <note><para>Example URLs:
      <itemizedlist>
        <listitem><para><ulink url="https://downloads.test/linux-7.3.tar.xz"/></para></listitem>
        <listitem><para><ulink url="https://downloads.test/patch-7.3.4.xz"/></para></listitem>
      </itemizedlist>
      are for illustration only.
    </para></note>
  </listitem></varlistentry>
</variablelist></sect1>)";
    }

    const auto write_mlfs_package = [&](const std::string &chapter, const std::string &filename,
                                        const std::string &id, const std::string &title)
    {
        std::ofstream package(mlfs_material_root / chapter / filename);
        package << "<sect1 id=\"" << id << "\"><title>" << title
                << R"(</title><sect2 role="package"/><sect2 role="installation">)"
                << "<screen><userinput>true</userinput></screen>"
                << "</sect2></sect1>";
    };
    write_mlfs_package("chapter05", "libstdcpp.xml", "ch-tools-libstdcpp",
                       "Libstdc++ from GCC-16.2.0");
    {
        std::ofstream gcc_pass1(mlfs_material_root / "chapter05" / "gcc-pass1.xml");
        gcc_pass1 << R"(<sect1 id="ch-tools-gcc-pass1">
  <title>GCC-16.2.0 - Pass 1</title>
  <sect2 role="package"/>
  <sect2 role="installation">
    <screen><userinput>tar -xf ../mpfr-4.2.2.tar.xz
tar -xf ../gmp-6.3.0.tar.xz
tar -xf ../mpc-1.4.0.tar.gz</userinput></screen>
  </sect2>
</sect1>)";
    }
    write_mlfs_package("chapter06", "xz-tools.xml", "ch-tools-xz", "Xz-5.8.4");
    write_mlfs_package("chapter06", "patch-tools.xml", "ch-tools-patch", "Patch-2.8.1");
    write_mlfs_package("chapter08", "libelf.xml", "ch-system-libelf", "Libelf from Elfutils-0.197");
    write_mlfs_package("chapter08", "xz-system.xml", "ch-system-xz", "Xz-5.8.4");
    write_mlfs_package("chapter08", "patch-system.xml", "ch-system-patch", "Patch-2.8.1");
    write_mlfs_package("chapter08", "meson.xml", "ch-system-meson", "Meson-1.0.0");
    write_mlfs_package("chapter08", "kernel.xml", "ch-bootable-kernel", "Linux-7.3.4");
    {
        std::ofstream groff(mlfs_material_root / "chapter08" / "groff.xml");
        groff << R"(<sect1 id="ch-system-groff"><title>Groff-1.0</title>
  <sect2 role="package"/>
  <sect2 role="installation">
    <screen><userinput>PAGE=<replaceable>&lt;paper_size&gt;</replaceable> ./configure --prefix=/usr</userinput></screen>
  </sect2>
</sect1>)";
        std::ofstream xorg_env(mlfs_material_root / "chapter08" / "xorg-env.xml");
        xorg_env << R"(<sect1 id="xorg-env"><title>Xorg environment</title>
  <sect2 role="package"/>
  <sect2 role="installation">
    <screen><userinput>export XORG_PREFIX="&lt;PREFIX&gt;"</userinput></screen>
  </sect2>
</sect1>)";
    }

    const auto mlfs_material_nodes =
        ([&]()
         {
             auto loader = alfs::parser::make_book_loader(
                 alfs::core::BookSource::MLFS, "systemd", "letter");
             return loader->load_book_directory(mlfs_material_root);
         })();
    const auto find_mlfs_node = [&](const std::string &id)
    {
        return std::ranges::find_if(mlfs_material_nodes,
                                    [&](const auto &node) { return node.node_id == id; });
    };
    const auto libstdcpp = find_mlfs_node("mlfs:ch-tools-libstdcpp");
    require(libstdcpp != mlfs_material_nodes.end() &&
                std::any_of(libstdcpp->artifacts.begin(), libstdcpp->artifacts.end(),
                            [](const auto &artifact)
                            { return artifact.filename == "gcc-16.2.0.tar.xz"; }),
            "Libstdc++ should inherit the GCC source artifact");
    const auto gcc_pass1 = find_mlfs_node("mlfs:ch-tools-gcc-pass1");
    require(gcc_pass1 != mlfs_material_nodes.end() && gcc_pass1->artifacts.size() == 4,
            "GCC pass 1 should receive its primary archive and referenced dependencies");
    const auto has_gcc_pass1_artifact =
        [&](const std::string &filename, const std::string &checksum)
    {
        return std::any_of(gcc_pass1->artifacts.begin(), gcc_pass1->artifacts.end(),
                           [&](const auto &artifact)
                           {
                               return artifact.filename == filename &&
                                      artifact.checksum == checksum && artifact.hash_algo == "md5";
                           });
    };
    require(gcc_pass1->artifacts.front().filename == "gcc-16.2.0.tar.xz" &&
                has_gcc_pass1_artifact("gcc-16.2.0.tar.xz", "11111111111111111111111111111111") &&
                has_gcc_pass1_artifact("mpfr-4.2.2.tar.xz", "66666666666666666666666666666666") &&
                has_gcc_pass1_artifact("gmp-6.3.0.tar.xz", "77777777777777777777777777777777") &&
                has_gcc_pass1_artifact("mpc-1.4.0.tar.gz", "88888888888888888888888888888888"),
            "GCC pass 1 must retain the GCC archive first and attach referenced "
            "MPFR, GMP, and MPC archives with their MD5 checksums");
    const auto libelf = find_mlfs_node("mlfs:ch-system-libelf");
    require(libelf != mlfs_material_nodes.end() &&
                std::any_of(libelf->artifacts.begin(), libelf->artifacts.end(),
                            [](const auto &artifact)
                            { return artifact.filename == "elfutils-0.197.tar.xz"; }),
            "Libelf should inherit the Elfutils source artifact");
    for (const char *xz_id : {"mlfs:ch-tools-xz", "mlfs:ch-system-xz"})
    {
        const auto xz_node = find_mlfs_node(xz_id);
        require(xz_node != mlfs_material_nodes.end() &&
                    std::any_of(xz_node->artifacts.begin(), xz_node->artifacts.end(),
                                [](const auto &artifact)
                                { return artifact.filename == "xz-5.8.4.tar.xz"; }),
                "Both Xz nodes should match the Xz Utils source artifact");
    }
    for (const char *patch_id : {"mlfs:ch-tools-patch", "mlfs:ch-system-patch"})
    {
        const auto patch_node = find_mlfs_node(patch_id);
        require(patch_node != mlfs_material_nodes.end() &&
                    std::any_of(patch_node->artifacts.begin(), patch_node->artifacts.end(),
                                [](const auto &artifact)
                                {
                                    return artifact.filename == "patch-2.8.1.tar.xz" &&
                                           !artifact.is_patch;
                                }),
                "Patch package tarballs must not be marked as patches");
    }
    const auto meson = find_mlfs_node("mlfs:ch-system-meson");
    require(meson != mlfs_material_nodes.end() && meson->artifacts.size() == 1 &&
                meson->artifacts.front().url == "https://downloads.test/meson-1.0.0.tar.gz",
            "Meson homepage links must be filtered while retaining the download link");
    const auto kernel = find_mlfs_node("mlfs:ch-bootable-kernel");
    require(kernel != mlfs_material_nodes.end() && kernel->artifacts.size() == 1 &&
                kernel->artifacts.front().filename == "linux-7.3.4.tar.xz" &&
                kernel->artifacts.front().checksum == "793753003d61c5f9b9cbfd9582d90fc6",
            "Links inside <note> admonitions must not be added to package artifacts");
    const auto groff = find_mlfs_node("mlfs:ch-system-groff");
    require(groff != mlfs_material_nodes.end() && !groff->steps.empty() &&
                groff->steps.front().commands.front() == "PAGE=letter ./configure --prefix=/usr",
            "Groff paper-size placeholders should use the configured paper size");
    const auto xorg_env = find_mlfs_node("mlfs:xorg-env");
    require(xorg_env != mlfs_material_nodes.end() &&
                xorg_env->steps.front().commands.front().find("export XORG_PREFIX=\"/usr\"") !=
                    std::string::npos &&
                xorg_env->steps.front().commands.front().find("<PREFIX>") == std::string::npos,
            "BookLoader should expand the standard prefix placeholder");

    const auto admonition_pkg = glfs_loader->parse_package_xml(R"(<sect1 id="admonition-pkg">
  <title>Admonition Package</title>
  <sect2 role="package">
    <itemizedlist>
      <listitem><para>Download (HTTP): <ulink url="https://downloads.test/real-1.0.tar.xz"/></para></listitem>
      <listitem><para>Download MD5 sum: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa</para></listitem>
    </itemizedlist>
    <note>
      <itemizedlist>
        <listitem><para>Download (HTTP): <ulink url="https://downloads.test/example-1.0.tar.xz"/></para></listitem>
        <listitem><para>Download MD5 sum: bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb</para></listitem>
      </itemizedlist>
    </note>
    <bridgehead renderas="sect3">Dependencies</bridgehead>
    <para><xref linkend="real-dep"/></para>
    <para><xref role="nodep" linkend="documented-dependency"/></para>
    <note><para>Do not pull <xref linkend="note-dep"/> from an admonition.</para></note>
  </sect2>
  <sect2 role="installation"><screen><userinput>true</userinput></screen></sect2>
</sect1>)");
    require(admonition_pkg.has_value() && admonition_pkg->artifacts.size() == 1 &&
                admonition_pkg->artifacts.front().filename == "real-1.0.tar.xz" &&
                admonition_pkg->artifacts.front().checksum == "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" &&
                std::none_of(admonition_pkg->artifacts.begin(), admonition_pkg->artifacts.end(),
                             [](const auto &artifact)
                             { return artifact.filename.empty() && artifact.url.empty(); }),
            "MD5 checksums should attach to downloads without leaving empty artifacts");
    require(admonition_pkg->dependency_sections == std::vector<std::string>{"real-dep"},
            "extract_dependency_section_links must ignore xrefs inside admonitions");

    const auto dependency_patterns =
        glfs_loader->parse_package_xml(R"(<sect1 id="dependency-patterns">
  <title>Dependency Pattern Coverage</title>
  <sect2 role="package">
    <para role="required">
      <xref linkend="fuse3"/>, <xref linkend="gdk-pixbuf"/>,
      <xref linkend="json-glib"/>, <xref linkend="pipewire"/>, and
      <xref role="runtime" linkend="dbus"/>.
      <xref role="nodep" linkend="documented-only-required"/>
    </para>
    <para role="required">A backend is useful at runtime, such as
      <xref linkend="xdg-desktop-portal-wlr"/>,
      <xref linkend="xdg-desktop-portal-gnome"/>, or
      <xref role="nodep" linkend="xdg-desktop-portal-lxqt"/>.
    </para>
    <para role="required"><xref linkend="required-primary"/> and
      <xref role="nodep" linkend="required-nodep"/>.
    </para>
    <para role="recommended">
      <itemizedlist>
        <listitem><para><xref linkend="mesa-choice-a"/> or
          <xref linkend="mesa-choice-b"/></para></listitem>
        <listitem><para><xref linkend="wlroots-item"/></para></listitem>
        <listitem><para><xref linkend="lxqt-item-a"/>, and
          <xref linkend="lxqt-item-b"/></para></listitem>
      </itemizedlist>
    </para>
    <para role="recommended"><xref linkend="revision-primary"/>
      <phrase revision="sysv">or <xref linkend="inactive-revision-choice"/></phrase>
      and <xref linkend="revision-follow-up"/>.
    </para>
    <para role="recommended"><xref linkend="dep-a"/>,
      <xref linkend="dep-b"/>, and <xref linkend="dep-c"/>.
    </para>
    <para role="recommended"><xref linkend="recommended-primary"/> and
      <xref role="nodep" linkend="recommended-nodep"/>.
    </para>
    <para role="recommended"><xref linkend="aside-first"/> (needed for
      http, https, ftp or ftps) and <xref linkend="aside-second"/>
    </para>
    <para role="recommended"><xref linkend="paren-choice-a"/> (or
      <xref linkend="paren-choice-b"/>)
    </para>
    <para role="optional">Either <xref linkend="alsa-lib"/> or
      <xref linkend="pulseaudio"/> (or both).</para>
    <para role="optional">At least one of <xref linkend="alternative-a"/>,
      <xref linkend="alternative-b"/>, or <xref linkend="alternative-c"/>.
    </para>
    <para role="optional"><xref role="nodep" linkend="documented-alternative"/>
      and/or <xref linkend="and-or-fallback"/>.
    </para>
    <para role="optional"><xref role="nodep" linkend="nodep-alternative"/> or
      <xref linkend="nodep-alternative-fallback"/>.
    </para>
    <para role="optional"><xref linkend="always-optional"/>; for example
      <xref linkend="libreoffice"/>.</para>
    <para role="optional">A display manager, e.g. <xref linkend="sddm"/>.</para>
    <para><xref linkend="unclassified-dependency"/></para>
    <para role="required" revision="sysv">
      <xref linkend="inactive-required-dependency"/>
    </para>
    <note><para role="required"><xref linkend="note-dependency"/></para></note>
  </sect2>
  <sect2 role="installation">
    <para role="required"><xref linkend="installation-dependency"/></para>
  </sect2>
</sect1>)");
    require(dependency_patterns.has_value(), "The dependency-pattern XML fixture should parse");
    require(dependency_patterns->dependencies.required ==
                std::vector<std::string>{"fuse3", "gdk-pixbuf", "json-glib", "pipewire",
                                         "required-primary"},
            "Required dependencies should omit nodep, runtime, examples, admonitions, "
            "inactive revisions, and non-overview paragraphs");
    require(dependency_patterns->dependencies.runtime_required == std::vector<std::string>{"dbus"},
            "role=\"runtime\" links should be recorded as post-install dependencies");
    require(dependency_patterns->dependencies.recommended ==
                std::vector<std::string>{"mesa-choice-a", "wlroots-item", "lxqt-item-a",
                                         "lxqt-item-b", "revision-primary", "revision-follow-up",
                                         "dep-a", "dep-b", "dep-c", "recommended-primary",
                                         "aside-first", "aside-second", "paren-choice-a"},
            "Nested list items should be independent, conjunctive links retained, and an "
            "\"or\" inside a closed parenthetical aside should not make links alternatives");
    require(dependency_patterns->dependencies.optional ==
                std::vector<std::string>{"alsa-lib", "alternative-a", "and-or-fallback",
                                         "nodep-alternative-fallback", "always-optional"},
            "Only the first alternative should be selected and illustrative links ignored");

    const auto multilib_installation =
        glfs_loader->parse_package_xml(R"(<sect1 id="multilib-installation">
  <title>Glibc</title>
  <sect2 role="package">
    <screen><userinput>echo package-section</userinput></screen>
  </sect2>
  <sect2 role="installation">
    <title>Building Glibc - 64-bit</title>
    <screen><userinput>echo 64-bit</userinput></screen>
  </sect2>
  <sect2>
    <title>Building Glibc - 32-bit</title>
    <screen><userinput>echo 32-bit</userinput></screen>
  </sect2>
  <sect2 role="">
    <title>Building Glibc - empty role</title>
    <screen><userinput>echo empty-role</userinput></screen>
  </sect2>
  <sect2 role="content">
    <title>Contents</title>
    <screen><userinput>echo content-section</userinput></screen>
  </sect2>
  <sect2 role="configuration">
    <title>Configuration</title>
    <screen><userinput>echo configuration-section</userinput></screen>
  </sect2>
</sect1>)");
    require(
        multilib_installation.has_value() && multilib_installation->steps.size() == 4 &&
            multilib_installation->steps[0].commands == std::vector<std::string>{"echo 64-bit"} &&
            multilib_installation->steps[1].commands == std::vector<std::string>{"echo 32-bit"} &&
            multilib_installation->steps[2].commands ==
                std::vector<std::string>{"echo empty-role"} &&
            multilib_installation->steps[3].commands ==
                std::vector<std::string>{"echo configuration-section"} &&
            multilib_installation->steps[3].allow_failure,
        "Installation sections must preserve order, exclude package and content sections, "
        "and end with the failure-tolerant configuration section");

    // LFS/MLFS package pages run their configuration sections in book order
    // (glibc creates /etc/ld.so.conf.d before the 32-bit section uses it),
    // except placeholder commands that need the user's choice.
    const std::string base_configuration = R"(<sect1 id="base-configuration">
  <title>Glibc</title>
  <sect2 role="package"><para>Package</para></sect2>
  <sect2 role="installation">
    <screen><userinput>make install</userinput></screen>
  </sect2>
  <sect2 role="configuration">
    <screen><userinput>mkdir -pv /etc/ld.so.conf.d</userinput></screen>
    <screen role="nodump"><userinput>tzselect</userinput></screen>
    <screen><userinput>ln -sfv /usr/share/zoneinfo/<replaceable>&lt;xxx&gt;</replaceable> /etc/localtime</userinput></screen>
  </sect2>
  <sect2>
    <screen><userinput>echo "/usr/lib32" &gt; /etc/ld.so.conf.d/lib32.conf</userinput></screen>
  </sect2>
</sect1>)";
    for (const auto book : {alfs::core::BookSource::LFS, alfs::core::BookSource::MLFS})
    {
        const auto configured =
            alfs::parser::make_book_loader(book)->parse_package_xml(base_configuration);
        require(configured.has_value() && configured->steps.size() == 3 &&
                    configured->steps[0].commands == std::vector<std::string>{"make install"} &&
                    configured->steps[1].commands ==
                        std::vector<std::string>{"mkdir -pv /etc/ld.so.conf.d"} &&
                    configured->steps[2].commands ==
                        std::vector<std::string>{
                            "echo \"/usr/lib32\" > /etc/ld.so.conf.d/lib32.conf"} &&
                    !configured->steps[1].allow_failure && configured->manual_placeholders.empty(),
                "Base-book configuration sections must run strictly in order without placeholder "
                "or nodump commands, and the runner-filled <xxx> needs no warning");
    }
    const auto blfs_configuration = blfs_loader->parse_package_xml(base_configuration);
    require(blfs_configuration.has_value() && blfs_configuration->steps.size() == 3 &&
                blfs_configuration->steps[1].allow_failure &&
                blfs_configuration->manual_placeholders == std::vector<std::string>{"<xxx>"},
            "BLFS configuration sections run failure-tolerant and report placeholders");

    // Companion-book markup jhalfs honours: screen-level test/doc/nodump
    // remaps, the Qt prefix section, SLFS's role="config", and the filters
    // for commands meant for a running system, a user's home, or the
    // shared boot-script tarball.
    const std::string companion_markup = R"(<sect1 id="companion-markup">
  <title>Markup</title>
  <sect2 role="package"><para>Package</para></sect2>
  <sect2 role="qt6-prefix">
    <screen><userinput>export QT6PREFIX=/opt/qt6</userinput></screen>
  </sect2>
  <sect2 role="installation">
    <screen><userinput>make</userinput></screen>
    <screen remap="test"><userinput>make check</userinput></screen>
    <screen role="test"><userinput>ninja test</userinput></screen>
    <screen remap="doc"><userinput>doxygen</userinput></screen>
    <screen remap="nodump"><userinput>echo reader-only</userinput></screen>
    <screen><userinput remap="nodump">echo reader-only-too</userinput></screen>
    <screen role="root"><userinput>usermod -a -G lpadmin <replaceable>&lt;username&gt;</replaceable></userinput></screen>
    <screen role="root"><userinput>make install</userinput></screen>
  </sect2>
  <sect2 role="config">
    <screen role="root"><userinput>cat &gt; /etc/pam.d/demo &lt;&lt; "EOF"
auth required pam_unix.so
# keep ~/notes and $HOME out of the check
EOF</userinput></screen>
    <screen role="root"><userinput>systemctl enable demo</userinput></screen>
    <screen role="root"><userinput>systemctl start demo</userinput></screen>
    <screen role="root"><userinput>/etc/rc.d/init.d/demo start</userinput></screen>
    <screen><userinput>echo demo &gt; ~/.xinitrc</userinput></screen>
    <screen role="root"><userinput>/usr/sbin/demod &amp;</userinput></screen>
    <screen role="root"><userinput>su - postgres -c '/usr/bin/createdb test'</userinput></screen>
    <screen role="root"><userinput>make install-demo</userinput></screen>
    <screen role="root"><userinput>echo <replaceable>eth0</replaceable> &gt; /etc/demo.iface</userinput></screen>
  </sect2>
</sect1>)";
    const auto commands_of = [](const alfs::core::PackageNode &package)
    {
        std::vector<std::string> commands;
        for (const auto &step : package.steps)
            commands.insert(commands.end(), step.commands.begin(), step.commands.end());
        return commands;
    };
    const auto slfs_loader = alfs::parser::make_book_loader(alfs::core::BookSource::SLFS);
    const auto companion = slfs_loader->parse_package_xml(companion_markup);
    require(companion.has_value(), "Companion markup page must parse");
    // The heredoc command is one literal split over two lines, not a missing comma.
    // NOLINTBEGIN(bugprone-suspicious-missing-comma)
    require(commands_of(*companion) ==
                std::vector<std::string>{
                    "export QT6PREFIX=/opt/qt6", "make", "make check", "ninja test", "make install",
                    "cat > /etc/pam.d/demo << \"EOF\"\nauth required pam_unix.so\n"
                    "# keep ~/notes and $HOME out of the check\nEOF",
                    "systemctl enable demo"},
            "Companion pages must keep the prefix, tests, and offline configuration only");
    // NOLINTEND(bugprone-suspicious-missing-comma)
    require(companion->steps[2].role == alfs::core::CommandRole::Test &&
                companion->steps[2].allow_failure &&
                companion->steps[3].role == alfs::core::CommandRole::Test,
            "Screen-level test markup must make failure-tolerant test steps");
    require(companion->manual_placeholders == std::vector<std::string>{"<username>", "<eth0>"},
            "Placeholder commands (and machine-specific configuration defaults) must be "
            "reported instead of run");

    // The BLFS shell startup files take the locale parts from the configured locale.
    const std::string i18n_page = R"(<sect1 id="i18n-page">
  <title>Profile</title>
  <screen><userinput>export LANG=<replaceable>&lt;ll&gt;</replaceable>_<replaceable>&lt;CC&gt;</replaceable>.<replaceable>&lt;charmap&gt;</replaceable><replaceable>&lt;@modifiers&gt;</replaceable></userinput></screen>
</sect1>)";
    const auto hungarian =
        alfs::parser::make_book_loader(alfs::core::BookSource::BLFS, "systemd", "A4",
                                       {.set = "full", .locale = "hu_HU.UTF-8@euro"})
            ->parse_package_xml(i18n_page);
    require(hungarian.has_value() &&
                commands_of(*hungarian) == std::vector<std::string>{"export LANG=hu_HU.UTF-8@euro"},
            "Locale placeholders must take their parts from the configured locale");
    const auto c_locale = alfs::parser::make_book_loader(alfs::core::BookSource::BLFS, "systemd",
                                                         "A4", {.set = "full", .locale = "C"})
                              ->parse_package_xml(i18n_page);
    require(c_locale.has_value() && c_locale->steps.empty() &&
                c_locale->manual_placeholders ==
                    std::vector<std::string>{"<ll>", "<CC>", "<charmap>", "<@modifiers>"},
            "Without an ll_CC.charmap locale the command must be reported instead");

    // BLFS example configurations (alternative firewall scripts) stay out.
    const auto firewall = blfs_loader->parse_package_xml(R"(<sect1 id="firewall-page">
  <title>iptables</title>
  <sect2 role="package"><para>Package</para></sect2>
  <sect2 role="installation"><screen><userinput>make install</userinput></screen></sect2>
  <sect2 role="configuration">
    <screen><userinput>echo shared &gt; /etc/demo.conf</userinput></screen>
    <sect3 id="fw-persFw-ipt"><screen><userinput>echo personal</userinput></screen></sect3>
    <sect3 id="fw-masqRouter-ipt"><screen><userinput>echo router</userinput></screen></sect3>
  </sect2>
</sect1>)");
    require(firewall.has_value() &&
                commands_of(*firewall) ==
                    std::vector<std::string>{"make install", "echo shared > /etc/demo.conf"},
            "BLFS configuration examples marked by the policy must stay out of the build");

    const auto additional_downloads =
        glfs_loader->parse_package_xml(R"(<sect1 id="additional-downloads">
  <title>Additional Downloads</title>
  <sect2 role="package">
    <itemizedlist>
      <listitem>
        <para>Download (HTTP): <ulink url="https://downloads.test/dict-one.tar.xz"/></para>
        <para>Dictionaries MD5 sum: 5cd73fe88b5832154d0410cbd36039c1</para>
      </listitem>
      <listitem>
        <para>Download (HTTP): <ulink url="https://downloads.test/dict-two.tar.xz"/></para>
        <para>Dictionaries MD5 sum: a6bd55a0f06954c60615e98069d7d3e5</para>
      </listitem>
      <listitem>
        <para>Download (HTTP): <ulink url="https://downloads.test/dict-three.tar.xz"/></para>
        <para>Dictionaries MD5 sum: 0cc1002139b60f41241ee84e06147eb4</para>
      </listitem>
      <listitem>
        <para>Download (HTTP): <ulink url="https://downloads.test/no-checksum.tar.xz"/></para>
      </listitem>
      <listitem>
        <para>Download (HTTP): <ulink url="https://downloads.test/sibling-checksum.tar.xz"/></para>
      </listitem>
      <listitem><para>Download MD5 sum: dddddddddddddddddddddddddddddddd</para></listitem>
    </itemizedlist>
  </sect2>
  <sect2 role="installation"><screen><userinput>true</userinput></screen></sect2>
</sect1>)");
    require(additional_downloads.has_value() && additional_downloads->artifacts.size() == 5,
            "Each download list item should yield one artifact.");
    const auto find_download_artifact = [&](const std::string &filename)
    {
        return std::find_if(additional_downloads->artifacts.begin(),
                            additional_downloads->artifacts.end(),
                            [&](const auto &artifact) { return artifact.filename == filename; });
    };
    const auto dict_one = find_download_artifact("dict-one.tar.xz");
    const auto dict_two = find_download_artifact("dict-two.tar.xz");
    const auto dict_three = find_download_artifact("dict-three.tar.xz");
    const auto no_checksum = find_download_artifact("no-checksum.tar.xz");
    const auto sibling_checksum = find_download_artifact("sibling-checksum.tar.xz");
    require(dict_one != additional_downloads->artifacts.end() &&
                dict_one->checksum == "5cd73fe88b5832154d0410cbd36039c1" &&
                dict_two != additional_downloads->artifacts.end() &&
                dict_two->checksum == "a6bd55a0f06954c60615e98069d7d3e5" &&
                dict_three != additional_downloads->artifacts.end() &&
                dict_three->checksum == "0cc1002139b60f41241ee84e06147eb4",
            "Checksums in separate paragraphs must attach to their own download item.");
    require(no_checksum != additional_downloads->artifacts.end() && no_checksum->checksum.empty() &&
                sibling_checksum != additional_downloads->artifacts.end() &&
                sibling_checksum->checksum == "dddddddddddddddddddddddddddddddd",
            "A download must not steal a checksum from the next download entry.");

    const auto grouped_admonition = glfs_loader->parse_package_xml(R"(<sect1 id="xorg7-admonition">
  <title>Xorg Admonition Group</title>
  <sect2 role="package">
    <warning>
      <itemizedlist><listitem><para><ulink url="https://wrong.test/mirror/"/></para></listitem></itemizedlist>
    </warning>
    <itemizedlist>
      <listitem><para><ulink url="https://right.test/lib/"/></para></listitem>
    </itemizedlist>
  </sect2>
  <sect2>
    <title>Downloading Xorg Admonition Group</title>
    <note><para>Ignore example <literal>ignored-1.0.tar.xz</literal> in notes.</para></note>
    <screen><userinput>cat &gt; pkg-list &lt;&lt; "EOF"
    <literal>
realpkg-1.0.tar.xz
    </literal>
EOF</userinput></screen>
  </sect2>
  <sect2 role="installation">
    <screen><userinput>for package in $(grep -v '^#' ../pkg-list); do build "$package"; done</userinput></screen>
  </sect2>
</sect1>)");
    require(grouped_admonition.has_value() && grouped_admonition->artifacts.size() == 1 &&
                grouped_admonition->artifacts.front().url ==
                    "https://right.test/lib/realpkg-1.0.tar.xz",
            "Grouped package parsing must ignore base URLs and filenames inside admonitions");

    // Test <prompt> heredoc conversion, <replaceable> expansion, and <screen><prompt> ignoring
    const auto prompt_pkg = blfs_loader->parse_package_xml(R"(
<sect1 id="prompt-test">
  <title>Prompt Test</title>
  <sect2 role="installation">
    <screen><userinput>kdb5_util create -s
<prompt>Enter master key:</prompt> <replaceable>&lt;password&gt;</replaceable>
<prompt>Re-enter master key:</prompt> <replaceable>&lt;password&gt;</replaceable></userinput></screen>
    <screen><userinput>export XORG_PREFIX="<replaceable>&lt;PREFIX&gt;</replaceable>" &amp;&amp; echo <replaceable>DEFAULT_VALUE</replaceable></userinput></screen>
    <screen><userinput>usermod -a -G kvm <replaceable>&lt;username&gt;</replaceable> &amp;&amp; echo <replaceable>&lt;CUSTOM_REALM&gt;</replaceable></userinput></screen>
    <screen><prompt>Common Name:</prompt></screen>
  </sect2>
</sect1>)");
    require(prompt_pkg.has_value(), "Prompt test package should parse");
    require(prompt_pkg->steps.size() == 2,
            "Documentation-only <screen><prompt> without <userinput> must be ignored");
    require(prompt_pkg->steps[0].commands.front().find("<< \"ALFS_PROMPT_EOF\"") !=
                std::string::npos,
            "<prompt> inside <userinput> must be converted to ALFS_PROMPT_EOF heredoc");
    require(prompt_pkg->steps[0].commands.front().find(
                "alfs-default\nalfs-default\nALFS_PROMPT_EOF") != std::string::npos,
            "<password> prompt responses must expand to alfs-default");
    require(prompt_pkg->steps[1].commands.front() ==
                "export XORG_PREFIX=\"/usr\" && echo DEFAULT_VALUE",
            "Known placeholders must expand and unbracketed defaults stay as written");
    require(prompt_pkg->manual_placeholders ==
                std::vector<std::string>{"<username>", "<CUSTOM_REALM>"},
            "Commands with placeholders only the user can fill in must be left out and reported");
    require(std::ranges::find(prompt_pkg->user_placeholders, "<password>") !=
                prompt_pkg->user_placeholders.end(),
            "A password placeholder is listed for the menu, but its command is kept");

    bool unexpanded_entity_rejected = false;
    try
    {
        (void)blfs_loader->parse_package_xml(R"(
<sect1 id="unexpanded-entity-test">
  <title>Unexpanded Entity Test</title>
  <sect2 role="installation">
    <screen><userinput>echo &amp;unknown-entity;</userinput></screen>
  </sect2>
</sect1>)");
    }
    catch (const std::runtime_error &error)
    {
        const std::string message = error.what();
        unexpanded_entity_rejected =
            message.find("blfs:unexpanded-entity-test") != std::string::npos &&
            message.find("&unknown-entity;") != std::string::npos;
    }
    require(unexpanded_entity_rejected, "Unexpanded XML entities in <userinput> must be rejected");

    // Predefined entities, shell "&&", "&9;", and a bare "&" are not entity references.
    const auto shell_ampersands = blfs_loader->parse_package_xml(R"(
<sect1 id="shell-ampersand-test">
  <title>Shell Ampersand Test</title>
  <sect2 role="installation">
    <screen><userinput>echo a &amp;&amp; b &amp;amp; &amp;lt;x&amp;gt; &amp;quot;&amp;apos; &amp;9; &amp; ;</userinput></screen>
  </sect2>
</sect1>)");
    require(shell_ampersands && !shell_ampersands->steps.empty(),
            "Predefined entities and shell ampersands must not be rejected");

    std::string adjacent_entity_message;
    try
    {
        (void)blfs_loader->parse_package_xml(R"(
<sect1 id="adjacent-entity-test">
  <title>Adjacent Entity Test</title>
  <sect2 role="installation">
    <screen><userinput>echo &amp;amp;&amp;bad.name-1;</userinput></screen>
  </sect2>
</sect1>)");
    }
    catch (const std::runtime_error &error)
    {
        adjacent_entity_message = error.what();
    }
    require(adjacent_entity_message.find("'&bad.name-1;'") != std::string::npos,
            "An unknown entity directly after a predefined one must be reported");

    // Test BookLoader::load_custom_packages + DependencyResolver integration
    const fs::path custom_toml = temp_root / "custom_packages.toml";
    {
        std::ofstream out(custom_toml, std::ios::trunc);
        out << R"(
[[package]]
id = "my-tool"
name = "My Custom Tool"
version = "1.0.0"
menu_path = ["Custom", "Tools"]
required = [")"
            << lfs_nodes.front().node_id << R"("]
commands = ["make install"]

[[package.artifacts]]
url = "https://example.test/my-tool-1.0.0.tar.xz"
filename = "my-tool-1.0.0.tar.xz"
hash_algo = "sha256"
checksum = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
)";
    }
    const auto custom_nodes = alfs::parser::BookLoader::load_custom_packages(custom_toml);
    require(custom_nodes.size() == 1 && custom_nodes[0].node_id == "custom:my-tool" &&
                custom_nodes[0].book == alfs::core::BookSource::Custom &&
                custom_nodes[0].artifacts.size() == 1 &&
                custom_nodes[0].menu_path == std::vector<std::string>({"Custom", "Tools"}),
            "BookLoader::load_custom_packages should parse [[package]] and [[package.artifacts]]");

    std::vector<alfs::core::PackageNode> custom_all = lfs_nodes;
    custom_all.insert(custom_all.end(), custom_nodes.begin(), custom_nodes.end());
    alfs::core::DistroConfig custom_cfg = config;
    custom_cfg.profile = "lfs";
    custom_cfg.selected_packages = {"custom:my-tool"};
    const alfs::core::BuildPlan custom_plan = resolver.resolve(custom_all, custom_cfg);
    require(std::ranges::find(custom_plan.execution_order, "custom:my-tool") !=
                custom_plan.execution_order.end(),
            "DependencyResolver should include selected custom:my-tool in execution_order");

    // Grouped pages: every supported loop style becomes one selectable unit
    // per member package with its own source artifact.
    {
        const auto units_of = [](const alfs::core::PackageNode &node)
        {
            std::vector<std::string> units;
            units.reserve(node.steps.size());
            for (const auto &step : node.steps)
                units.push_back(step.resume_unit);
            return units;
        };
        const auto member_names = [](const alfs::core::PackageNode &node)
        {
            std::vector<std::string> names;
            for (const auto &member : alfs::core::group_members(node))
                names.push_back(member.name);
            return names;
        };

        // KDE Frameworks style: wget -r into /sources, list in its own
        // section, "while read ... done < LIST" loop, commented entries.
        const auto kf6 = blfs_loader->parse_package_xml(R"XML(<sect1 id="kf6-frameworks">
  <title>Building KDE Frameworks</title>
  <sect2 role="package"><para>Frameworks</para></sect2>
  <sect2>
    <title>Downloading KDE Frameworks</title>
    <screen><userinput>url=https://download.example.org/frameworks/6.1/
wget -r -nH -nd -A '*.xz' -np $url</userinput></screen>
  </sect2>
  <sect2>
    <title>Setting Package Order</title>
    <screen><userinput>cat &gt; frameworks-6.1.md5 &lt;&lt; "EOF"
<literal>0123456789abcdef0123456789abcdef  attica-6.1.tar.xz
#fedcba9876543210fedcba9876543210  extra-cmake-modules-6.1.tar.xz
fedcba9876543210fedcba9876543210  kconfig-6.1.tar.xz</literal>
EOF</userinput></screen>
  </sect2>
  <sect2 role="installation">
    <screen><userinput>while read -r line; do
    file=$(echo $line | cut -d" " -f2)
    tar -xf $file
done &lt; frameworks-6.1.md5</userinput></screen>
  </sect2>
</sect1>)XML");
        require(kf6.has_value(), "KF6-style page should parse");
        require((member_names(*kf6) == std::vector<std::string>{"attica", "kconfig"}),
                "while-read groups should list uncommented members");
        require(kf6->artifacts.size() == 2 &&
                    kf6->artifacts[0].url ==
                        "https://download.example.org/frameworks/6.1/attica-6.1.tar.xz" &&
                    kf6->artifacts[0].checksum == "0123456789abcdef0123456789abcdef",
                "while-read members should get URL and MD5 from url= and the list");
        const auto kf6_units = units_of(*kf6);
        require(std::ranges::find(kf6_units, "package:kconfig-6.1.tar.xz") != kf6_units.end(),
                "while-read members should become resume units");
        const auto &kconfig_step =
            *std::find_if(kf6->steps.begin(), kf6->steps.end(), [](const auto &step)
                          { return step.resume_unit == "package:kconfig-6.1.tar.xz"; });
        require(
            kconfig_step.commands.front().find(
                "done <<'ALFS_GROUP_MEMBER'\nfedcba9876543210fedcba9876543210 kconfig-6.1.tar.xz\n"
                "ALFS_GROUP_MEMBER") != std::string::npos,
            "while-read loops should be fed exactly one list line");

        // Xorg Legacy style: "md5 dir/ file" list (.dat) while the loop reads
        // the derived .md5 file; GLFS page links must not become artifacts.
        const auto legacy = blfs_loader->parse_package_xml(R"XML(<sect1 id="xorg7-legacy">
  <title>Xorg Legacy</title>
  <sect2 role="package">
    <itemizedlist><listitem><para>
      <ulink url="https://www.example.org/blfs/view/x/x7font.html">Xorg Fonts</ulink>
    </para></listitem></itemizedlist>
  </sect2>
  <sect2>
    <title>Downloading Xorg Legacy</title>
    <screen><userinput>cat &gt; legacy.dat &lt;&lt; "EOF"
<literal>0123456789abcdef0123456789abcdef util/ bdftopcf-1.1.tar.xz
fedcba9876543210fedcba9876543210 font/ font-adobe-100dpi-1.0.4.tar.xz
00000000000000000000000000000000 font/ font-adobe-75dpi-1.0.4.tar.xz</literal>
EOF</userinput></screen>
    <screen><userinput>mkdir legacy &amp;&amp;
cd    legacy &amp;&amp;
grep -v '^#' ../legacy.dat | awk '{print $2$3}' | wget -i- -c \
     -B https://x.example.org/pub/ &amp;&amp;
grep -v '^#' ../legacy.dat | awk '{print $1 " " $3}' &gt; ../legacy.md5</userinput></screen>
  </sect2>
  <sect2 role="installation">
    <screen><userinput>for package in $(grep -v '^#' ../legacy.md5 | awk '{print $2}')
do
  tar -xf $package
done</userinput></screen>
  </sect2>
</sect1>)XML");
        require(legacy.has_value(), "Legacy-style page should parse");
        require((member_names(*legacy) ==
                 std::vector<std::string>{"bdftopcf", "font-adobe-100dpi", "font-adobe-75dpi"}),
                "member names must keep non-version suffixes such as 100dpi");
        require(legacy->artifacts.size() == 3 &&
                    legacy->artifacts[1].url ==
                        "https://x.example.org/pub/font/font-adobe-100dpi-1.0.4.tar.xz",
                "three-column lists should build URLs from -B, dir, and file");

        // GStreamer style: paths in the list, -B base, BLFS page links in the
        // package overview (the previous bug turned them into "sources").
        const auto gstreamer = glfs_loader->parse_package_xml(R"XML(<sect1 id="gstreamer">
  <title>GStreamer</title>
  <sect2 role="package">
    <itemizedlist>
      <listitem><para><ulink url="https://www.example.org/blfs/multimedia/gstreamer10.html">gstreamer</ulink></para></listitem>
      <listitem><para><ulink url="https://www.example.org/blfs/multimedia/gst10-libav.html">gst-libav</ulink></para></listitem>
    </itemizedlist>
  </sect2>
  <sect2>
    <title>Downloading GStreamer</title>
    <screen><userinput>cat &gt; gstreamer-1.28-list &lt;&lt; EOF
<literal>gstreamer/gstreamer-1.28.tar.xz
gst-libav/gst-libav-1.28.tar.xz</literal>
EOF</userinput></screen>
    <screen><userinput>mkdir gstreamer &amp;&amp;
cd    gstreamer &amp;&amp;
grep -v '^#' ../gstreamer-1.28-list | wget -i- -c \
    -B https://gstreamer.example.org/src/</userinput></screen>
  </sect2>
  <sect2 role="installation">
    <screen><userinput>for package in $(grep -v '^#' ../gstreamer-1.28-list)
do
  package=$(basename "$package")
  tar -xf $package
done</userinput></screen>
  </sect2>
</sect1>)XML");
        require(gstreamer.has_value(), "GStreamer-style page should parse");
        require(gstreamer->artifacts.size() == 2 &&
                    gstreamer->artifacts[0].filename == "gstreamer-1.28.tar.xz" &&
                    gstreamer->artifacts[0].url ==
                        "https://gstreamer.example.org/src/gstreamer/gstreamer-1.28.tar.xz",
                "book-page links must not become sources; list paths become artifacts");
        require((member_names(*gstreamer) == std::vector<std::string>{"gstreamer", "gst-libav"}),
                "path-style lists should give version-less member names");

        // Vulkan-SDK style: brace-expanded word loops in two phases.
        const auto vulkan = glfs_loader->parse_package_xml(R"XML(<sect1 id="vulkan-sdk">
  <title>Vulkan-SDK</title>
  <sect2 role="package"><para>SDK</para></sect2>
  <sect2>
    <title>Downloading Vulkan-SDK</title>
    <screen><userinput>cat &gt; sdk-1.4-list &lt;&lt; "EOF"
<literal>Vulkan-Headers/archive/sdk-1.4/Vulkan-Headers-sdk-1.4.tar.gz
Vulkan-Loader/archive/sdk-1.4/Vulkan-Loader-sdk-1.4.tar.gz
glslang/archive/sdk-1.4/glslang-sdk-1.4.tar.gz</literal>
EOF</userinput></screen>
    <screen><userinput>mkdir sdk-1.4 &amp;&amp;
cd    sdk-1.4 &amp;&amp;
grep -v '^#' ../sdk-1.4-list | wget -i- -c \
    -B https://github.example.org/KhronosGroup/</userinput></screen>
  </sect2>
  <sect2 role="installation">
    <screen><userinput>for package in {Vulkan-{Headers,Loader},glslang}
do
  tar -xf $package-sdk-1.4.tar.?z*
done</userinput></screen>
    <screen><userinput>for package in {Vulkan-Loader,glslang}
do
  tar -xf $package-sdk-1.4.tar.?z*
done</userinput></screen>
  </sect2>
</sect1>)XML");
        require(vulkan.has_value(), "Vulkan-style page should parse");
        require((member_names(*vulkan) ==
                 std::vector<std::string>{"Vulkan-Headers", "Vulkan-Loader", "glslang"}),
                "brace expansion should yield one member per word");
        const auto vulkan_units = units_of(*vulkan);
        require(std::count_if(vulkan_units.begin(), vulkan_units.end(), [](const std::string &unit)
                              { return unit.ends_with(":phase-2"); }) == 2,
                "the second loop should only cover its own words");
        require(vulkan->steps[2].commands.front().find("for package in 'Vulkan-Headers'\ndo") !=
                    std::string::npos,
                "word loops should be narrowed to one quoted word");
        require(alfs::core::group_members(*vulkan)[2].artifact_index >= 0,
                "word members should be linked to their archives");

        // Speex style: glob words with archives from the package overview.
        const auto speex = glfs_loader->parse_package_xml(R"XML(<sect1 id="speex">
  <title>Speex</title>
  <sect2 role="package">
    <itemizedlist>
      <listitem><para><ulink url="https://dl.example.org/speex-1.2.1.tar.gz"/></para></listitem>
      <listitem><para><ulink url="https://dl.example.org/speexdsp-1.2.1.tar.gz"/></para></listitem>
    </itemizedlist>
  </sect2>
  <sect2 role="installation">
    <screen><userinput>for package in speex-* speexdsp-*; do
  tar xf $package
done</userinput></screen>
  </sect2>
</sect1>)XML");
        require(speex.has_value(), "Speex-style page should parse");
        require((member_names(*speex) == std::vector<std::string>{"speex", "speexdsp"}),
                "glob words should become members without the wildcard");
        require(speex->steps.front().commands.front().starts_with("for package in speex-*; do"),
                "glob words must stay unquoted so the shell expands them");
        require(speex->artifacts.size() == 2, "overview archives should be kept");
    }

    // Per-package "Systemd Unit" / "Boot Script" sections are merged into
    // their package: the unit is installed at the end of the package from the
    // init-script tarball, which becomes one of the package's downloads.
    {
        const auto init_root = temp_root / "blfs-init-units";
        fs::create_directories(init_root);
        {
            std::ofstream index(init_root / "index.xml");
            index << R"(<book xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="units.xml"/>
  <xi:include href="bootscripts.xml"/>
  <xi:include href="webd.xml"/>
  <xi:include href="gitd.xml"/>
</book>)";
            std::ofstream units(init_root / "units.xml");
            units
                << R"(<sect1 id="systemd-units" revision="systemd"><title>BLFS Systemd Units</title>
  <itemizedlist><listitem><para>Download:
    <ulink url="https://www.linuxfromscratch.org/blfs/downloads/systemd/blfs-systemd-units-20260101.tar.xz"/>
  </para></listitem></itemizedlist>
  <para>Run <command>make install-unit</command> inside the package.</para>
</sect1>)";
            std::ofstream bootscripts(init_root / "bootscripts.xml");
            bootscripts
                << R"(<sect1 id="bootscripts" revision="sysv"><title>BLFS Boot Scripts</title>
  <itemizedlist><listitem><para>Download:
    <ulink url="https://anduin.linuxfromscratch.org/BLFS/blfs-bootscripts/blfs-bootscripts-20260202.tar.xz"/>
  </para></listitem></itemizedlist>
</sect1>)";
            std::ofstream webd(init_root / "webd.xml");
            webd << R"(<sect1 id="webd"><title>webd-1.0</title>
  <sect2 role="package">
    <itemizedlist><listitem><para><ulink url="https://example.org/webd-1.0.tar.xz"/></para></listitem></itemizedlist>
  </sect2>
  <sect2 role="installation">
    <screen><userinput>make</userinput></screen>
    <screen role="root"><userinput>make install</userinput></screen>
  </sect2>
  <sect2 role="configuration">
    <title>Configuring webd</title>
    <sect3 id="webd-init">
      <title><phrase revision="sysv">Boot Script</phrase><phrase revision="systemd">Systemd Unit</phrase></title>
      <para>Install the unit from the
        <xref linkend="bootscripts" revision="sysv"/>
        <xref linkend="systemd-units" revision="systemd"/> package:</para>
      <screen role="root"><userinput>make install-webd</userinput></screen>
      <screen revision="systemd" role="root"><userinput>systemctl enable webd</userinput></screen>
      <screen revision="systemd" role="root"><userinput>systemctl start webd</userinput></screen>
      <screen revision="sysv" role="root"><userinput>/etc/rc.d/init.d/webd start</userinput></screen>
    </sect3>
  </sect2>
</sect1>)";
            std::ofstream gitd(init_root / "gitd.xml");
            gitd << R"(<sect1 id="gitd-init"><title>Running a git daemon</title>
  <sect2 role="installation">
    <screen role="root"><userinput>make install-git-daemon</userinput></screen>
    <screen role="root"><userinput>systemctl start git-daemon</userinput></screen>
    <screen role="root"><userinput>touch /srv/git/export-ok</userinput></screen>
  </sect2>
</sect1>)";
        }
        for (const std::string init : {"systemd", "sysv"})
        {
            auto loader = alfs::parser::make_book_loader(alfs::core::BookSource::BLFS, init);
            const auto nodes = loader->load_book_directory(init_root);
            const auto find_node = [&](const std::string &id) -> const alfs::core::PackageNode *
            {
                const auto node = std::ranges::find_if(nodes, [&](const auto &candidate)
                                                       { return candidate.node_id == id; });
                return node == nodes.end() ? nullptr : &*node;
            };
            const std::string tarball = init == "systemd" ? "blfs-systemd-units-20260101.tar.xz"
                                                          : "blfs-bootscripts-20260202.tar.xz";
            const auto *webd = find_node("blfs:webd");
            require(webd != nullptr && webd->buildable, "webd should be buildable");
            const auto *unit_entry = find_node("blfs:webd-init");
            require(unit_entry == nullptr || (!unit_entry->buildable && !unit_entry->auto_schedule),
                    "the init section must not stay a separate buildable entry");
            require(std::ranges::any_of(webd->artifacts, [&](const auto &artifact)
                                        { return artifact.filename == tarball; }),
                    "the init-script tarball must be downloaded with the package");
            const auto install_unit = std::ranges::find_if(
                webd->steps, [](const auto &step)
                { return step.commands.front().find("make install-webd") != std::string::npos; });
            require(install_unit != webd->steps.end(), "the unit install step should be merged");
            require(install_unit->role == alfs::core::CommandRole::PostInstall,
                    "the unit is installed after the package itself");
            require(install_unit->commands.front().find("tar -xf '/sources/" + tarball + "'") !=
                        std::string::npos,
                    "make install-<unit> must run inside the extracted init-script tree");
            require(std::distance(webd->steps.begin(), install_unit) >= 2,
                    "the unit is installed at the end of the package");
            bool has_enable = false;
            for (const auto &step : webd->steps)
            {
                for (const auto &command : step.commands)
                {
                    require(command.find(" start") == std::string::npos,
                            "starting a service inside the build sandbox must be dropped");
                    if (command == "systemctl enable webd")
                    {
                        has_enable = true;
                        require(step.allow_failure, "enabling a unit must never fail the package");
                    }
                }
            }
            require(has_enable == (init == "systemd"), "systemctl enable only for systemd");

            const auto *gitd = find_node("blfs:gitd-init");
            require(gitd != nullptr && gitd->buildable, "source-less config page stays buildable");
            require(gitd->artifacts.size() == 1 && gitd->artifacts.front().filename == tarball,
                    "source-less pages also download the init-script tarball");
            require(gitd->steps.size() == 2 &&
                        gitd->steps.front().commands.front().find("make install-git-daemon") !=
                            std::string::npos &&
                        gitd->steps.front().commands.front().find(tarball) != std::string::npos,
                    "bare make install-<unit> uses the init-script tarball");
        }
    }

    // locale_set: "minimal" swaps glibc's full locale install for the book's test list.
    {
        const std::string glibc_page = R"(<sect1 id="ch-system-glibc"><title>Glibc</title>
  <sect2 role="package"/>
  <sect2 role="installation">
<screen><userinput>make</userinput></screen>
<screen role="nodump"><userinput remap="locale-test">localedef -i C -f UTF-8 C.UTF-8
localedef -i en_US -f UTF-8 en_US.UTF-8</userinput></screen>
<screen><userinput remap="locale-full">make localedata/install-locales</userinput></screen>
  </sect2>
</sect1>)";
        const auto all_commands = [](const alfs::core::PackageNode &node)
        {
            std::string text;
            for (const auto &step : node.steps)
                for (const auto &command : step.commands)
                    text += command + "\n";
            return text;
        };
        const auto full = alfs::parser::make_book_loader(alfs::core::BookSource::LFS)
                              ->parse_package_xml(glibc_page);
        require(full.has_value(), "the glibc page parses");
        const std::string full_commands = all_commands(*full);
        require(full_commands.find("make localedata/install-locales") != std::string::npos,
                "the full locale set installs every locale");
        require(full_commands.find("localedef") == std::string::npos,
                "the full locale set skips the test list");
        for (const auto &[locale, expected] :
             {std::pair<std::string, std::string>{"hu_HU.UTF-8",
                                                  "localedef -i hu_HU -f UTF-8 hu_HU.UTF-8"},
              {"de_DE.utf8@euro", "localedef -i de_DE@euro -f UTF-8 de_DE.utf8@euro"},
              {"en_US.UTF-8", ""},
              {"C", ""},
              {"bad;locale.UTF-8", ""}})
        {
            const auto minimal =
                alfs::parser::make_book_loader(alfs::core::BookSource::LFS, "systemd", "A4",
                                               {.set = "minimal", .locale = locale})
                    ->parse_package_xml(glibc_page);
            require(minimal.has_value(), "the glibc page parses with the minimal locale set");
            const std::string commands = all_commands(*minimal);
            require(commands.find("install-locales") == std::string::npos,
                    "the minimal locale set skips the full locale install");
            require(commands.find("localedef -i en_US -f UTF-8 en_US.UTF-8") != std::string::npos,
                    "the minimal locale set keeps the book's test list");
            if (expected.empty())
                require(std::count(commands.begin(), commands.end(), '\n') == 3,
                        "a locale already in the test list, or an invalid one, adds no command");
            else
                require(commands.find(expected) != std::string::npos,
                        "the minimal locale set adds the configured locale");
        }
    }
    alfs::test::TempDir::remove_tree(temp_root);
}

} // namespace

/// @brief Verifies XML book traversal order and missing include diagnostics.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("book_traversal", test_book_traversal);
    cases.run("configured_placeholders", test_configured_placeholders);
    return cases.finish();
}
