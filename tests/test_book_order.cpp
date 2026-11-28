#include "alfs/parser/BookLoader.hpp"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>

int main()
{
    namespace fs = std::filesystem;
    const auto temp_root = fs::temp_directory_path() /
                           ("alfs-next-book-order-" +
                            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(temp_root);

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
                    << "<sect2 role=\"installation\"><screen><userinput>echo "
                    << package_id << "</userinput></screen></sect2></sect1>";
        }
    }

    alfs::parser::BookLoader loader;
    const auto nodes = loader.load_book_directory(temp_root, alfs::core::BookSource::BLFS);
    assert(nodes.size() == 2);
    assert(nodes[0].node_id == "blfs:second");
    assert(nodes[1].node_id == "blfs:first");

    const auto lfs_root = temp_root / "lfs";
    fs::create_directories(lfs_root / "chapter04");
    fs::create_directories(lfs_root / "chapter05");
    {
        std::ofstream index(lfs_root / "index.xml");
        index << R"(<book xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="chapter04/chapter04.xml"/>
  <xi:include href="chapter05/chapter05.xml"/>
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
  <xi:include href="recipe.xml"/>
</chapter>)";
        std::ofstream recipe(lfs_root / "chapter05/recipe.xml");
        recipe << R"(<sect1 id="toolchain-recipe"><title>Toolchain recipe</title>
  <sect2 role="installation">
    <screen><userinput>echo build</userinput></screen>
    <screen role="nodump"><userinput>echo example-only</userinput></screen>
  </sect2>
</sect1>)";
    }

    const auto lfs_nodes = loader.load_book_directory(lfs_root, alfs::core::BookSource::LFS);
    auto manual_node = std::find_if(lfs_nodes.begin(), lfs_nodes.end(),
                                    [](const auto &node) { return node.node_id == "lfs:manual-prep"; });
    auto toolchain_node = std::find_if(lfs_nodes.begin(), lfs_nodes.end(),
                                       [](const auto &node) { return node.node_id == "lfs:toolchain-recipe"; });
    assert(manual_node != lfs_nodes.end() && !manual_node->buildable);
    assert(toolchain_node != lfs_nodes.end() && toolchain_node->buildable);
    assert(toolchain_node->context == alfs::core::ExecContext::HostCrossUser);

    const auto mlfs_nodes = loader.load_book_directory(lfs_root, alfs::core::BookSource::MLFS);
    const auto mlfs_toolchain = std::find_if(
        mlfs_nodes.begin(), mlfs_nodes.end(),
        [](const auto &node) { return node.node_id == "mlfs:toolchain-recipe"; });
    assert(mlfs_toolchain != mlfs_nodes.end() && mlfs_toolchain->buildable);
    assert(mlfs_toolchain->context == alfs::core::ExecContext::HostCrossUser);
    assert(toolchain_node->steps.size() == 1);

    fs::remove_all(temp_root);
    std::cout << "Book order test passed!\n";
    return 0;
}
