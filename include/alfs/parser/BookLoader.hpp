#pragma once

#include "alfs/core/PackageNode.hpp"
#include "alfs/parser/BookPolicy.hpp"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::parser
{

class BookLoader
{
public:
    BookLoader(std::unique_ptr<const BookPolicy> policy,
               std::string init_system = "systemd",
               std::string paper_size = "A4");

    std::optional<core::PackageNode> parse_package_xml(
        const std::string &resolved_xml_content,
        core::ExecContext default_context = core::ExecContext::ChrootRoot) const;

    std::vector<core::PackageNode> load_book_directory(
        const std::filesystem::path &book_root) const;

    static void extract_bootstrap_setup(
        const std::filesystem::path &book_root,
        std::string_view init_system,
        core::BuildPlan &plan);

    const BookPolicy &policy() const;
    const std::string &init_system() const;

private:
    std::unique_ptr<const BookPolicy> policy_;
    std::string init_system_;
    std::string paper_size_;

    std::optional<core::PackageNode> parse_package_xml_impl(
        const std::string &resolved_xml_content,
        core::ExecContext default_context) const;
};

} // namespace alfs::parser
