#pragma once

#include "alfs/core/PackageNode.hpp"
#include "alfs/parser/EntityResolver.hpp"

#include <filesystem>
#include <memory>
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

    std::vector<core::PackageNode> load_book_directory(
        const std::filesystem::path &book_root) const;

    std::optional<core::PackageNode> parse_package_xml(
        const std::string &resolved_xml_content,
        core::ExecContext default_context = core::ExecContext::ChrootRoot) const;

    // Compatibility overloads for existing generic-loader callers.
    std::optional<core::PackageNode> parse_package_xml(
        const std::string &resolved_xml_content,
        core::BookSource book,
        core::ExecContext default_context = core::ExecContext::ChrootRoot) const;

    std::vector<core::PackageNode> load_book_directory(
        const std::filesystem::path &book_root,
        core::BookSource book) const;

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

class LfsFamilyBookLoader : public BookLoader
{
public:
    explicit LfsFamilyBookLoader(std::string init_system = "systemd");

protected:
    core::ExecContext default_context(
        const std::filesystem::path &relative_path) const override;
    bool is_buildable(const std::filesystem::path &relative_path) const override;
};

class LfsBookLoader final : public LfsFamilyBookLoader
{
public:
    explicit LfsBookLoader(std::string init_system = "systemd");

protected:
    std::string node_prefix() const override;
};

class MlfsBookLoader final : public LfsFamilyBookLoader
{
public:
    explicit MlfsBookLoader(std::string init_system = "systemd");

protected:
    std::string node_prefix() const override;
};

class BlfsBookLoader final : public BookLoader
{
public:
    explicit BlfsBookLoader(std::string init_system = "systemd");

protected:
    std::string node_prefix() const override;
};

class GlfsBookLoader final : public BookLoader
{
public:
    explicit GlfsBookLoader(std::string init_system = "systemd");

protected:
    std::string node_prefix() const override;
    bool include_external_dependency_links(bool has_package_section) const override;
};

class SlfsBookLoader final : public BookLoader
{
public:
    explicit SlfsBookLoader(std::string init_system = "systemd");

protected:
    std::string node_prefix() const override;
    bool include_external_dependency_links(bool has_package_section) const override;
};

std::unique_ptr<BookLoader> make_book_loader(
    core::BookSource book,
    std::string init_system = "systemd");

} // namespace alfs::parser
