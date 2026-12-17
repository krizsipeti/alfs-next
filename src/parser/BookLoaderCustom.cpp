#include "alfs/parser/BookLoader.hpp"

#include "BookLoaderDetail.hpp"

#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/parser/BookArtifactHelpers.hpp"
#include "alfs/parser/BootstrapSetup.hpp"
#include "alfs/parser/CommandMarkup.hpp"
#include "alfs/parser/DocBookXml.hpp"
#include "alfs/parser/EntityResolver.hpp"

#include <pugixml.hpp>
#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fnmatch.h>

namespace alfs::parser
{
using namespace alfs::core;

namespace
{
using BookArtifactHelpers::normalize_name;
using BookArtifactHelpers::trim_text;
using CommandMarkup::expand_replaceable_placeholder;
using CommandMarkup::installs_init_unit;
using CommandMarkup::needs_running_system;
using CommandMarkup::PlaceholderValues;
using CommandMarkup::prompts_for_password;
using CommandMarkup::screen_command_role;
using CommandMarkup::skips_screen;
using CommandMarkup::unresolved_placeholders;
using CommandMarkup::user_placeholders;
using CommandMarkup::writes_user_home;
using DocBookXml::collect_text_recursive;
using DocBookXml::expand_installation_xincludes;
using DocBookXml::is_admonition_element;
using DocBookXml::is_in_admonition;
using DocBookXml::matches_revision;
} // namespace

using namespace detail;

std::vector<core::PackageNode>
BookLoader::load_custom_packages(const std::filesystem::path &toml_path)
{
    std::vector<core::PackageNode> nodes;
    if (toml_path.empty())
        return nodes;
    if (!std::filesystem::exists(toml_path))
        throw std::runtime_error("Custom packages file not found: " + toml_path.string());

    toml::table root;
    try
    {
        root = toml::parse_file(toml_path.string());
    }
    catch (const toml::parse_error &err)
    {
        throw std::runtime_error("Failed to parse custom packages TOML '" + toml_path.string() +
                                 "': " + std::string(err.description()));
    }

    const toml::array *packages = root["package"].as_array();
    if (!packages)
        return nodes;

    auto read_string_array = [](const toml::table &tbl, std::string_view key)
    {
        std::vector<std::string> out;
        if (const toml::array *arr = tbl[key].as_array())
        {
            for (const toml::node &elem : *arr)
            {
                if (const auto s = elem.value<std::string>())
                    out.push_back(*s);
            }
        }
        return out;
    };

    for (const toml::node &item : *packages)
    {
        const toml::table *tbl = item.as_table();
        if (!tbl)
            throw std::runtime_error("Invalid [[package]] entry in " + toml_path.string());

        const auto id = (*tbl)["id"].value<std::string>();
        if (!id || id->empty())
            throw std::runtime_error("Custom [[package]] entry missing required 'id' in " +
                                     toml_path.string());

        const std::vector<std::string> commands = read_string_array(*tbl, "commands");
        if (commands.empty())
            throw std::runtime_error("Custom package '" + *id +
                                     "' missing required non-empty 'commands' array");

        core::PackageNode node;
        node.xml_id = *id;
        node.node_id = "custom:" + *id;
        node.book = core::BookSource::Custom;
        node.buildable = true;
        node.auto_schedule = false;
        node.name = (*tbl)["name"].value_or(*id);
        node.version = (*tbl)["version"].value_or(std::string{});

        const std::string ctx_str = (*tbl)["context"].value_or(std::string("chroot_root"));
        if (ctx_str == "chroot_root")
            node.context = core::ExecContext::ChrootRoot;
        else if (ctx_str == "chroot_unprivileged")
            node.context = core::ExecContext::ChrootUnprivileged;
        else if (ctx_str == "host_cross_user")
            node.context = core::ExecContext::HostCrossUser;
        else
            throw std::runtime_error("Invalid context '" + ctx_str + "' for custom package '" +
                                     *id + "'");

        node.menu_path = read_string_array(*tbl, "menu_path");
        if (node.menu_path.empty())
            node.menu_path = {"Custom"};

        node.dependencies.required = read_string_array(*tbl, "required");
        node.dependencies.recommended = read_string_array(*tbl, "recommended");
        node.dependencies.optional = read_string_array(*tbl, "optional");
        node.dependencies.runtime_required = read_string_array(*tbl, "runtime");
        node.estimated_sbu = (*tbl)["estimated_sbu"].value_or(0.0);
        node.estimated_disk_mb = (*tbl)["estimated_disk_mb"].value_or(0.0);

        if (const toml::array *arts = (*tbl)["artifacts"].as_array())
        {
            for (const toml::node &art_node : *arts)
            {
                const toml::table *art_tbl = art_node.as_table();
                if (!art_tbl)
                    continue;
                core::SourceArtifact art;
                art.url = (*art_tbl)["url"].value_or(std::string{});
                art.filename = (*art_tbl)["filename"].value_or(std::string{});
                art.hash_algo = (*art_tbl)["hash_algo"].value_or(std::string{});
                art.checksum = (*art_tbl)["checksum"].value_or(std::string{});
                art.is_patch = (*art_tbl)["is_patch"].value_or(false);
                node.artifacts.push_back(std::move(art));
            }
        }

        core::BuildStep step;
        step.role = core::CommandRole::Build;
        step.commands = commands;
        node.steps.push_back(std::move(step));
        nodes.push_back(std::move(node));
    }

    return nodes;
}

} // namespace alfs::parser
