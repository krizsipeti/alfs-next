#pragma once

#include "alfs/core/PackageNode.hpp"
#include "alfs/parser/EntityResolver.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace alfs::parser
{

class BookLoader
{
public:
    explicit BookLoader(std::string init_system = "systemd");
    virtual ~BookLoader() = default;

    virtual std::optional<core::PackageNode> parse_package_xml(
        const std::string &resolved_xml_content,
        core::ExecContext default_context = core::ExecContext::ChrootRoot) const;

    std::vector<core::PackageNode> load_book_directory(
        const std::filesystem::path &book_root) const;

    core::BookSource book_source() const;
    const std::string &init_system() const;

protected:
    virtual core::ExecContext default_context(
        const std::filesystem::path &relative_path) const;
    virtual bool is_buildable(const std::filesystem::path &relative_path) const;
    virtual std::string node_prefix() const;
    virtual bool include_external_dependency_links(bool has_package_section) const;

    std::optional<core::PackageNode> parse_package_xml_impl(
        const std::string &resolved_xml_content,
        core::ExecContext default_context) const;

private:
    core::BookSource book_source_;
    std::string init_system_;

protected:
    void set_book_source(core::BookSource source);
};

} // namespace alfs::parser
