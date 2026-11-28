#include "alfs/parser/DependencyResolver.hpp"
#include "alfs/parser/BookLoader.hpp"
#include <cassert>
#include <iostream>
#include <stdexcept>

int main()
{
    using namespace alfs::core;
    using namespace alfs::parser;

    BookLoader loader("systemd");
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

    auto glfs_node = loader.parse_package_xml(sample_xml, BookSource::GLFS);
    if (!glfs_node.has_value())
    {
        std::cerr << "Failed to parse sample XML!\n";
        return 1;
    }

    assert(glfs_node->node_id == "glfs:gamescope");
    assert(glfs_node->dependencies.required.size() == 1);
    assert(glfs_node->dependencies.required[0] == "mesa");

    auto mlfs_node = loader.parse_package_xml(sample_xml, BookSource::MLFS);
    assert(mlfs_node.has_value());
    assert(mlfs_node->node_id == "mlfs:gamescope");
    const nlohmann::json mlfs_json = *mlfs_node;
    assert(mlfs_json["book"] == "mlfs");
    assert(mlfs_json.get<PackageNode>().book == BookSource::MLFS);

    auto slfs_sample_xml = sample_xml;
    const std::string xref = "<xref linkend=\"mesa\"/>";
    const std::string ulink = "<ulink url=\"https://example.com/general/mesa.html\">Mesa</ulink>";
    slfs_sample_xml.replace(slfs_sample_xml.find(xref), xref.size(), ulink);
    auto slfs_node = loader.parse_package_xml(slfs_sample_xml, BookSource::SLFS);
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
    BuildPlan plan = resolver.resolve(
        {lfs_first, lfs_second, lfs_mesa, mlfs_first, mlfs_second, mlfs_mesa,
         *glfs_node, blfs_mesa}, cfg);

    assert(plan.profile == "glfs");
    assert(plan.execution_order.size() == 4);
    assert(plan.execution_order[0] == "mlfs:base-first");
    assert(plan.execution_order[1] == "mlfs:base-second");
    assert(plan.execution_order[2] == "mlfs:mesa");
    assert(plan.execution_order[3] == "glfs:gamescope");
    const nlohmann::json serialized_plan = plan;
    assert(serialized_plan["profile"] == "glfs");
    assert(serialized_plan.get<BuildPlan>().profile == "glfs");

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
        resolver.resolve(
            {lfs_first, lfs_second, mlfs_first, mlfs_second, *glfs_node, blfs_mesa}, cfg);
    }
    catch (const std::runtime_error &)
    {
        missing_selection_rejected = true;
    }
    assert(missing_selection_rejected);

    auto other_mesa = blfs_mesa;
    other_mesa.node_id = "glfs:mesa";
    other_mesa.book = BookSource::GLFS;
    PackageNode ambiguous_source;
    ambiguous_source.node_id = "slfs:ambiguous";
    ambiguous_source.xml_id = "ambiguous";
    ambiguous_source.book = BookSource::SLFS;
    ambiguous_source.dependencies.required = {"mesa"};
    cfg.selected_packages = {"slfs:ambiguous"};
    bool ambiguous_reference_rejected = false;
    try
    {
        resolver.resolve(
            {lfs_first, lfs_second, mlfs_first, mlfs_second, *glfs_node,
             blfs_mesa, other_mesa, ambiguous_source}, cfg);
    }
    catch (const std::runtime_error &)
    {
        ambiguous_reference_rejected = true;
    }
    assert(ambiguous_reference_rejected);

    std::cout << "All resolver tests passed!\n";
    return 0;
}
