#include "alfs/core/CpuPreset.hpp"

#include "alfs/core/Config.hpp"
#include "alfs/core/KernelOptions.hpp"
#include "alfs/core/PlanInputs.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace alfs::core
{
namespace
{
/// @brief Keys a `[[cpu]]` entry may have; any other draws a warning.
constexpr std::array<std::string_view, 12> kPresetKeys = {
    "id",  "name",  "vendor", "family",      "year",     "archs",
    "isa", "march", "mtune",  "extra_flags", "llvm_cpu", "kernel_cpu"};

/// @brief Longest preset ID accepted.
constexpr std::size_t kMaxPresetIdLength = 64;

/// @brief Longest compiler processor name accepted (`-march`, `-mtune`, `llvm_cpu`).
constexpr std::size_t kMaxProcessorNameLength = 64;

/// @brief Longest instruction-set extension name accepted.
constexpr std::size_t kMaxIsaNameLength = 32;

/// @brief Earliest release year accepted.
constexpr std::int64_t kFirstYear = 1970;

/// @brief Latest release year accepted.
constexpr std::int64_t kLastYear = 2100;

/// @brief Checks a lowercase name that starts with a letter or digit.
/// @param text Name to check.
/// @param punctuation Characters allowed besides lowercase letters and digits.
/// @param max_length Longest accepted name.
/// @return True when @p text is 1 to @p max_length such characters.
/// @throws None.
bool is_lowercase_name(std::string_view text, std::string_view punctuation, std::size_t max_length)
{
    const auto letter_or_digit = [](char character)
    {
        return (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9');
    };
    if (text.empty() || text.size() > max_length || !letter_or_digit(text.front()))
        return false;
    return std::ranges::all_of(text,
                               [&](char character)
                               {
                                   return letter_or_digit(character) ||
                                          punctuation.find(character) != std::string_view::npos;
                               });
}

/// @brief Checks one word of `extra_flags`.
/// @param flag Word without blanks.
/// @return True for a `-` followed by letters, digits, and `=,._+:/-`.
/// @throws None.
bool is_valid_flag(std::string_view flag)
{
    if (flag.size() < 2 || flag.front() != '-')
        return false;
    return std::ranges::all_of(
        flag,
        [](char character)
        {
            return std::isalnum(static_cast<unsigned char>(character)) != 0 ||
                   std::string_view("=,._+:/-").find(character) != std::string_view::npos;
        });
}

/// @brief Splits text at spaces and tabs.
/// @param text Text to split.
/// @return The words, without empty ones.
/// @throws None.
std::vector<std::string_view> split_blanks(std::string_view text)
{
    std::vector<std::string_view> words;
    std::size_t start = text.find_first_not_of(" \t");
    while (start != std::string_view::npos)
    {
        const std::size_t end = text.find_first_of(" \t", start);
        words.push_back(text.substr(start, end == std::string_view::npos ? end : end - start));
        start = end == std::string_view::npos ? end : text.find_first_not_of(" \t", end);
    }
    return words;
}

/// @brief Joins names with commas, for messages.
/// @param names Names to join.
/// @return `a, b, c`.
/// @throws None.
std::string join_names(const std::vector<std::string> &names)
{
    std::string joined;
    for (const std::string &name : names)
        joined += (joined.empty() ? "" : ", ") + name;
    return joined;
}

/// @brief Names an entry of a preset file in messages.
/// @param file Preset file.
/// @param index Zero-based position of the entry.
/// @param id Its ID once known, else empty.
/// @return `<file>: [[cpu]] entry <n>` with ` (<id>)` when the ID is known.
/// @throws None.
std::string entry_label(const std::filesystem::path &file, std::size_t index, std::string_view id)
{
    std::string label = file.string() + ": [[cpu]] entry " + std::to_string(index + 1);
    if (!id.empty())
        label += " (" + std::string(id) + ")";
    return label;
}

/// @brief Reads an optional string key of an entry.
/// @param entry `[[cpu]]` table.
/// @param key Key name.
/// @param label Entry name for messages.
/// @param allow_tabs Whether tabs are accepted, as blanks between words.
/// @return The value, or an empty string when the key is missing.
/// @throws std::runtime_error If the value is not a string or holds a control character
///         (a tab too, unless @p allow_tabs).
std::string read_text(const toml::table &entry, std::string_view key, const std::string &label,
                      bool allow_tabs = false)
{
    const toml::node *node = entry.get(key);
    if (node == nullptr)
        return {};
    const std::optional<std::string> value = node->value_exact<std::string>();
    if (!value)
        throw std::runtime_error(label + ": " + std::string(key) + " must be a string");
    if (std::ranges::any_of(
            *value, [allow_tabs](unsigned char character)
            { return std::iscntrl(character) != 0 && (!allow_tabs || character != '\t'); }))
        throw std::runtime_error(label + ": " + std::string(key) +
                                 " must not contain control characters");
    return *value;
}

/// @brief Reads an optional array of non-empty strings.
/// @param entry `[[cpu]]` table.
/// @param key Key name.
/// @param label Entry name for messages.
/// @return The strings, or an empty list when the key is missing.
/// @throws std::runtime_error If the value is not an array of non-empty strings.
std::vector<std::string> read_text_list(const toml::table &entry, std::string_view key,
                                        const std::string &label)
{
    std::vector<std::string> values;
    const toml::node *node = entry.get(key);
    if (node == nullptr)
        return values;
    const toml::array *array = node->as_array();
    const auto invalid = [&]
    {
        return std::runtime_error(label + ": " + std::string(key) + " must be an array of names");
    };
    if (array == nullptr)
        throw invalid();
    for (const toml::node &element : *array)
    {
        const std::optional<std::string> value = element.value_exact<std::string>();
        if (!value || value->empty())
            throw invalid();
        values.push_back(*value);
    }
    return values;
}

/// @brief Reads the optional release year.
/// @param entry `[[cpu]]` table.
/// @param label Entry name for messages.
/// @return The year, or 0 when the key is missing.
/// @throws std::runtime_error If the value is not an integer from 1970 to 2100.
int read_year(const toml::table &entry, const std::string &label)
{
    const toml::node *node = entry.get("year");
    if (node == nullptr)
        return 0;
    const std::optional<std::int64_t> year = node->value_exact<std::int64_t>();
    if (!year || *year < kFirstYear || *year > kLastYear)
        throw std::runtime_error(label + ": year must be an integer from 1970 to 2100");
    return static_cast<int>(*year);
}

/// @brief Reads and checks the target architectures of an entry.
/// @param entry `[[cpu]]` table.
/// @param label Entry name for messages.
/// @return The architectures, the preferred one first.
/// @throws std::runtime_error If the list is missing or empty, names an architecture no
///         preset may name, or repeats one.
std::vector<std::string> read_archs(const toml::table &entry, const std::string &label)
{
    std::vector<std::string> archs = read_text_list(entry, "archs", label);
    if (archs.empty())
        throw std::runtime_error(label + ": archs must name at least one of i586, i686, x86_64");
    const auto unknown = std::ranges::find_if_not(archs, [](const std::string &arch)
                                                  { return is_cpu_preset_arch(arch); });
    if (unknown != archs.end())
        throw std::runtime_error(label + ": archs entry '" + *unknown +
                                 "' is not one of i586, i686, x86_64");
    std::vector<std::string> sorted = archs;
    std::ranges::sort(sorted);
    const auto repeated = std::ranges::adjacent_find(sorted);
    if (repeated != sorted.end())
        throw std::runtime_error(label + ": archs names '" + *repeated + "' twice");
    return archs;
}

/// @brief Reads the instruction-set extensions of an entry.
/// @param entry `[[cpu]]` table.
/// @param label Entry name for messages.
/// @return The extensions, or an empty list when the key is missing.
/// @throws std::runtime_error If the value is not an array of names like the flags of
///         `/proc/cpuinfo`.
std::vector<std::string> read_isa(const toml::table &entry, const std::string &label)
{
    std::vector<std::string> isa = read_text_list(entry, "isa", label);
    const auto malformed = std::ranges::find_if_not(isa, is_valid_cpu_feature_name);
    if (malformed != isa.end())
        throw std::runtime_error(label + ": isa entry '" + *malformed +
                                 "' must be named like the flags of /proc/cpuinfo (sse2)");
    return isa;
}

/// @brief Reads a compiler processor name (`march`, `mtune`, `llvm_cpu`).
/// @param entry `[[cpu]]` table.
/// @param key Key name.
/// @param required Whether the key must be present.
/// @param label Entry name for messages.
/// @return The name, or an empty string for a missing optional key.
/// @throws std::runtime_error If a required key is missing or the name is malformed.
std::string read_processor_name(const toml::table &entry, std::string_view key, bool required,
                                const std::string &label)
{
    std::string name = read_text(entry, key, label);
    if (name.empty() && !required)
        return name;
    if (!is_lowercase_name(name, "._+-", kMaxProcessorNameLength))
        throw std::runtime_error(label + ": " + std::string(key) +
                                 " must be a compiler processor name such as pentium4 or "
                                 "x86-64-v2 (lowercase letters, digits, '.', '_', '+', '-')");
    return name;
}

/// @brief Reads and normalizes the extra compiler flags.
/// @param entry `[[cpu]]` table.
/// @param label Entry name for messages.
/// @return The flags separated by single spaces, or an empty string.
/// @throws std::runtime_error If a word is not a plain compiler flag.
std::string read_extra_flags(const toml::table &entry, const std::string &label)
{
    // The words point into `text`, so it must outlive the loop.
    const std::string text = read_text(entry, "extra_flags", label, true);
    std::string flags;
    for (const std::string_view flag : split_blanks(text))
    {
        if (!is_valid_flag(flag))
            throw std::runtime_error(label + ": extra_flags word '" + std::string(flag) +
                                     "' is not a compiler flag such as -mfpmath=sse");
        flags += (flags.empty() ? "" : " ") + std::string(flag);
    }
    return flags;
}

/// @brief Reads the processor family of a 32-bit x86 kernel (`kernel_cpu`).
/// @param entry `[[cpu]]` table.
/// @param preset The entry's preset, with its `archs` read.
/// @param label Entry name for messages.
/// @return The family, or an empty string when the key is missing.
/// @throws std::runtime_error If the value is not a family of the 32-bit kernel, the
///         preset runs neither i586 nor i686, or the family needs an i686 the preset does
///         not run.
std::string read_kernel_cpu(const toml::table &entry, const CpuPreset &preset,
                            const std::string &label)
{
    std::string family = read_text(entry, "kernel_cpu", label);
    if (family.empty())
        return family;
    if (!is_x86_32_kernel_cpu(family))
        throw std::runtime_error(label + ": kernel_cpu '" + family +
                                 "' is not a processor family of the 32-bit x86 kernel (such "
                                 "as M586TSC, M686, MPENTIUMM, MK7)");
    if (!preset.supports_arch("i586") && !preset.supports_arch("i686"))
        throw std::runtime_error(label + ": kernel_cpu is for processors that run i586 or i686");
    if (x86_32_kernel_cpu_needs_i686(family) && !preset.supports_arch("i686"))
        throw std::runtime_error(label + ": kernel_cpu " + family +
                                 " needs an i686, but archs does not list i686");
    return family;
}

/// @brief Reads and checks one `[[cpu]]` entry.
/// @param entry `[[cpu]]` table.
/// @param file Preset file, for messages and `CpuPreset::source`.
/// @param index Zero-based position of the entry.
/// @param origin Whether the file is shipped or the user's.
/// @return The preset.
/// @throws std::runtime_error If a key is missing, has the wrong type, or is malformed.
CpuPreset read_preset(const toml::table &entry, const std::filesystem::path &file,
                      std::size_t index, CpuPresetOrigin origin)
{
    CpuPreset preset;
    preset.id = read_text(entry, "id", entry_label(file, index, {}));
    if (!is_valid_cpu_preset_id(preset.id))
        throw std::runtime_error(entry_label(file, index, {}) + ": id '" + preset.id +
                                 "' must be 1 to 64 lowercase letters, digits, '.', '_', or '-'");
    const std::string label = entry_label(file, index, preset.id);
    preset.name = read_text(entry, "name", label);
    if (preset.name.empty())
        throw std::runtime_error(label + ": name is required");
    preset.vendor = read_text(entry, "vendor", label);
    preset.family = read_text(entry, "family", label);
    preset.year = read_year(entry, label);
    preset.archs = read_archs(entry, label);
    preset.isa = read_isa(entry, label);
    preset.march = read_processor_name(entry, "march", true, label);
    preset.mtune = read_processor_name(entry, "mtune", false, label);
    preset.llvm_cpu = read_processor_name(entry, "llvm_cpu", false, label);
    preset.extra_flags = read_extra_flags(entry, label);
    preset.kernel_cpu = read_kernel_cpu(entry, preset, label);
    preset.source = file;
    preset.origin = origin;
    return preset;
}

/// @brief Warns about the keys of an entry that no preset has.
/// @param entry `[[cpu]]` table.
/// @param label Entry name for messages.
/// @param warnings List to extend.
/// @throws None.
void warn_unknown_keys(const toml::table &entry, const std::string &label,
                       std::vector<std::string> &warnings)
{
    for (const auto &[key, node] : entry)
    {
        static_cast<void>(node);
        if (std::ranges::find(kPresetKeys, key.str()) == kPresetKeys.end())
            warnings.push_back(label + ": unknown key '" + std::string(key.str()) + "' is ignored");
    }
}

/// @brief Parses a preset file.
/// @param file TOML file.
/// @return Its document.
/// @throws std::runtime_error If the file cannot be read or is not valid TOML.
toml::table parse_preset_file(const std::filesystem::path &file)
{
    try
    {
        return toml::parse_file(file.string());
    }
    catch (const toml::parse_error &error)
    {
        throw std::runtime_error("Unable to read CPU presets " + file.string() + ": " +
                                 std::string(error.description()) + " (line " +
                                 std::to_string(error.source().begin.line) + ")");
    }
}
} // namespace

bool CpuPreset::supports_arch(std::string_view arch) const
{
    return std::ranges::find(archs, arch) != archs.end();
}

std::string CpuPreset::compiler_flags() const
{
    std::string flags = "-march=" + march;
    if (!mtune.empty() && mtune != march)
        flags += " -mtune=" + mtune;
    if (!extra_flags.empty())
        flags += " " + extra_flags;
    return flags;
}

std::string CpuPreset::rust_target_cpu() const
{
    return llvm_cpu.empty() ? march : llvm_cpu;
}

bool is_cpu_preset_arch(std::string_view arch)
{
    return arch == "i586" || arch == "i686" || arch == "x86_64";
}

bool is_x86_32_arch(std::string_view arch)
{
    return arch == "i386" || arch == "i486" || arch == "i586" || arch == "i686";
}

bool is_valid_cpu_preset_id(std::string_view id)
{
    return is_lowercase_name(id, "._-", kMaxPresetIdLength);
}

bool is_valid_cpu_feature_name(std::string_view name)
{
    return is_lowercase_name(name, "_", kMaxIsaNameLength);
}

std::set<std::string> cpuinfo_flags(std::string_view cpuinfo)
{
    std::set<std::string> flags;
    std::size_t start = 0;
    while (start < cpuinfo.size())
    {
        const std::size_t end = cpuinfo.find('\n', start);
        const std::string_view line =
            cpuinfo.substr(start, end == std::string_view::npos ? end : end - start);
        start = end == std::string_view::npos ? cpuinfo.size() : end + 1;
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos)
            continue;
        const std::vector<std::string_view> key = split_blanks(line.substr(0, colon));
        if (key.size() != 1 || key.front() != "flags")
            continue;
        for (const std::string_view flag : split_blanks(line.substr(colon + 1)))
            flags.emplace(flag);
        break;
    }
    return flags;
}

std::vector<std::string> missing_cpu_features(const CpuPreset &preset,
                                              const std::set<std::string> &processor_flags)
{
    std::vector<std::string> missing;
    for (const std::string &extension : preset.isa)
    {
        if (!processor_flags.contains(extension))
            missing.push_back(extension);
    }
    return missing;
}

void CpuPresetCatalog::add_file(const std::filesystem::path &file, CpuPresetOrigin origin)
{
    const toml::table document = parse_preset_file(file);
    std::vector<std::string> warnings;
    for (const auto &[key, node] : document)
    {
        static_cast<void>(node);
        if (key.str() != "cpu")
            warnings.push_back(file.string() + ": unknown key '" + std::string(key.str()) +
                               "' is ignored (presets are [[cpu]] entries)");
    }
    const toml::array *entries = document["cpu"].as_array();
    if (entries == nullptr || entries->empty())
        throw std::runtime_error(file.string() + " has no [[cpu]] entries");
    std::vector<CpuPreset> presets = presets_;
    std::set<std::string> ids_in_file;
    for (std::size_t index = 0; index < entries->size(); ++index)
    {
        const toml::table *entry = (*entries)[index].as_table();
        if (entry == nullptr)
            throw std::runtime_error(entry_label(file, index, {}) + " is not a table");
        CpuPreset preset = read_preset(*entry, file, index, origin);
        const std::string label = entry_label(file, index, preset.id);
        warn_unknown_keys(*entry, label, warnings);
        if (!ids_in_file.insert(preset.id).second)
            throw std::runtime_error(label + ": the ID is defined twice in this file");
        const auto existing = std::ranges::find(presets, preset.id, &CpuPreset::id);
        if (existing == presets.end())
        {
            presets.push_back(std::move(preset));
        }
        else if (existing->origin == CpuPresetOrigin::Builtin && origin == CpuPresetOrigin::User)
        {
            warnings.push_back("CPU preset " + preset.id + " from " + file.string() +
                               " replaces the shipped one");
            *existing = std::move(preset);
        }
        else
        {
            throw std::runtime_error(label + ": the ID is already defined in " +
                                     existing->source.string());
        }
    }
    presets_ = std::move(presets);
    warnings_.insert(warnings_.end(), warnings.begin(), warnings.end());
}

void CpuPresetCatalog::add_path(const std::filesystem::path &path, CpuPresetOrigin origin)
{
    std::error_code error;
    if (std::filesystem::is_directory(path, error))
    {
        std::vector<std::filesystem::path> files;
        std::filesystem::directory_iterator entry(path, error);
        for (; !error && entry != std::filesystem::directory_iterator(); entry.increment(error))
        {
            std::error_code type_error;
            if (entry->path().extension() == ".toml" && entry->is_regular_file(type_error))
                files.push_back(entry->path());
        }
        if (error)
            throw std::runtime_error("Unable to list CPU presets in " + path.string() + ": " +
                                     error.message());
        std::ranges::sort(files);
        for (const std::filesystem::path &file : files)
            add_file(file, origin);
        return;
    }
    if (!std::filesystem::is_regular_file(path, error))
        throw std::runtime_error("CPU preset path " + path.string() +
                                 " is not a file or directory");
    add_file(path, origin);
}

const CpuPreset *CpuPresetCatalog::find(std::string_view id) const
{
    const auto found = std::ranges::find(presets_, id, &CpuPreset::id);
    return found == presets_.end() ? nullptr : &*found;
}

const std::vector<CpuPreset> &CpuPresetCatalog::presets() const
{
    return presets_;
}

const std::vector<std::string> &CpuPresetCatalog::warnings() const
{
    return warnings_;
}

void CpuPresetCatalog::add_warning(std::string warning)
{
    warnings_.push_back(std::move(warning));
}

CpuPresetCatalog load_cpu_presets(const DistroConfig &config)
{
    CpuPresetCatalog catalog;
    const std::filesystem::path shipped = locate_rules_directory(std::string(kCpuPresetDirectory));
    std::error_code error;
    if (std::filesystem::is_directory(shipped, error))
    {
        catalog.add_path(shipped, CpuPresetOrigin::Builtin);
    }
    else
    {
        catalog.add_warning("The shipped CPU presets (" + std::string(kCpuPresetDirectory) +
                            ") were not found; only those of [distro].cpu_preset_paths are "
                            "available");
    }
    for (const std::string &path : config.cpu_preset_paths)
        catalog.add_path(path, CpuPresetOrigin::User);
    return catalog;
}

const CpuPreset *resolve_target_cpu(const DistroConfig &config, const CpuPresetCatalog &catalog)
{
    if (config.target_cpu.empty())
        return nullptr;
    const CpuPreset *preset = catalog.find(config.target_cpu);
    if (preset == nullptr)
        throw std::runtime_error("[distro].target_cpu '" + config.target_cpu +
                                 "' is not a known CPU preset (docs/cpu-presets.md); add its "
                                 "file with [distro].cpu_preset_paths");
    if (!preset->supports_arch(config.target_arch))
        throw std::runtime_error("CPU preset " + preset->id + " (" + preset->name +
                                 ") does not run target_arch '" + config.target_arch +
                                 "'; it runs " + join_names(preset->archs));
    return preset;
}
} // namespace alfs::core
