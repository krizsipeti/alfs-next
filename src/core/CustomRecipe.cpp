#include "alfs/core/CustomRecipe.hpp"

#include "alfs/core/AsciiText.hpp"
#include "alfs/core/CustomBuild.hpp"
#include "alfs/core/CustomSource.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/UpstreamVersion.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "TomlText.hpp"

namespace alfs::core
{

namespace
{
/// @brief Keys a `[package.source]` table may hold.
constexpr std::array<std::string_view, 11> kSourceKeys = {
    "type",        "url",          "repo",    "project", "path",      "branch",
    "tag_pattern", "file_pattern", "archive", "series",  "prerelease"};

/// @brief Keys a `[[package]]` entry may hold.
constexpr std::array<std::string_view, 18> kPackageKeys = {
    "id",          "name",     "version", "context",        "menu_path",         "required",
    "recommended", "optional", "runtime", "estimated_sbu",  "estimated_disk_mb", "artifacts",
    "commands",    "source",   "build",   "configure_args", "pre_commands",      "post_commands"};

/// @brief Keys that only a recipe with `build` may hold.
constexpr std::array<std::string_view, 3> kBuildKeys = {"configure_args", "pre_commands",
                                                        "post_commands"};

/// @brief Reads the strings of a TOML array; other elements are skipped.
/// @param tbl Table holding the array.
/// @param key Name of the array.
/// @return The strings in order; empty when the key is missing or not an array.
/// @throws std::bad_alloc If the list cannot grow.
std::vector<std::string> read_string_array(const toml::table &tbl, std::string_view key)
{
    std::vector<std::string> out;
    if (const toml::array *arr = tbl[key].as_array())
    {
        for (const toml::node &elem : *arr)
        {
            if (const auto text = elem.value<std::string>())
                out.push_back(*text);
        }
    }
    return out;
}

/// @brief Tells whether a text is a hexadecimal digest of the given length.
/// @param text Digest as written.
/// @param length Expected number of hexadecimal characters.
/// @return True for exactly @p length hexadecimal characters.
/// @throws None.
bool is_hex_digest(std::string_view text, std::size_t length)
{
    return text.size() == length && std::ranges::all_of(text, is_ascii_hex_digit);
}

/// @brief Tells whether a text is a downloadable artifact URL.
///
/// @details The scheme is compared without regard to case, as `HttpDownload` compares
/// it, so `HTTPS://…` is accepted here exactly when the download accepts it; the
/// address must still name a host, which a bare `http://` or `http:///path` does not.
///
/// @param url URL as written in the recipe.
/// @return True for an `http://`, `https://`, or `ftp://` address with a host.
/// @throws std::bad_alloc If the lowered scheme cannot be stored.
bool is_downloadable_artifact_url(std::string_view url)
{
    const std::string lowered = ascii_lower(url.substr(0, std::min<std::size_t>(url.size(), 8)));
    std::size_t host_begin = 0;
    if (lowered.starts_with("https://"))
        host_begin = 8;
    else if (lowered.starts_with("http://"))
        host_begin = 7;
    else if (lowered.starts_with("ftp://"))
        host_begin = 6;
    else
        return false;
    const std::string_view rest = url.substr(std::min(host_begin, url.size()));
    const std::size_t host_end = rest.find_first_of("/?#");
    const std::string_view host = rest.substr(0, host_end);
    return !host.empty() && std::ranges::none_of(host, [](char ch) { return ch <= ' '; });
}

/// @brief Reads the `artifacts` tables of a recipe; other elements are skipped.
/// @param tbl The package's `[[package]]` table.
/// @param label Recipe label for messages.
/// @return The artifacts in order.
/// @throws std::runtime_error If an artifact has no file name for the sources directory, a
///         URL the executor cannot download, or a checksum that does not fit its algorithm.
/// @throws std::bad_alloc If the artifact list cannot grow.
std::vector<SourceArtifact> read_artifacts(const toml::table &tbl, const std::string &label)
{
    std::vector<SourceArtifact> artifacts;
    if (const toml::array *arts = tbl["artifacts"].as_array())
    {
        for (const toml::node &art_node : *arts)
        {
            const toml::table *art_tbl = art_node.as_table();
            if (!art_tbl)
                continue;
            SourceArtifact art;
            art.url = (*art_tbl)["url"].value_or(std::string{});
            art.filename = (*art_tbl)["filename"].value_or(std::string{});
            art.hash_algo = (*art_tbl)["hash_algo"].value_or(std::string{});
            art.checksum = (*art_tbl)["checksum"].value_or(std::string{});
            art.is_patch = (*art_tbl)["is_patch"].value_or(false);
            // The executor refuses all of this at build time; say so when the file is read.
            // is_safe_source_filename() is the executor's own predicate (through its
            // runner alias), so the two checks cannot disagree about a name.
            if (!is_safe_source_filename(art.filename))
                throw std::runtime_error(label + ": the artifact filename '" + art.filename +
                                         "' cannot name a file in the sources directory");
            if (!art.url.empty() && !is_downloadable_artifact_url(art.url))
                throw std::runtime_error(label + ": the artifact URL '" + art.url +
                                         "' is not an http://, https://, or ftp:// address "
                                         "naming a host");
            if (art.checksum.empty())
            {
                if (!art.hash_algo.empty())
                    throw std::runtime_error(label + ": the artifact names a 'hash_algo' "
                                                     "without a checksum");
            }
            else
            {
                if (art.hash_algo.empty())
                    throw std::runtime_error(label + ": the artifact names a 'checksum' "
                                                     "without a 'hash_algo'");
                const std::string algo = ascii_lower(art.hash_algo);
                const std::size_t digits = algo == "sha256" ? 64 : algo == "md5" ? 32 : 0;
                if (digits == 0)
                    throw std::runtime_error(label + ": the artifact checksum algorithm '" +
                                             art.hash_algo + "' is not sha256 or md5");
                if (!is_hex_digest(art.checksum, digits))
                    throw std::runtime_error(std::format(
                        "{}: the artifact's {} checksum must be {} hexadecimal characters", label,
                        algo, digits));
            }
            artifacts.push_back(std::move(art));
        }
    }
    return artifacts;
}

/// @brief Reads one text setting of a source table.
/// @param table The `[package.source]` table.
/// @param key Setting name.
/// @param label Recipe label for messages.
/// @return The text; empty when the key is missing.
/// @throws std::runtime_error If the value is not a string.
std::string read_source_text(const toml::table &table, std::string_view key,
                             const std::string &label)
{
    const toml::node *node = table.get(key);
    if (node == nullptr)
        return {};
    const std::optional<std::string> text = node->value<std::string>();
    if (!text)
        throw std::runtime_error(label + ": [package.source] '" + std::string(key) +
                                 "' must be a string");
    return *text;
}

/// @brief Reads the type of a source table.
/// @param table The `[package.source]` table.
/// @param label Recipe label for messages.
/// @return The source type.
/// @throws std::runtime_error If the type is missing or unknown.
CustomSourceType read_source_type(const toml::table &table, const std::string &label)
{
    const std::string type = read_source_text(table, "type", label);
    for (const CustomSourceType candidate : {CustomSourceType::Git, CustomSourceType::GitHub,
                                             CustomSourceType::Html, CustomSourceType::SourceForge})
    {
        if (type == custom_source_type_name(candidate))
            return candidate;
    }
    throw std::runtime_error(label +
                             ": [package.source] 'type' must be 'git', 'github', 'html', "
                             "or 'sourceforge'" +
                             (type.empty() ? std::string() : ", not '" + type + "'"));
}

/// @brief Reads and checks the `[package.source]` table of a recipe.
/// @param node The table's node.
/// @param recipe Recipe being read (ID and pinned version).
/// @param label Recipe label for messages.
/// @return The source settings.
/// @throws std::runtime_error If the table has an unknown key, a value of the wrong kind,
///         or settings that cannot be used together.
CustomSource read_source(const toml::node &node, const CustomRecipe &recipe,
                         const std::string &label)
{
    const toml::table *table = node.as_table();
    if (table == nullptr)
        throw std::runtime_error(label + ": 'source' must be a table ([package.source])");
    for (const auto &[key, value] : *table)
    {
        if (std::ranges::find(kSourceKeys, key.str()) == kSourceKeys.end())
            throw std::runtime_error(label + ": unknown [package.source] key '" +
                                     std::string(key.str()) + "'");
    }
    CustomSource source;
    source.type = read_source_type(*table, label);
    source.url = read_source_text(*table, "url", label);
    source.repo = read_source_text(*table, "repo", label);
    source.project = read_source_text(*table, "project", label);
    source.path = read_source_text(*table, "path", label);
    source.branch = read_source_text(*table, "branch", label);
    source.tag_pattern = read_source_text(*table, "tag_pattern", label);
    source.file_pattern = read_source_text(*table, "file_pattern", label);
    source.archive = read_source_text(*table, "archive", label);
    source.series = read_source_text(*table, "series", label);
    if (const toml::node *prerelease = table->get("prerelease"))
    {
        const std::optional<bool> flag = prerelease->value<bool>();
        if (!flag)
            throw std::runtime_error(label + ": [package.source] 'prerelease' must be true or "
                                             "false");
        source.prerelease = *flag;
    }
    const std::vector<std::string> problems = custom_source_problems(source, recipe.version);
    if (!problems.empty())
        throw std::runtime_error(label + ": " + problems.front());
    return source;
}

/// @brief Reads an array of strings that must have only strings.
/// @param tbl The package's table.
/// @param key Name of the array.
/// @param label Recipe label for messages.
/// @return The strings in order; empty when the key is missing.
/// @throws std::runtime_error If the value is not an array of strings.
std::vector<std::string> read_strict_string_array(const toml::table &tbl, std::string_view key,
                                                  const std::string &label)
{
    std::vector<std::string> out;
    const toml::node *node = tbl.get(key);
    if (node == nullptr)
        return out;
    const toml::array *arr = node->as_array();
    if (arr == nullptr || (!arr->empty() && !arr->is_homogeneous(toml::node_type::string)))
        throw std::runtime_error(label + ": '" + std::string(key) +
                                 "' must be an array of strings");
    for (const toml::node &elem : *arr)
    {
        if (const std::optional<std::string> text = elem.value<std::string>())
            out.push_back(*text);
    }
    return out;
}

/// @brief Reads the build template of a recipe.
/// @param tbl The package's table.
/// @param context Execution context of the recipe.
/// @param label Recipe label for messages.
/// @return The template; no value when the entry has no `build`.
/// @throws std::runtime_error If `build` is unknown or used outside a chroot context, or a
///         template key is given without `build` or with a value of the wrong kind.
std::optional<CustomBuild> read_build(const toml::table &tbl, ExecContext context,
                                      const std::string &label)
{
    const toml::node *node = tbl.get("build");
    if (node == nullptr)
    {
        for (const std::string_view key : kBuildKeys)
        {
            if (tbl.contains(key))
                throw std::runtime_error(label + ": '" + std::string(key) + "' needs 'build'");
        }
        return std::nullopt;
    }
    const std::optional<std::string> name = node->value<std::string>();
    const std::optional<CustomBuildSystem> system =
        name ? parse_custom_build_system(*name) : std::nullopt;
    if (!system)
        throw std::runtime_error(label + ": 'build' must be " + custom_build_system_choices() +
                                 (name ? ", not '" + *name + "'" : std::string()));
    if (context == ExecContext::HostCrossUser)
        throw std::runtime_error(label + ": 'build' needs a chroot context (chroot_root or "
                                         "chroot_unprivileged), not host_cross_user");
    CustomBuild build;
    build.system = *system;
    build.configure_args = read_strict_string_array(tbl, "configure_args", label);
    build.pre_commands = read_strict_string_array(tbl, "pre_commands", label);
    build.post_commands = read_strict_string_array(tbl, "post_commands", label);
    return build;
}

/// @brief Checks the keys of a `[[package]]` entry.
/// @param tbl The package's table.
/// @param label Recipe label for messages.
/// @throws std::runtime_error If the entry has a key the format does not know.
void check_package_keys(const toml::table &tbl, const std::string &label)
{
    for (const auto &[key, value] : tbl)
    {
        if (std::ranges::find(kPackageKeys, key.str()) == kPackageKeys.end())
            throw std::runtime_error(label + ": unknown key '" + std::string(key.str()) + "'");
    }
}

/// @brief Reads the execution context of a recipe.
/// @param tbl The package's table.
/// @param id Package ID for messages.
/// @return The context; `chroot_root` when the entry has none.
/// @throws std::runtime_error If the context is unknown.
ExecContext read_context(const toml::table &tbl, const std::string &id)
{
    const std::string context = tbl["context"].value_or(std::string("chroot_root"));
    if (context == "chroot_root")
        return ExecContext::ChrootRoot;
    if (context == "chroot_unprivileged")
        return ExecContext::ChrootUnprivileged;
    if (context == "host_cross_user")
        return ExecContext::HostCrossUser;
    throw std::runtime_error("Invalid context '" + context + "' for custom package '" + id + "'");
}

/// @brief Reads how a recipe builds: its commands or its build template.
/// @param tbl The package's table.
/// @param recipe Recipe being read; its commands and template are filled in.
/// @param label Recipe label for messages.
/// @throws std::runtime_error If the entry has both or neither, or the template is invalid.
void read_build_commands(const toml::table &tbl, CustomRecipe &recipe, const std::string &label)
{
    recipe.commands = read_string_array(tbl, "commands");
    recipe.build = read_build(tbl, recipe.context, label);
    if (recipe.build && tbl.contains("commands"))
        throw std::runtime_error(label + ": has both 'commands' and 'build'; use either "
                                         "'commands' or 'build'");
    if (!recipe.build && recipe.commands.empty())
        throw std::runtime_error(label + ": needs 'commands' or 'build' (a non-empty array of "
                                         "build commands, or a build template)");
}

/// @brief Reads one `[[package]]` entry.
/// @param item The entry.
/// @param path Custom packages file, for messages.
/// @return The recipe.
/// @throws std::runtime_error If the entry is not a table, lacks a valid ID, has an unknown
///         key, neither or both of commands and a build template, an unknown context, or
///         an invalid source table.
CustomRecipe read_recipe(const toml::node &item, const std::filesystem::path &path)
{
    const toml::table *tbl = item.as_table();
    if (!tbl)
        throw std::runtime_error("Invalid [[package]] entry in " + path.string());
    const auto id = (*tbl)["id"].value<std::string>();
    if (!id || id->empty())
        throw std::runtime_error("Custom [[package]] entry missing required 'id' in " +
                                 path.string());
    if (!is_valid_custom_package_id(*id))
        throw std::runtime_error("Custom [[package]] entry in " + path.string() + ": '" + *id +
                                 "' is not a valid package ID (letters, digits, '.', '_', '+', "
                                 "and '-', starting with a letter or digit)");
    const std::string label = "Custom package '" + *id + "' in " + path.string();
    check_package_keys(*tbl, label);
    CustomRecipe recipe;
    recipe.id = *id;
    recipe.name = (*tbl)["name"].value_or(*id);
    recipe.version = (*tbl)["version"].value_or(std::string{});
    recipe.context = read_context(*tbl, *id);
    read_build_commands(*tbl, recipe, label);
    recipe.menu_path = read_string_array(*tbl, "menu_path");
    if (recipe.menu_path.empty())
        recipe.menu_path = {"Custom"};
    recipe.required = read_string_array(*tbl, "required");
    recipe.recommended = read_string_array(*tbl, "recommended");
    recipe.optional = read_string_array(*tbl, "optional");
    recipe.runtime = read_string_array(*tbl, "runtime");
    recipe.estimated_sbu = (*tbl)["estimated_sbu"].value_or(0.0);
    recipe.estimated_disk_mb = (*tbl)["estimated_disk_mb"].value_or(0.0);
    recipe.artifacts = read_artifacts(*tbl, label);
    if (const toml::node *source = tbl->get("source"))
        recipe.source = read_source(*source, recipe, label);
    return recipe;
}

/// @brief Reads the recipes of a parsed custom packages file.
/// @param root The file's root table.
/// @param path Custom packages file, for messages.
/// @return The recipes in file order.
/// @throws std::runtime_error If an entry is invalid or a package ID appears twice (the
///         second recipe would otherwise silently replace the first in the plan).
std::vector<CustomRecipe> recipes_from(const toml::table &root, const std::filesystem::path &path)
{
    std::vector<CustomRecipe> recipes;
    std::unordered_map<std::string, std::uint32_t> seen_ids;
    const toml::array *packages = root["package"].as_array();
    if (!packages)
        return recipes;
    for (const toml::node &item : *packages)
    {
        CustomRecipe recipe = read_recipe(item, path);
        const std::uint32_t line = item.source().begin.line;
        if (const auto seen = seen_ids.find(recipe.id); seen != seen_ids.end())
        {
            std::string message =
                "Custom package '" + recipe.id + "' appears twice in " + path.string();
            if (seen->second != 0 && line != 0)
                message = std::format("{} (lines {} and {})", message, seen->second, line);
            throw std::runtime_error(message);
        }
        seen_ids.emplace(recipe.id, line);
        recipes.push_back(std::move(recipe));
    }
    return recipes;
}

/// @brief Returns the name of an execution context as a recipe writes it.
/// @param context Execution context.
/// @return `chroot_root`, `chroot_unprivileged`, or `host_cross_user`.
/// @throws None.
std::string_view context_name(ExecContext context)
{
    switch (context)
    {
    case ExecContext::ChrootUnprivileged:
        return "chroot_unprivileged";
    case ExecContext::HostCrossUser:
        return "host_cross_user";
    case ExecContext::ChrootRoot:
        break;
    }
    return "chroot_root";
}

/// @brief Writes a number so that TOML reads it back as a float.
/// @param value Number.
/// @return Text such as `0.5` or `2.0`.
/// @throws std::bad_alloc If memory runs out.
std::string toml_float(double value)
{
    std::string text = std::format("{}", value);
    if (text.find_first_of(".eEn") == std::string::npos)
        text += ".0";
    return text;
}

/// @brief Writes strings as a TOML array with one string per line.
/// @param key Name of the array.
/// @param values Strings, such as shell commands.
/// @return `key = [`, the quoted strings, and `]`, each on its own line.
/// @throws std::bad_alloc If memory runs out.
std::string multiline_array(std::string_view key, const std::vector<std::string> &values)
{
    std::string text = std::string(key) + " = [\n";
    for (const std::string &value : values)
        text += "  " + detail::toml_quote(value) + ",\n";
    return text + "]\n";
}

/// @brief Writes a source as a TOML inline table.
/// @param source Source settings.
/// @return `{ type = "...", ... }` with the settings that are set.
/// @throws std::bad_alloc If memory runs out.
std::string inline_source(const CustomSource &source)
{
    std::string text = "{ type = " + detail::toml_quote(custom_source_type_name(source.type));
    for (const auto &[key, value] :
         {std::pair{"url", &source.url}, std::pair{"repo", &source.repo},
          std::pair{"project", &source.project}, std::pair{"path", &source.path},
          std::pair{"branch", &source.branch}, std::pair{"tag_pattern", &source.tag_pattern},
          std::pair{"file_pattern", &source.file_pattern}, std::pair{"archive", &source.archive},
          std::pair{"series", &source.series}})
    {
        if (!value->empty())
            text += std::string(", ") + key + " = " + detail::toml_quote(*value);
    }
    if (source.prerelease)
        text += ", prerelease = true";
    return text + " }";
}

/// @brief Writes the `build` keys of a recipe.
/// @param build Build template.
/// @return The `build`, `configure_args`, `pre_commands`, and `post_commands` lines.
/// @throws std::bad_alloc If memory runs out.
std::string build_lines(const CustomBuild &build)
{
    std::string text =
        "build = " + detail::toml_quote(custom_build_system_name(build.system)) + "\n";
    if (!build.configure_args.empty())
        text += "configure_args = " + detail::toml_string_array(build.configure_args) + "\n";
    if (!build.pre_commands.empty())
        text += multiline_array("pre_commands", build.pre_commands);
    if (!build.post_commands.empty())
        text += multiline_array("post_commands", build.post_commands);
    return text;
}

/// @brief Writes the `[[package.artifacts]]` tables of a recipe.
/// @param artifacts Files of the recipe.
/// @return One table per file, each after an empty line.
/// @throws std::bad_alloc If memory runs out.
std::string artifact_tables(const std::vector<SourceArtifact> &artifacts)
{
    std::string text;
    for (const SourceArtifact &artifact : artifacts)
    {
        text += "\n[[package.artifacts]]\n";
        for (const auto &[key, value] :
             {std::pair{"url", &artifact.url}, std::pair{"filename", &artifact.filename},
              std::pair{"hash_algo", &artifact.hash_algo},
              std::pair{"checksum", &artifact.checksum}})
        {
            if (!value->empty())
                text += std::string(key) + " = " + detail::toml_quote(*value) + "\n";
        }
        if (artifact.is_patch)
            text += "is_patch = true\n";
    }
    return text;
}
} // namespace

std::vector<CustomRecipe> read_custom_recipes(const std::filesystem::path &path)
{
    if (path.empty())
        return {};
    if (!std::filesystem::exists(path))
        throw std::runtime_error("Custom packages file not found: " + path.string());
    toml::table root;
    try
    {
        root = toml::parse_file(path.string());
    }
    catch (const toml::parse_error &err)
    {
        throw std::runtime_error("Failed to parse custom packages TOML '" + path.string() +
                                 "': " + std::string(err.description()));
    }
    return recipes_from(root, path);
}

std::vector<CustomRecipe> parse_custom_recipes(std::string_view text,
                                               const std::filesystem::path &path)
{
    toml::table root;
    try
    {
        root = toml::parse(text, path.string());
    }
    catch (const toml::parse_error &err)
    {
        throw std::runtime_error("Failed to parse custom packages TOML '" + path.string() +
                                 "': " + std::string(err.description()));
    }
    return recipes_from(root, path);
}

std::string format_custom_recipe(const CustomRecipe &recipe,
                                 const std::vector<std::string> &comments)
{
    std::string text = "\n";
    for (std::string comment : comments)
    {
        std::ranges::replace(comment, '\n', ' ');
        std::ranges::replace(comment, '\r', ' ');
        text += comment.empty() ? std::string("#\n") : "# " + comment + "\n";
    }
    text += "[[package]]\nid = " + detail::toml_quote(recipe.id) + "\n";
    if (!recipe.name.empty() && recipe.name != recipe.id)
        text += "name = " + detail::toml_quote(recipe.name) + "\n";
    if (!recipe.version.empty())
        text += "version = " + detail::toml_quote(recipe.version) + "\n";
    if (recipe.context != ExecContext::ChrootRoot)
        text += "context = " + detail::toml_quote(context_name(recipe.context)) + "\n";
    if (!recipe.menu_path.empty() && recipe.menu_path != std::vector<std::string>{"Custom"})
        text += "menu_path = " + detail::toml_string_array(recipe.menu_path) + "\n";
    for (const auto &[key, values] :
         {std::pair{"required", &recipe.required}, std::pair{"recommended", &recipe.recommended},
          std::pair{"optional", &recipe.optional}, std::pair{"runtime", &recipe.runtime}})
    {
        if (!values->empty())
            text += std::string(key) + " = " + detail::toml_string_array(*values) + "\n";
    }
    if (recipe.estimated_sbu != 0.0)
        text += "estimated_sbu = " + toml_float(recipe.estimated_sbu) + "\n";
    if (recipe.estimated_disk_mb != 0.0)
        text += "estimated_disk_mb = " + toml_float(recipe.estimated_disk_mb) + "\n";
    if (recipe.build)
        text += build_lines(*recipe.build);
    if (!recipe.commands.empty())
        text += multiline_array("commands", recipe.commands);
    if (recipe.source)
        text += "source = " + inline_source(*recipe.source) + "\n";
    return text + artifact_tables(recipe.artifacts);
}

bool is_valid_custom_package_id(std::string_view id)
{
    if (id.empty() || !is_ascii_alnum(id.front()))
        return false;
    return std::ranges::all_of(id,
                               [](char ch)
                               {
                                   return is_ascii_alnum(ch) || std::string_view("._+-").find(ch) !=
                                                                    std::string_view::npos;
                               });
}

std::filesystem::path custom_lock_path(const std::filesystem::path &custom_file)
{
    std::filesystem::path lock = custom_file;
    lock.replace_extension(".lock");
    return lock;
}

const CustomSource &tracked_source(const CustomRecipe &recipe)
{
    if (!recipe.source)
        throw std::invalid_argument("Custom package '" + recipe.id +
                                    "' has no [package.source] table");
    return *recipe.source;
}

std::vector<std::string> custom_package_names(const CustomRecipe &recipe)
{
    std::vector<std::string> names = {recipe.id};
    const auto add = [&names](std::string name)
    {
        if (!name.empty() && std::ranges::find(names, name) == names.end())
            names.push_back(std::move(name));
    };
    add(recipe.name);
    if (recipe.source)
    {
        add(repository_name(recipe.source->repo));
        add(repository_name(recipe.source->url));
        add(recipe.source->project);
    }
    return names;
}

} // namespace alfs::core
