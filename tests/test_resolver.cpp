#include "alfs/parser/DependencyResolver.hpp"
#include "alfs/parser/BookLoader.hpp"
#include <cassert>
#include <iostream>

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

    DistroConfig cfg;
    cfg.selected_packages = {"glfs:gamescope"};

    DependencyResolver resolver;
    BuildPlan plan = resolver.resolve({*glfs_node, blfs_mesa}, cfg);

    assert(plan.execution_order.size() == 2);
    assert(plan.execution_order[0] == "blfs:mesa");
    assert(plan.execution_order[1] == "glfs:gamescope");

    std::cout << "All resolver tests passed!\n";
    return 0;
}
