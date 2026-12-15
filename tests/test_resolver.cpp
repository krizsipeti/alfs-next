#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/parser/DependencyResolver.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

/// @brief Verifies package dependency resolution and cycle-breaking behavior.
///
/// @return Zero when all resolver checks pass.
/// @throws None.
int main()
{
    using namespace alfs::core;
    using namespace alfs::parser;

    std::string sample_xml = R"(
<sect1 id="gamescope" xreflabel="gamescope-3.15.1">
  <title>gamescope-3.15.1</title>
  <sect2 role="package">
    <title>Introduction to gamescope</title>
    <bridgehead renderas="sect3">gamescope Dependencies</bridgehead>
    <bridgehead renderas="sect4">Required</bridgehead>
    <para role="required">
      <xref linkend="mesa"/>
    </para>
  </sect2>
  <sect2 role="installation">
    <title>Installation of gamescope</title>
    <screen><userinput>meson setup build
ninja install</userinput></screen>
  </sect2>
</sect1>
)";

    auto glfs_loader = make_book_loader(BookSource::GLFS, "systemd");
    auto glfs_node = glfs_loader->parse_package_xml(sample_xml);
    if (!glfs_node.has_value())
    {
        std::cerr << "Failed to parse sample XML!\n";
        return 1;
    }

    assert(glfs_node->node_id == "glfs:gamescope");
    assert(glfs_node->dependencies.required.size() == 1);
    assert(glfs_node->dependencies.required[0] == "mesa");

    auto mlfs_loader = make_book_loader(BookSource::MLFS, "systemd");
    auto mlfs_node = mlfs_loader->parse_package_xml(sample_xml);
    assert(mlfs_node.has_value());
    assert(mlfs_node->node_id == "mlfs:gamescope");
    const nlohmann::json mlfs_json = *mlfs_node;
    assert(mlfs_json["book"] == "mlfs");
    assert(mlfs_json.get<PackageNode>().book == BookSource::MLFS);

    auto slfs_sample_xml = sample_xml;
    const std::string xref = "<xref linkend=\"mesa\"/>";
    const std::string ulink = "<ulink url=\"https://example.com/general/mesa.html\">Mesa</ulink>";
    slfs_sample_xml.replace(slfs_sample_xml.find(xref), xref.size(), ulink);
    auto slfs_loader = make_book_loader(BookSource::SLFS, "systemd");
    auto slfs_node = slfs_loader->parse_package_xml(slfs_sample_xml);
    if (!slfs_node.has_value())
    {
        std::cerr << "Failed to parse sample SLFS XML!\n";
        return 1;
    }

    assert(slfs_node->node_id == "slfs:gamescope");
    assert(slfs_node->book == BookSource::SLFS);
    assert(slfs_node->dependencies.required.size() == 1);
    assert(slfs_node->dependencies.required[0] == "mesa");
    auto slfs_json = nlohmann::json(*slfs_node);
    assert(slfs_json["book"] == "slfs");
    assert(slfs_json.get<PackageNode>().book == BookSource::SLFS);

    PackageNode blfs_mesa;
    blfs_mesa.node_id = "blfs:mesa";
    blfs_mesa.xml_id = "mesa";
    blfs_mesa.book = BookSource::BLFS;

    PackageNode lfs_first;
    lfs_first.node_id = "lfs:base-first";
    lfs_first.xml_id = "base-first";
    lfs_first.book = BookSource::LFS;

    PackageNode lfs_second;
    lfs_second.node_id = "lfs:base-second";
    lfs_second.xml_id = "base-second";
    lfs_second.book = BookSource::LFS;

    PackageNode mlfs_first;
    mlfs_first.node_id = "mlfs:base-first";
    mlfs_first.xml_id = "base-first";
    mlfs_first.book = BookSource::MLFS;

    PackageNode mlfs_second;
    mlfs_second.node_id = "mlfs:base-second";
    mlfs_second.xml_id = "base-second";
    mlfs_second.book = BookSource::MLFS;

    auto lfs_mesa = lfs_first;
    lfs_mesa.node_id = "lfs:mesa";
    lfs_mesa.xml_id = "mesa";
    auto mlfs_mesa = mlfs_first;
    mlfs_mesa.node_id = "mlfs:mesa";
    mlfs_mesa.xml_id = "mesa";

    DistroConfig cfg;
    cfg.profile = "glfs";
    cfg.selected_packages = {"glfs:gamescope"};

    DependencyResolver resolver;
    BuildPlan plan = resolver.resolve({lfs_first, lfs_second, lfs_mesa, mlfs_first, mlfs_second,
                                       mlfs_mesa, *glfs_node, blfs_mesa},
                                      cfg);

    assert(plan.profile == "glfs");
    plan.host_requirements_book = "mlfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    assert(plan.execution_order.size() == 4);
    assert(plan.execution_order[0] == "mlfs:base-first");
    assert(plan.execution_order[1] == "mlfs:base-second");
    assert(plan.execution_order[2] == "mlfs:mesa");
    assert(plan.execution_order[3] == "glfs:gamescope");
    assert(plan.nodes.at("mlfs:base-second").resolved_dependencies ==
           std::vector<std::string>{"mlfs:base-first"});
    assert(plan.nodes.at("glfs:gamescope").resolved_dependencies ==
           std::vector<std::string>{"mlfs:mesa"});
    const nlohmann::json serialized_plan = plan;
    assert(serialized_plan["profile"] == "glfs");
    assert(serialized_plan["host_requirements_book"] == "mlfs");
    assert(serialized_plan["host_requirements_script"] ==
           "#!/bin/bash\nver_check() { :; }\ntrue\n");
    assert(serialized_plan.get<BuildPlan>().profile == "glfs");

    PackageNode slfs_package;
    slfs_package.node_id = "slfs:sample";
    slfs_package.xml_id = "sample";
    slfs_package.book = BookSource::SLFS;

    const std::vector<PackageNode> profile_nodes = {lfs_first,   lfs_second, mlfs_first,
                                                    mlfs_second, blfs_mesa,  slfs_package};
    auto verify_book_profile = [&](const std::string &profile, const std::string &selected,
                                   const std::string &first_base_node)
    {
        DistroConfig profile_config;
        profile_config.profile = profile;
        profile_config.selected_packages = {selected};
        const auto profile_plan = resolver.resolve(profile_nodes, profile_config);
        assert(profile_plan.profile == profile);
        assert(profile_plan.execution_order.size() == 3);
        assert(profile_plan.execution_order[0] == first_base_node);
        assert(profile_plan.execution_order[1] ==
               (first_base_node.starts_with("lfs:") ? "lfs:base-second" : "mlfs:base-second"));
        assert(profile_plan.execution_order[2] == selected);
    };
    verify_book_profile("blfs-lfs", "blfs:mesa", "lfs:base-first");
    verify_book_profile("blfs-mlfs", "blfs:mesa", "mlfs:base-first");
    verify_book_profile("slfs-lfs", "slfs:sample", "lfs:base-first");
    verify_book_profile("slfs-mlfs", "slfs:sample", "mlfs:base-first");

    PackageNode mail_client;
    mail_client.node_id = "blfs:mail-client";
    mail_client.xml_id = "mail-client";
    mail_client.book = BookSource::BLFS;
    mail_client.auto_schedule = false;
    mail_client.dependencies.required = {"server-mail"};
    mail_client.steps.push_back({CommandRole::Build, {"true"}, false});
    PackageNode postfix;
    postfix.node_id = "blfs:postfix";
    postfix.xml_id = "postfix";
    postfix.book = BookSource::BLFS;
    postfix.auto_schedule = false;
    postfix.steps.push_back({CommandRole::Build, {"true"}, false});
    PackageNode exim;
    exim.node_id = "blfs:exim";
    exim.xml_id = "exim";
    exim.book = BookSource::BLFS;
    exim.auto_schedule = false;
    exim.steps.push_back({CommandRole::Build, {"true"}, false});
    const std::vector<PackageNode> mail_nodes = {lfs_first, lfs_second, mail_client, postfix, exim};
    DistroConfig postfix_config;
    postfix_config.profile = "blfs-lfs";
    postfix_config.selected_packages = {"blfs:mail-client"};
    postfix_config.mta = "postfix";
    const BuildPlan postfix_plan = resolver.resolve(mail_nodes, postfix_config);
    assert(std::find(postfix_plan.execution_order.begin(), postfix_plan.execution_order.end(),
                     "blfs:postfix") != postfix_plan.execution_order.end());
    assert(std::find(postfix_plan.nodes.at("blfs:mail-client").resolved_dependencies.begin(),
                     postfix_plan.nodes.at("blfs:mail-client").resolved_dependencies.end(),
                     "blfs:postfix") !=
           postfix_plan.nodes.at("blfs:mail-client").resolved_dependencies.end());
    assert(std::none_of(postfix_plan.warnings.begin(), postfix_plan.warnings.end(),
                        [](const std::string &warning)
                        { return warning.find("server-mail") != std::string::npos; }));

    DistroConfig exim_config = postfix_config;
    exim_config.mta = "exim";
    const BuildPlan exim_plan = resolver.resolve(mail_nodes, exim_config);
    assert(std::find(exim_plan.execution_order.begin(), exim_plan.execution_order.end(),
                     "blfs:exim") != exim_plan.execution_order.end());
    assert(std::find(exim_plan.execution_order.begin(), exim_plan.execution_order.end(),
                     "blfs:postfix") == exim_plan.execution_order.end());

    DistroConfig no_mta_config = postfix_config;
    no_mta_config.mta.clear();
    const BuildPlan no_mta_plan = resolver.resolve(mail_nodes, no_mta_config);
    assert(std::any_of(no_mta_plan.warnings.begin(), no_mta_plan.warnings.end(),
                       [](const std::string &warning)
                       { return warning.find("server-mail") != std::string::npos; }));

    DistroConfig invalid_mta_config = postfix_config;
    invalid_mta_config.mta = "invalid";
    bool invalid_mta_rejected = false;
    try
    {
        (void)resolver.resolve(mail_nodes, invalid_mta_config);
    }
    catch (const std::runtime_error &)
    {
        invalid_mta_rejected = true;
    }
    assert(invalid_mta_rejected);

    PackageNode blfs_checksum_source;
    blfs_checksum_source.node_id = "blfs:shared-source";
    blfs_checksum_source.xml_id = "shared-source";
    blfs_checksum_source.book = BookSource::BLFS;
    blfs_checksum_source.artifacts = {{
        "https://example.com/shared-source-1.0.tar.xz",
        "shared-source-1.0.tar.xz",
        "md5",
        "0123456789abcdef0123456789abcdef",
        false,
    }};

    PackageNode glfs_checksum_target;
    glfs_checksum_target.node_id = "glfs:shared-source";
    glfs_checksum_target.xml_id = "shared-source";
    glfs_checksum_target.book = BookSource::GLFS;
    glfs_checksum_target.artifacts = {{
        "https://glfs.example.com/shared-source-1.0.tar.xz",
        "shared-source-1.0.tar.xz",
        "",
        "",
        false,
    }};

    PackageNode glfs_preserved_checksum;
    glfs_preserved_checksum.node_id = "glfs:preserved-source";
    glfs_preserved_checksum.xml_id = "preserved-source";
    glfs_preserved_checksum.book = BookSource::GLFS;
    glfs_preserved_checksum.artifacts = {{
        "https://glfs.example.com/preserved-source-1.0.tar.xz",
        "preserved-source-1.0.tar.xz",
        "sha256",
        "preserved-checksum",
        false,
    }};

    DistroConfig checksum_config;
    checksum_config.profile = "glfs";
    checksum_config.selected_packages = {
        "glfs:shared-source",
        "glfs:preserved-source",
    };
    const BuildPlan checksum_plan =
        resolver.resolve({lfs_first, lfs_second, mlfs_first, mlfs_second, blfs_checksum_source,
                          glfs_checksum_target, glfs_preserved_checksum},
                         checksum_config);
    const auto &matched_artifact = checksum_plan.nodes.at("glfs:shared-source").artifacts.front();
    assert(matched_artifact.hash_algo == "md5");
    assert(matched_artifact.checksum == "0123456789abcdef0123456789abcdef");
    const auto &preserved_artifact =
        checksum_plan.nodes.at("glfs:preserved-source").artifacts.front();
    assert(preserved_artifact.hash_algo == "sha256");
    assert(preserved_artifact.checksum == "preserved-checksum");

    auto blfs_loader = make_book_loader(BookSource::BLFS, "systemd");
    const std::string freetype_xml = R"(
<sect1 id="freetype2">
  <sect2 role="package">
    <bridgehead renderas="sect3">Package Information</bridgehead>
    <itemizedlist spacing="compact">
      <listitem><para><ulink url="https://example.com/freetype-2.15.0.tar.xz"/></para></listitem>
      <listitem><para>Download MD5 sum: 65d0c613b22d21bb909425c908627689</para></listitem>
    </itemizedlist>
    <bridgehead renderas="sect3">Additional Downloads</bridgehead>
    <itemizedlist spacing="compact">
      <title>Additional Documentation</title>
      <listitem><para><ulink url="https://example.com/freetype-doc-2.15.0.tar.xz"/></para></listitem>
      <listitem><para>Download MD5 sum: 1781080adc7e1ef41a94745e5daf8620</para></listitem>
    </itemizedlist>
  </sect2>
</sect1>)";
    auto blfs_freetype = blfs_loader->parse_package_xml(freetype_xml);
    assert(blfs_freetype.has_value());
    assert(blfs_freetype->artifacts.size() == 2);
    assert(blfs_freetype->artifacts[0].filename == "freetype-2.15.0.tar.xz");
    assert(blfs_freetype->artifacts[0].hash_algo == "md5");
    assert(blfs_freetype->artifacts[0].checksum == "65d0c613b22d21bb909425c908627689");
    assert(blfs_freetype->artifacts[1].filename == "freetype-doc-2.15.0.tar.xz");
    assert(blfs_freetype->artifacts[1].hash_algo == "md5");
    assert(blfs_freetype->artifacts[1].checksum == "1781080adc7e1ef41a94745e5daf8620");

    auto mlfs_dbus = mlfs_first;
    mlfs_dbus.node_id = "mlfs:ch-system-dbus";
    mlfs_dbus.xml_id = "ch-system-dbus";
    auto glfs_dbus_metadata = glfs_node.value();
    glfs_dbus_metadata.node_id = "glfs:dbus";
    glfs_dbus_metadata.xml_id = "dbus";
    glfs_dbus_metadata.dependencies = {};
    glfs_dbus_metadata.steps = {{CommandRole::Build, {"ninja install"}, false}};
    glfs_dbus_metadata.buildable = true;
    glfs_dbus_metadata.auto_schedule = false;
    PackageNode glfs_dbus_consumer;
    glfs_dbus_consumer.node_id = "glfs:dbus-consumer";
    glfs_dbus_consumer.xml_id = "dbus-consumer";
    glfs_dbus_consumer.book = BookSource::GLFS;
    glfs_dbus_consumer.dependencies.required = {"dbus"};
    glfs_dbus_consumer.steps.push_back({CommandRole::Build, {"true"}, false});
    cfg.profile = "glfs";
    cfg.selected_packages = {"glfs:dbus-consumer"};
    const BuildPlan dbus_plan =
        resolver.resolve({lfs_first, lfs_second, mlfs_first, mlfs_second, mlfs_dbus,
                          glfs_dbus_metadata, glfs_dbus_consumer},
                         cfg);
    const auto base_dbus_position = std::find(
        dbus_plan.execution_order.begin(), dbus_plan.execution_order.end(), "mlfs:ch-system-dbus");
    const auto glfs_dbus_position =
        std::find(dbus_plan.execution_order.begin(), dbus_plan.execution_order.end(), "glfs:dbus");
    const auto consumer_position = std::find(dbus_plan.execution_order.begin(),
                                             dbus_plan.execution_order.end(), "glfs:dbus-consumer");
    assert(base_dbus_position != dbus_plan.execution_order.end());
    assert(glfs_dbus_position != dbus_plan.execution_order.end());
    assert(consumer_position != dbus_plan.execution_order.end());
    assert(base_dbus_position < glfs_dbus_position);
    assert(glfs_dbus_position < consumer_position);
    assert(std::none_of(dbus_plan.warnings.begin(), dbus_plan.warnings.end(),
                        [](const std::string &warning)
                        { return warning.find("dbus") != std::string::npos; }));

    auto make_glfs_package = [](const std::string &id)
    {
        PackageNode package;
        package.node_id = "glfs:" + id;
        package.xml_id = id;
        package.name = id;
        package.book = BookSource::GLFS;
        package.auto_schedule = false;
        package.steps.push_back({CommandRole::Build, {"true"}, false});
        return package;
    };
    auto xinit = make_glfs_package("xinit");
    xinit.dependencies.required = {"xorg7-lib"};
    auto xorg7_lib = make_glfs_package("xorg7-lib");
    xorg7_lib.dependencies.required = {"freetype2"};
    auto freetype2 = make_glfs_package("freetype2");
    freetype2.dependencies.recommended = {"harfbuzz"};
    auto harfbuzz = make_glfs_package("harfbuzz");
    harfbuzz.dependencies.recommended = {"freetype2", "glib2"};
    auto glib2 = make_glfs_package("glib2");
    glib2.dependencies.recommended = {"desktop-file-utils"};
    auto desktop_file_utils = make_glfs_package("desktop-file-utils");
    desktop_file_utils.dependencies.required = {"glib2"};
    DistroConfig xinit_config;
    xinit_config.profile = "glfs";
    xinit_config.selected_packages = {"glfs:xinit"};
    xinit_config.include_recommended = true;
    const BuildPlan xinit_plan =
        resolver.resolve({lfs_first, lfs_second, mlfs_first, mlfs_second, xinit, xorg7_lib,
                          freetype2, harfbuzz, glib2, desktop_file_utils},
                         xinit_config);
    auto xinit_position = [&](const std::string &id)
    {
        const auto position =
            std::find(xinit_plan.execution_order.begin(), xinit_plan.execution_order.end(), id);
        assert(position != xinit_plan.execution_order.end());
        return position;
    };
    assert(xinit_position("glfs:glib2") < xinit_position("glfs:harfbuzz"));
    assert(xinit_position("glfs:xinit") == xinit_plan.execution_order.end() - 1);

    cfg.profile = "lfs";
    cfg.selected_packages.clear();
    const BuildPlan lfs_plan = resolver.resolve(
        {lfs_first, lfs_second, lfs_mesa, mlfs_first, mlfs_second, mlfs_mesa}, cfg);
    assert(lfs_plan.execution_order.size() == 3);
    assert(lfs_plan.execution_order[0] == "lfs:base-first");
    assert(lfs_plan.execution_order[1] == "lfs:base-second");
    assert(lfs_plan.execution_order[2] == "lfs:mesa");

    auto legacy_plan = serialized_plan;
    legacy_plan.erase("profile");
    legacy_plan.erase("distro_name");
    legacy_plan.erase("warnings");
    for (auto &[id, node] : legacy_plan["nodes"].items())
    {
        (void)id;
        node.erase("buildable");
    }
    const auto loaded_legacy_plan = legacy_plan.get<BuildPlan>();
    assert(loaded_legacy_plan.profile == "lfs");
    assert(loaded_legacy_plan.nodes.at("mlfs:base-first").buildable);

    bool missing_selection_rejected = false;
    cfg.profile = "glfs";
    cfg.selected_packages = {"glfs:not-a-package"};
    try
    {
        resolver.resolve({lfs_first, lfs_second, mlfs_first, mlfs_second, *glfs_node, blfs_mesa},
                         cfg);
    }
    catch (const std::runtime_error &)
    {
        missing_selection_rejected = true;
    }
    assert(missing_selection_rejected);

    auto other_mesa = blfs_mesa;
    other_mesa.node_id = "glfs:mesa";
    other_mesa.book = BookSource::GLFS;
    PackageNode companion_source;
    companion_source.node_id = "slfs:companion";
    companion_source.xml_id = "companion";
    companion_source.book = BookSource::SLFS;
    companion_source.dependencies.required = {"mesa"};
    cfg.selected_packages = {"slfs:companion"};
    {
        // In the glfs profile GLFS is the preferred companion book.
        const auto glfs_companion_plan =
            resolver.resolve({lfs_first, lfs_second, mlfs_first, mlfs_second, *glfs_node, blfs_mesa,
                              other_mesa, companion_source},
                             cfg);
        assert(glfs_companion_plan.nodes.count("glfs:mesa") == 1);
        assert(glfs_companion_plan.nodes.count("blfs:mesa") == 0);
        // Outside the glfs profile GLFS candidates are never schedulable.
        DistroConfig slfs_config = cfg;
        slfs_config.profile = "slfs-lfs";
        const auto slfs_companion_plan =
            resolver.resolve({lfs_first, lfs_second, mlfs_first, mlfs_second, blfs_mesa, other_mesa,
                              companion_source},
                             slfs_config);
        assert(slfs_companion_plan.nodes.count("blfs:mesa") == 1);
        assert(slfs_companion_plan.nodes.count("glfs:mesa") == 0);
    }
    auto slfs_mesa = blfs_mesa;
    slfs_mesa.node_id = "slfs:mesa";
    slfs_mesa.book = BookSource::SLFS;
    PackageNode ambiguous_source;
    ambiguous_source.node_id = "custom:ambiguous";
    ambiguous_source.xml_id = "ambiguous";
    ambiguous_source.book = BookSource::Custom;
    ambiguous_source.dependencies.required = {"mesa"};
    cfg.selected_packages = {"custom:ambiguous"};
    bool ambiguous_reference_rejected = false;
    try
    {
        resolver.resolve({lfs_first, lfs_second, mlfs_first, mlfs_second, *glfs_node, blfs_mesa,
                          slfs_mesa, ambiguous_source},
                         cfg);
    }
    catch (const std::runtime_error &)
    {
        ambiguous_reference_rejected = true;
    }
    assert(ambiguous_reference_rejected);

    PackageNode cycle_target;
    cycle_target.node_id = "lfs:cycle-target";
    cycle_target.xml_id = "cycle-target";
    cycle_target.book = BookSource::LFS;
    cycle_target.auto_schedule = false;
    cycle_target.dependencies.required = {"lfs:cycle-before"};
    cycle_target.steps.push_back({CommandRole::Build, {"true"}, false});
    PackageNode cycle_target_second = cycle_target;
    cycle_target_second.node_id = "lfs:cycle-target-second";
    cycle_target_second.xml_id = "cycle-target-second";
    PackageNode cycle_before;
    cycle_before.node_id = "lfs:cycle-before";
    cycle_before.xml_id = "cycle-before";
    cycle_before.book = BookSource::LFS;
    cycle_before.auto_schedule = false;
    cycle_before.dependencies.required = {"lfs:cycle-target", "lfs:cycle-target-second"};
    cycle_before.steps.push_back(
        {CommandRole::Build,
         {"./configure --prefix=/usr &&\nmake", "meson setup build &&\nninja",
          "cmake -S . -B build \\\n  --prefix=/usr \\",
          "meson setup build \\\r\n  --wrap-mode=nodownload \\\r\n  .. &&\nninja"},
         false});
    const auto rules_root =
        std::filesystem::temp_directory_path() /
        ("alfs-next-cycle-rule-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(rules_root);
    const auto no_flags_path = rules_root / "no-flags.toml";
    const auto flags_path = rules_root / "flags.toml";
    const auto tool_specific_flags_path = rules_root / "tool-specific-flags.toml";
    const auto fallback_flags_path = rules_root / "fallback-flags.toml";
    {
        std::ofstream no_flags(no_flags_path);
        no_flags << "[[break]]\n"
                 << "target = \"lfs:cycle-target\"\n"
                 << "before = \"lfs:cycle-before\"\n"
                 << "pass1_id = \"lfs:cycle-before-pass1\"\n"
                 << "[[break]]\n"
                 << "target = \"lfs:cycle-target-second\"\n"
                 << "before = \"lfs:cycle-before\"\n"
                 << "pass1_id = \"lfs:cycle-before-pass1\"\n";
        std::ofstream flags(flags_path);
        flags << "[[break]]\n"
              << "target = \"lfs:cycle-target\"\n"
              << "before = \"lfs:cycle-before\"\n"
              << "pass1_id = \"lfs:cycle-before-pass1\"\n"
              << "extra_configure_flags = [\"-Dfeature=enabled\"]\n"
              << "configure_target = \"all\"\n"
              << "[[break]]\n"
              << "target = \"lfs:cycle-target-second\"\n"
              << "before = \"lfs:cycle-before\"\n"
              << "pass1_id = \"lfs:cycle-before-pass1\"\n"
              << "extra_configure_flags = [\"-Dfeature=enabled\"]\n"
              << "configure_target = \"all\"\n";
        std::ofstream tool_specific_flags(tool_specific_flags_path);
        tool_specific_flags << "[[break]]\n"
                            << "target = \"lfs:cycle-target\"\n"
                            << "before = \"lfs:cycle-before\"\n"
                            << "pass1_id = \"lfs:cycle-before-pass1\"\n"
                            << "configure_flags = [\"--without-harfbuzz\"]\n"
                            << "meson_flags = [\"-Dharfbuzz=disabled\"]\n"
                            << "cmake_flags = [\"-DPROJECT_FEATURE=ON\"]\n"
                            << "extra_configure_flags = [\"--legacy-fallback\"]\n"
                            << "configure_target = \"all\"\n";
        std::ofstream fallback_flags(fallback_flags_path);
        fallback_flags << "[[break]]\n"
                       << "target = \"lfs:cycle-target\"\n"
                       << "before = \"lfs:cycle-before\"\n"
                       << "pass1_id = \"lfs:cycle-before-pass1\"\n"
                       << "extra_configure_flags = [\"--legacy-fallback\"]\n"
                       << "configure_target = \"all\"\n";
    }
    DistroConfig cycle_config;
    cycle_config.selected_packages = {"lfs:cycle-target", "lfs:cycle-target-second"};
    DependencyResolver no_flags_resolver;
    no_flags_resolver.load_cycle_breakers(no_flags_path);
    const auto no_flags_plan = no_flags_resolver.resolve(
        {lfs_first, lfs_second, cycle_target, cycle_target_second, cycle_before}, cycle_config);
    DependencyResolver flags_resolver;
    flags_resolver.load_cycle_breakers(flags_path);
    const auto flags_plan = flags_resolver.resolve(
        {lfs_first, lfs_second, cycle_target, cycle_target_second, cycle_before}, cycle_config);
    const auto &pass1_node = flags_plan.nodes.at("lfs:cycle-before-pass1");
    const auto &configure_commands = pass1_node.steps.front().commands;
    assert(configure_commands.size() == 4);
    assert(configure_commands[0].find("./configure --prefix=/usr '-Dfeature=enabled' &&\nmake") !=
           std::string::npos);
    assert(configure_commands[1].find("meson setup build '-Dfeature=enabled' &&\nninja") !=
           std::string::npos);
    assert(configure_commands[2].find("--prefix=/usr \\\n    '-Dfeature=enabled'") !=
           std::string::npos);
    assert(configure_commands[3].find("meson setup build \\\r\n  --wrap-mode=nodownload \\\r\n  "
                                      "'-Dfeature=enabled' .. &&\nninja") != std::string::npos);
    const auto count_feature_flag = [](const std::string &command)
    {
        constexpr std::string_view flag = "'-Dfeature=enabled'";
        std::size_t count = 0;
        std::size_t position = 0;
        while ((position = command.find(flag, position)) != std::string::npos)
        {
            ++count;
            position += flag.size();
        }
        return count;
    };
    for (const std::string &command : configure_commands)
        assert(count_feature_flag(command) == 1);
    assert(pass1_node.compute_node_hash() !=
           no_flags_plan.nodes.at("lfs:cycle-before-pass1").compute_node_hash());

    PackageNode single_cycle_before = cycle_before;
    single_cycle_before.dependencies.required = {"lfs:cycle-target"};
    DistroConfig single_cycle_config = cycle_config;
    single_cycle_config.selected_packages = {"lfs:cycle-target"};
    const std::vector<PackageNode> single_cycle_nodes = {lfs_first, lfs_second, cycle_target,
                                                         single_cycle_before};
    DependencyResolver tool_specific_resolver;
    tool_specific_resolver.load_cycle_breakers(tool_specific_flags_path);
    const auto tool_specific_plan =
        tool_specific_resolver.resolve(single_cycle_nodes, single_cycle_config);
    const auto &tool_specific_commands =
        tool_specific_plan.nodes.at("lfs:cycle-before-pass1").steps.front().commands;
    assert(tool_specific_commands[0].find("'--without-harfbuzz' &&\nmake") != std::string::npos);
    assert(tool_specific_commands[0].find("--legacy-fallback") == std::string::npos);
    assert(tool_specific_commands[0].find("-Dharfbuzz=disabled") == std::string::npos);
    assert(tool_specific_commands[0].find("-DPROJECT_FEATURE=ON") == std::string::npos);
    assert(tool_specific_commands[1].find("'-Dharfbuzz=disabled' &&\nninja") != std::string::npos);
    assert(tool_specific_commands[1].find("--legacy-fallback") == std::string::npos);
    assert(tool_specific_commands[1].find("--without-harfbuzz") == std::string::npos);
    assert(tool_specific_commands[1].find("-DPROJECT_FEATURE=ON") == std::string::npos);
    assert(tool_specific_commands[2].find("'-DPROJECT_FEATURE=ON'") != std::string::npos);
    assert(tool_specific_commands[2].find("--legacy-fallback") == std::string::npos);
    assert(tool_specific_commands[2].find("--without-harfbuzz") == std::string::npos);
    assert(tool_specific_commands[2].find("-Dharfbuzz=disabled") == std::string::npos);

    DependencyResolver fallback_resolver;
    fallback_resolver.load_cycle_breakers(fallback_flags_path);
    const auto fallback_plan = fallback_resolver.resolve(single_cycle_nodes, single_cycle_config);
    const auto &fallback_commands =
        fallback_plan.nodes.at("lfs:cycle-before-pass1").steps.front().commands;
    assert(std::all_of(fallback_commands.begin(), fallback_commands.end(),
                       [](const std::string &command)
                       { return command.find("'--legacy-fallback'") != std::string::npos; }));
    // Runtime (post-install) links schedule the package without a build edge.
    {
        PackageNode server;
        server.node_id = "blfs:print-server";
        server.xml_id = "print-server";
        server.dependencies.required = {"print-filters"};
        server.steps.push_back({CommandRole::Build, {"true"}, false});
        PackageNode filters;
        filters.node_id = "blfs:print-filters";
        filters.xml_id = "print-filters";
        filters.dependencies.runtime_required = {"print-server"};
        filters.steps.push_back({CommandRole::Build, {"true"}, false});
        DistroConfig runtime_config;
        runtime_config.profile = "blfs-lfs";
        runtime_config.selected_packages = {"blfs:print-filters"};
        DependencyResolver runtime_resolver;
        const auto runtime_plan =
            runtime_resolver.resolve({lfs_first, lfs_second, server, filters}, runtime_config);
        const auto &order = runtime_plan.execution_order;
        const auto position = [&](const std::string &id)
        {
            return std::find(order.begin(), order.end(), id) - order.begin();
        };
        assert(position("blfs:print-server") < static_cast<long>(order.size()));
        assert(position("blfs:print-filters") < position("blfs:print-server"));
        assert(runtime_plan.nodes.at("blfs:print-filters").resolved_runtime_dependencies ==
               std::vector<std::string>{"blfs:print-server"});
    }

    // Cycle rules fire only for active cycles, and the full package follows pass 1.
    {
        PackageNode font;
        font.node_id = "blfs:font-lib";
        font.xml_id = "font-lib";
        font.dependencies.recommended = {"shaper"};
        font.steps.push_back({CommandRole::Build, {"./configure --prefix=/usr && make"}, false});
        PackageNode shaper;
        shaper.node_id = "blfs:shaper";
        shaper.xml_id = "shaper";
        shaper.dependencies.recommended = {"font-lib"};
        shaper.steps.push_back({CommandRole::Build, {"true"}, false});
        const auto active_rules =
            rules_root.parent_path() /
            ("alfs-next-active-rule-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".toml");
        {
            std::ofstream rule(active_rules);
            rule << "[[break]]\ntarget = \"blfs:shaper\"\nbefore = \"blfs:font-lib\"\n"
                 << "pass1_id = \"blfs:font-lib-pass1\"\n"
                 << "configure_flags = [\"--without-shaper\"]\n";
        }
        DistroConfig active_config;
        active_config.profile = "blfs-lfs";
        active_config.include_recommended = true;
        active_config.selected_packages = {"blfs:shaper"};
        DependencyResolver active_resolver;
        active_resolver.load_cycle_breakers(active_rules);
        const auto active_plan =
            active_resolver.resolve({lfs_first, lfs_second, font, shaper}, active_config);
        const auto &order = active_plan.execution_order;
        const auto position = [&](const std::string &id)
        {
            return std::find(order.begin(), order.end(), id) - order.begin();
        };
        assert(position("blfs:font-lib-pass1") < position("blfs:shaper"));
        assert(position("blfs:shaper") < position("blfs:font-lib"));
        assert(position("blfs:font-lib") < static_cast<long>(order.size()));
        assert(active_plan.nodes.at("blfs:font-lib-pass1")
                   .steps.front()
                   .commands.front()
                   .find("'--without-shaper'") != std::string::npos);

        // Without recommended dependencies there is no cycle and no pass 1.
        active_config.include_recommended = false;
        const auto inactive_plan =
            active_resolver.resolve({lfs_first, lfs_second, font, shaper}, active_config);
        assert(inactive_plan.nodes.count("blfs:font-lib-pass1") == 0);
        std::filesystem::remove(active_rules);
    }

    // A `via` chain breaks a longer cycle: pixbuf -> loader -> svg -> pixbuf.
    {
        PackageNode pixbuf;
        pixbuf.node_id = "blfs:pixbuf";
        pixbuf.xml_id = "pixbuf";
        pixbuf.dependencies.recommended = {"loader"};
        pixbuf.steps.push_back({CommandRole::Build, {"meson setup build"}, false});
        PackageNode loader;
        loader.node_id = "blfs:loader";
        loader.xml_id = "loader";
        loader.dependencies.recommended = {"svg"};
        loader.steps.push_back({CommandRole::Build, {"true"}, false});
        PackageNode svg;
        svg.node_id = "blfs:svg";
        svg.xml_id = "svg";
        svg.dependencies.recommended = {"pixbuf"};
        svg.steps.push_back({CommandRole::Build, {"true"}, false});
        PackageNode viewer;
        viewer.node_id = "blfs:viewer";
        viewer.xml_id = "viewer";
        viewer.dependencies.required = {"pixbuf"};
        viewer.steps.push_back({CommandRole::Build, {"true"}, false});
        const auto via_rules =
            rules_root.parent_path() /
            ("alfs-next-via-rule-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".toml");
        {
            std::ofstream rule(via_rules);
            rule << "[[break]]\ntarget = \"blfs:svg\"\nbefore = \"blfs:pixbuf\"\n"
                 << "via = [\"blfs:loader\"]\npass1_id = \"blfs:pixbuf-pass1\"\n";
        }
        DistroConfig via_config;
        via_config.profile = "blfs-lfs";
        via_config.include_recommended = true;
        via_config.selected_packages = {"blfs:viewer"};
        DependencyResolver via_resolver;
        via_resolver.load_cycle_breakers(via_rules);
        const std::vector<PackageNode> via_nodes = {lfs_first, lfs_second, pixbuf,
                                                    loader,    svg,        viewer};
        const auto via_plan = via_resolver.resolve(via_nodes, via_config);
        const auto &order = via_plan.execution_order;
        const auto position = [&](const std::string &id)
        {
            return std::find(order.begin(), order.end(), id) - order.begin();
        };
        assert(position("blfs:pixbuf-pass1") < position("blfs:svg"));
        assert(position("blfs:svg") < position("blfs:loader"));
        assert(position("blfs:loader") < position("blfs:pixbuf"));
        assert(position("blfs:pixbuf") < position("blfs:viewer"));
        assert(position("blfs:viewer") < static_cast<long>(order.size()));
        assert(via_plan.nodes.at("blfs:pixbuf-pass1").dependencies.recommended.empty());
        assert(std::none_of(via_plan.warnings.begin(), via_plan.warnings.end(),
                            [](const std::string &warning)
                            { return warning.starts_with("Dependency cycle relaxed"); }));

        // A required first link is dropped from the pass-1 node too, or the cycle stays.
        PackageNode required_pixbuf = pixbuf;
        required_pixbuf.dependencies.recommended.clear();
        required_pixbuf.dependencies.required = {"loader"};
        const auto required_plan = via_resolver.resolve(
            {lfs_first, lfs_second, required_pixbuf, loader, svg, viewer}, via_config);
        const auto &required_order = required_plan.execution_order;
        const auto required_position = [&](const std::string &id)
        {
            return std::ranges::find(required_order, id) - required_order.begin();
        };
        const PackageNode &required_pass1 = required_plan.nodes.at("blfs:pixbuf-pass1");
        assert(required_pass1.dependencies.required.empty());
        assert(required_plan.nodes.at("blfs:pixbuf").dependencies.required ==
               std::vector<std::string>{"loader"});
        assert(required_position("blfs:pixbuf-pass1") < required_position("blfs:svg"));
        assert(required_position("blfs:svg") < required_position("blfs:loader"));
        assert(required_position("blfs:loader") < required_position("blfs:pixbuf"));
        assert(std::ranges::none_of(required_plan.warnings, [](const std::string &warning)
                                    { return warning.starts_with("Dependency cycle relaxed"); }));

        // A broken chain link leaves the rule inert.
        loader.dependencies.recommended.clear();
        const auto broken_plan =
            via_resolver.resolve({lfs_first, lfs_second, pixbuf, loader, svg, viewer}, via_config);
        assert(broken_plan.nodes.count("blfs:pixbuf-pass1") == 0);
        std::filesystem::remove(via_rules);
    }

    // The virtual x-window-system section resolves to the book's Xorg server.
    {
        PackageNode chapter;
        chapter.node_id = "blfs:x-window-system";
        chapter.xml_id = "x-window-system";
        chapter.buildable = false;
        PackageNode server;
        server.node_id = "blfs:xorg-server";
        server.xml_id = "xorg-server";
        server.auto_schedule = false;
        server.steps.push_back({CommandRole::Build, {"true"}, false});
        PackageNode manager;
        manager.node_id = "blfs:window-manager";
        manager.xml_id = "window-manager";
        manager.dependencies.required = {"x-window-system"};
        manager.steps.push_back({CommandRole::Build, {"true"}, false});
        DistroConfig x_config;
        x_config.profile = "blfs-lfs";
        x_config.selected_packages = {"blfs:window-manager"};
        DependencyResolver x_resolver;
        const auto x_plan =
            x_resolver.resolve({lfs_first, lfs_second, chapter, server, manager}, x_config);
        const auto &order = x_plan.execution_order;
        const auto position = [&](const std::string &id)
        {
            return std::find(order.begin(), order.end(), id) - order.begin();
        };
        assert(position("blfs:xorg-server") < position("blfs:window-manager"));
        assert(position("blfs:window-manager") < static_cast<long>(order.size()));
        const auto &manager_dependencies =
            x_plan.nodes.at("blfs:window-manager").resolved_dependencies;
        assert(std::find(manager_dependencies.begin(), manager_dependencies.end(),
                         "blfs:xorg-server") != manager_dependencies.end());
        assert(std::none_of(x_plan.warnings.begin(), x_plan.warnings.end(),
                            [](const std::string &warning)
                            { return warning.find("x-window-system") != std::string::npos; }));
    }

    // Selecting members of a grouped package builds only those members.
    {
        PackageNode group;
        group.node_id = "blfs:xorg7-lib";
        group.xml_id = "xorg7-lib";
        group.steps.push_back({CommandRole::Build, {"cat > list"}, false, "download:0"});
        for (const std::string file : {"libA-1.0.tar.xz", "libB-2.1.tar.xz", "libC-3.tar.xz"})
        {
            group.steps.push_back(
                {CommandRole::Build, {"build " + file}, false, "package:" + file});
            group.steps.push_back(
                {CommandRole::Build, {"build32 " + file}, false, "package:" + file + ":phase-2"});
            group.artifacts.push_back({"https://example.test/" + file, file, "", "", false});
        }
        PackageNode user;
        user.node_id = "blfs:user";
        user.xml_id = "user";
        user.dependencies.required = {"xorg7-lib"};
        user.steps.push_back({CommandRole::Build, {"true"}, false});
        DistroConfig member_config;
        member_config.profile = "blfs-lfs";
        member_config.selected_packages = {"blfs:xorg7-lib/libB"};
        DependencyResolver member_resolver;
        const auto member_plan =
            member_resolver.resolve({lfs_first, lfs_second, group, user}, member_config);
        const auto &partial = member_plan.nodes.at("blfs:xorg7-lib");
        assert(partial.selected_subpackages == std::vector<std::string>{"libB"});
        assert(partial.steps.size() == 3);
        assert(partial.artifacts.size() == 1 &&
               partial.artifacts.front().filename == "libB-2.1.tar.xz");

        // Another scheduled package needing the group forces the whole group.
        member_config.selected_packages = {"blfs:xorg7-lib/libB", "blfs:user"};
        const auto full_plan =
            member_resolver.resolve({lfs_first, lfs_second, group, user}, member_config);
        assert(full_plan.nodes.at("blfs:xorg7-lib").steps.size() == 7);
        assert(full_plan.nodes.at("blfs:xorg7-lib").selected_subpackages.empty());

        member_config.selected_packages = {"blfs:xorg7-lib/libZ"};
        bool unknown_member_rejected = false;
        try
        {
            (void)member_resolver.resolve({lfs_first, lfs_second, group, user}, member_config);
        }
        catch (const std::runtime_error &)
        {
            unknown_member_rejected = true;
        }
        assert(unknown_member_rejected);
    }

    // Word-loop members (Vulkan-SDK style) are matched to their archives by
    // name prefix, so a partial selection also drops the unused downloads.
    {
        PackageNode sdk;
        sdk.node_id = "glfs:vulkan-sdk";
        sdk.xml_id = "vulkan-sdk";
        sdk.book = BookSource::GLFS;
        for (const std::string word : {"Vulkan-Loader", "glslang"})
            sdk.steps.push_back({CommandRole::Build, {"build " + word}, false, "package:" + word});
        sdk.artifacts = {{"https://example.test/Vulkan-Loader-sdk-1.4.tar.gz",
                          "Vulkan-Loader-sdk-1.4.tar.gz", "", "", false},
                         {"https://example.test/glslang-sdk-1.4.tar.gz", "glslang-sdk-1.4.tar.gz",
                          "", "", false}};
        DistroConfig sdk_config;
        sdk_config.profile = "glfs";
        sdk_config.selected_packages = {"glfs:vulkan-sdk/glslang"};
        DependencyResolver sdk_resolver;
        const auto sdk_plan = sdk_resolver.resolve({mlfs_first, mlfs_second, sdk}, sdk_config);
        const auto &partial_sdk = sdk_plan.nodes.at("glfs:vulkan-sdk");
        assert(partial_sdk.steps.size() == 1);
        assert(partial_sdk.artifacts.size() == 1 &&
               partial_sdk.artifacts.front().filename == "glslang-sdk-1.4.tar.gz");
    }

    std::filesystem::remove_all(rules_root);

    // A [[require]] rule corrects a book that lists a needed dependency as optional.
    {
        PackageNode harfbuzz;
        harfbuzz.node_id = "blfs:harfbuzz";
        harfbuzz.xml_id = "harfbuzz";
        harfbuzz.book = BookSource::BLFS;
        PackageNode libass;
        libass.node_id = "blfs:libass";
        libass.xml_id = "libass";
        libass.book = BookSource::BLFS;
        libass.dependencies.optional = {"harfbuzz"};
        DistroConfig require_config;
        require_config.profile = "blfs-lfs";
        require_config.selected_packages = {"blfs:libass"};

        const BuildPlan book_plan =
            DependencyResolver().resolve({lfs_first, lfs_second, harfbuzz, libass}, require_config);
        assert(std::ranges::find(book_plan.execution_order, "blfs:harfbuzz") ==
               book_plan.execution_order.end());

        const auto rules_path =
            std::filesystem::temp_directory_path() /
            ("alfs-require-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".toml");
        {
            std::ofstream rules(rules_path);
            rules << "[[require]]\npackage = \"blfs:libass\"\ndependency = \"harfbuzz\"\n";
        }
        DependencyResolver corrected;
        corrected.load_optional_flag_rules(rules_path);
        std::filesystem::remove(rules_path);
        const BuildPlan fixed_plan =
            corrected.resolve({lfs_first, lfs_second, harfbuzz, libass}, require_config);
        const auto &order = fixed_plan.execution_order;
        const auto harfbuzz_position = std::ranges::find(order, "blfs:harfbuzz");
        assert(harfbuzz_position != order.end() &&
               harfbuzz_position < std::ranges::find(order, "blfs:libass"));
        const PackageNode &fixed_libass = fixed_plan.nodes.at("blfs:libass");
        assert(fixed_libass.dependencies.required == std::vector<std::string>{"harfbuzz"} &&
               fixed_libass.dependencies.optional.empty());
    }

    // A [[require]] rule also moves a run-time-only dependency that install commands use
    // (docbook-xsl runs libxml2's xmlcatalog), so it is built first.
    {
        PackageNode libxml2;
        libxml2.node_id = "blfs:libxml2";
        libxml2.xml_id = "libxml2";
        libxml2.book = BookSource::BLFS;
        PackageNode stylesheets;
        stylesheets.node_id = "blfs:docbook-xsl";
        stylesheets.xml_id = "docbook-xsl";
        stylesheets.book = BookSource::BLFS;
        stylesheets.dependencies.runtime_recommended = {"libxml2"};
        DistroConfig require_config;
        require_config.profile = "blfs-lfs";
        require_config.selected_packages = {"blfs:docbook-xsl", "blfs:libxml2"};
        const auto rules_path =
            std::filesystem::temp_directory_path() /
            ("alfs-require-runtime-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".toml");
        std::ofstream(rules_path) << "[[require]]\npackage = \"blfs:docbook-xsl\"\n"
                                     "dependency = \"libxml2\"\n";
        DependencyResolver corrected;
        corrected.load_optional_flag_rules(rules_path);
        std::filesystem::remove(rules_path);
        const BuildPlan fixed_plan =
            corrected.resolve({lfs_first, lfs_second, stylesheets, libxml2}, require_config);
        const auto &order = fixed_plan.execution_order;
        assert(std::ranges::find(order, "blfs:libxml2") <
               std::ranges::find(order, "blfs:docbook-xsl"));
        const PackageNode &fixed = fixed_plan.nodes.at("blfs:docbook-xsl");
        assert(fixed.dependencies.required == std::vector<std::string>{"libxml2"} &&
               fixed.dependencies.runtime_recommended.empty());
    }

    // The BLFS shell startup files run right after the base system, before every other package.
    {
        PackageNode startup;
        startup.node_id = "blfs:postlfs-config-profile";
        startup.xml_id = "postlfs-config-profile";
        startup.book = BookSource::BLFS;
        startup.steps.push_back(
            {CommandRole::Build, {"cat > /etc/profile << \"EOF\"\nEOF"}, false});
        PackageNode tool;
        tool.node_id = "blfs:tool";
        tool.xml_id = "tool";
        tool.book = BookSource::BLFS;
        tool.steps.push_back({CommandRole::Build, {"make"}, false});
        DistroConfig startup_config;
        startup_config.profile = "blfs-lfs";
        startup_config.selected_packages = {"blfs:tool"};
        const BuildPlan with_blfs =
            DependencyResolver().resolve({lfs_first, lfs_second, startup, tool}, startup_config);
        const std::vector<std::string> expected{"lfs:base-first", "lfs:base-second",
                                                "blfs:postlfs-config-profile", "blfs:tool"};
        assert(with_blfs.execution_order == expected);
        // Only an ordering edge: no cascade rebuild of every package when the page runs.
        assert(std::ranges::find(with_blfs.nodes.at("blfs:tool").resolved_dependencies,
                                 "blfs:postlfs-config-profile") ==
               with_blfs.nodes.at("blfs:tool").resolved_dependencies.end());

        startup_config.profile = "lfs";
        startup_config.selected_packages.clear();
        const BuildPlan base_only =
            DependencyResolver().resolve({lfs_first, lfs_second, startup, tool}, startup_config);
        assert(std::ranges::find(base_only.execution_order, "blfs:postlfs-config-profile") ==
               base_only.execution_order.end());
    }

    std::cout << "All resolver tests passed!\n";
    return 0;
}
