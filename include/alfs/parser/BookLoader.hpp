#pragma once
#include "alfs/core/PackageNode.hpp"
#include "alfs/parser/EntityResolver.hpp"
#include <filesystem>
#include <optional>
#include <vector>

namespace alfs::parser
{

    class BookLoader
    {
    public:
        explicit BookLoader(std::string init_system = "systemd");

        std::optional<core::PackageNode> parse_package_xml(
            const std::string &resolved_xml_content,
            core::BookSource book,
            core::ExecContext default_context = core::ExecContext::ChrootRoot) const;

        std::vector<core::PackageNode> load_book_directory(
            const std::filesystem::path &book_root,
            core::BookSource book) const;

    private:
        std::string init_system_;
    };

} // namespace alfs::parser
