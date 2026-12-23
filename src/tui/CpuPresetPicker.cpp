#include "alfs/tui/CpuPresetPicker.hpp"

#include "alfs/core/ArchRules.hpp"
#include "alfs/core/KernelOptions.hpp"
#include "alfs/tui/CpuPresetChoices.hpp"

#include <algorithm>
#include <climits>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::tui
{
namespace
{
/// @brief Heading of the presets whose file names no vendor.
constexpr std::string_view kNoVendor = "(no vendor)";

/// @brief Heading of the presets whose file names no family.
constexpr std::string_view kNoFamily = "(no family)";

/// @brief Text of the generic row.
constexpr std::string_view kGenericText = "(generic)  no CPU-specific flags";

/// @brief Word the generic row matches in the search.
constexpr std::string_view kGenericSearchText = "generic";

/// @brief Lowercases ASCII letters; other bytes, such as UTF-8 sequences, stay.
/// @param text Text to convert.
/// @return Lowercase copy.
/// @throws None.
std::string lowercase(std::string_view text)
{
    std::string lower(text);
    for (char &character : lower)
    {
        if (character >= 'A' && character <= 'Z')
            character = static_cast<char>(character - 'A' + 'a');
    }
    return lower;
}

/// @brief Splits a search text into lowercase words.
/// @param filter Typed text.
/// @return Words without blanks; empty for a blank text.
/// @throws None.
std::vector<std::string> search_words(std::string_view filter)
{
    std::vector<std::string> words;
    constexpr std::string_view kBlanks = " \t\r\n";
    std::size_t start = filter.find_first_not_of(kBlanks);
    while (start != std::string_view::npos)
    {
        const std::size_t end = filter.find_first_of(kBlanks, start);
        words.push_back(
            lowercase(filter.substr(start, end == std::string_view::npos ? end : end - start)));
        start = end == std::string_view::npos ? end : filter.find_first_not_of(kBlanks, end);
    }
    return words;
}

/// @brief Tells whether every search word occurs in a text.
/// @param text Lowercase text to search.
/// @param words Lowercase words; none matches every text.
/// @return True when each word is a substring of @p text.
/// @throws None.
bool matches_words(std::string_view text, const std::vector<std::string> &words)
{
    return std::ranges::all_of(words, [text](const std::string &word)
                               { return text.find(word) != std::string_view::npos; });
}

/// @brief Builds the text the search looks in for a preset.
/// @param preset Preset.
/// @return Lowercase ID, name, vendor, family, `march`, and year, one per line, so a word
///         never matches across two of them.
/// @throws None.
std::string preset_search_text(const core::CpuPreset &preset)
{
    std::string text = preset.id + '\n' + preset.name + '\n' + preset.vendor + '\n' +
                       preset.family + '\n' + preset.march;
    if (preset.year > 0)
        text += '\n' + std::to_string(preset.year);
    return lowercase(text);
}

/// @brief Orders a year for sorting: known years first, oldest first.
/// @param year Year, or 0 when unknown.
/// @return @p year, or INT_MAX for an unknown year.
/// @throws None.
int year_rank(int year)
{
    return year > 0 ? year : INT_MAX;
}

/// @brief Orders a vendor group: `Generic` first, named vendors by name, no vendor last.
/// @param key Lowercase vendor.
/// @return 0 for `generic`, 1 for another named vendor, 2 for no vendor.
/// @throws None.
int vendor_rank(std::string_view key)
{
    if (key == "generic")
        return 0;
    return key.empty() ? 2 : 1;
}

/// @brief Joins texts with a separator, leaving out empty ones.
/// @param parts Texts in order.
/// @param separator Text put between two parts.
/// @return The joined text.
/// @throws None.
std::string join_parts(const std::vector<std::string> &parts, std::string_view separator)
{
    std::string joined;
    for (const std::string &part : parts)
    {
        if (part.empty())
            continue;
        if (!joined.empty())
            joined += separator;
        joined += part;
    }
    return joined;
}

/// @brief Names a heading with the number of presets under it.
/// @param name Vendor or family.
/// @param count Listed presets.
/// @return `<name> (<count>)`.
/// @throws None.
std::string heading_text(std::string_view name, std::size_t count)
{
    return std::string(name) + " (" + std::to_string(count) + ")";
}

/// @brief Appends the target architecture lines of a CPU's details.
///
/// @param lines Details to extend.
/// @param cpu Highlighted preset, or nullptr for the generic processor.
/// @param context Edited profile and architecture.
/// @throws None.
void append_arch_lines(std::vector<CpuDetailLine> &lines, const core::CpuPreset *cpu,
                       const CpuDetailContext &context)
{
    const std::string arch = arch_for_cpu(cpu, context.target_arch);
    if (cpu != nullptr)
    {
        std::string runs;
        for (const std::string &name : cpu->archs)
            runs += (runs.empty() ? "" : ", ") + name;
        if (cpu->archs.size() > 1)
            runs += " (" + cpu->archs.front() + " preferred)";
        lines.push_back({.label = "Runs", .text = runs});
    }
    lines.push_back({.label = "Architecture",
                     .text = arch == context.target_arch
                                 ? "stays " + arch
                                 : "becomes " + arch + " (now " + context.target_arch + ")"});
    if (const std::string problem = core::target_arch_problem(context.profile, arch);
        !problem.empty())
        lines.push_back({.text = "⚠ " + problem, .tone = CpuDetailTone::Warning});
}

/// @brief Appends the processor family the plan's kernel gets with a CPU.
///
/// @details A 32-bit x86 kernel gets the preset's `kernel_cpu`, else the architecture's
/// default (core::kernel_cpu_family()). The plan leaves the processor family of any other
/// kernel unchanged, so a preset's family is then named only for its 32-bit kernel.
///
/// @param lines Details to extend.
/// @param cpu Highlighted preset, or nullptr for the generic processor.
/// @param context Edited architecture.
/// @throws None.
void append_kernel_cpu_line(std::vector<CpuDetailLine> &lines, const core::CpuPreset *cpu,
                            const CpuDetailContext &context)
{
    const std::string arch = arch_for_cpu(cpu, context.target_arch);
    const std::string preset_family = cpu != nullptr ? cpu->kernel_cpu : std::string();
    if (const std::string family = core::kernel_cpu_family(arch, preset_family); !family.empty())
    {
        lines.push_back(
            {.label = "Kernel CPU",
             .text = preset_family.empty() ? family + " (default for " + arch + ")" : family});
        return;
    }
    std::string text = "unchanged (" + arch + " kernel)";
    if (!preset_family.empty())
        text += "; " + preset_family + " for a 32-bit kernel";
    lines.push_back({.label = "Kernel CPU", .text = std::move(text), .tone = CpuDetailTone::Dim});
}

/// @brief Appends the optimization lines of a CPU's details: the preset, the CFLAGS and
///        RUSTFLAGS it gives with the CPU, and cpu_optimization_note().
///
/// @param lines Details to extend.
/// @param cpu Highlighted preset, or nullptr for the generic processor.
/// @param context Selected optimization preset and custom flags.
/// @throws None.
void append_optimization_lines(std::vector<CpuDetailLine> &lines, const core::CpuPreset *cpu,
                               const CpuDetailContext &context)
{
    lines.push_back({.label = "Optimization", .text = context.optimize_preset});
    core::DistroConfig config;
    config.optimize_preset = context.optimize_preset;
    config.cflags = context.custom_flags.cflags;
    config.cxxflags = context.custom_flags.cxxflags;
    config.ldflags = context.custom_flags.ldflags;
    config.rustflags = context.custom_flags.rustflags;
    try
    {
        const core::OptimizationFlags flags = menu_optimization_flags(config, cpu);
        lines.push_back({.label = "CFLAGS",
                         .text = flags.cflags.empty() ? "(the book's flags)" : flags.cflags});
        lines.push_back({.label = "RUSTFLAGS",
                         .text = flags.rustflags.empty() ? "(the book's flags)" : flags.rustflags});
    }
    catch (const std::exception &error)
    {
        lines.push_back({.text = std::string("⚠ ") + error.what(), .tone = CpuDetailTone::Warning});
    }
    if (const std::string note = cpu_optimization_note(cpu, context.optimize_preset); !note.empty())
        lines.push_back(
            {.text = note,
             .tone = note.starts_with("⚠") ? CpuDetailTone::Warning : CpuDetailTone::Dim});
}

/// @brief Appends a preset's instruction-set extensions and whether this host has them.
///
/// @param lines Details to extend.
/// @param cpu Highlighted preset.
/// @param host_flags Flags of this host's processor; empty when unknown.
/// @throws None.
void append_isa_lines(std::vector<CpuDetailLine> &lines, const core::CpuPreset &cpu,
                      const std::set<std::string> &host_flags)
{
    std::string isa;
    for (const std::string &extension : cpu.isa)
        isa += (isa.empty() ? "" : " ") + extension;
    lines.push_back({.label = "ISA",
                     .text = isa.empty() ? "none listed" : isa,
                     .tone = isa.empty() ? CpuDetailTone::Dim : CpuDetailTone::Normal});
    if (cpu.isa.empty())
        return;
    if (host_flags.empty())
    {
        lines.push_back({.label = "This host",
                         .text = "unknown: /proc/cpuinfo lists no processor flags",
                         .tone = CpuDetailTone::Dim});
        return;
    }
    const std::vector<std::string> missing = core::missing_cpu_features(cpu, host_flags);
    if (missing.empty())
    {
        lines.push_back({.label = "This host",
                         .text = "✓ has all " + std::to_string(cpu.isa.size()) + " extensions",
                         .tone = CpuDetailTone::Good});
        return;
    }
    std::string names;
    for (const std::string &extension : missing)
        names += (names.empty() ? "" : ", ") + extension;
    lines.push_back({.label = "This host",
                     .text = "⚠ lacks " + std::to_string(missing.size()) + " of " +
                             std::to_string(cpu.isa.size()) + ": " + names,
                     .tone = CpuDetailTone::Warning});
    lines.push_back({.text = "A build runs the programs it compiles (configure checks, test "
                             "suites), so building for this CPU would fail on this host.",
                     .tone = CpuDetailTone::Warning});
}
} // namespace

CpuPresetPicker::CpuPresetPicker(std::vector<core::CpuPreset> presets,
                                 std::set<std::string> replaced_ids, std::string_view current)
    : presets_(std::move(presets))
    , replaced_ids_(std::move(replaced_ids))
    , current_(current)
{
    search_texts_.reserve(presets_.size());
    for (const core::CpuPreset &preset : presets_)
        search_texts_.push_back(preset_search_text(preset));
    group_presets();
    rebuild();
}

/// @brief Groups the presets by vendor and family and puts the groups in display order.
///
/// @details Groups are keyed by the lowercase vendor and family; their headings keep the
/// spelling of their first preset. The stable sorts keep the catalog order for ties.
///
/// @throws None.
void CpuPresetPicker::group_presets()
{
    for (std::size_t index = 0; index < presets_.size(); ++index)
    {
        const core::CpuPreset &preset = presets_[index];
        const std::string vendor_key = lowercase(preset.vendor);
        auto vendor = std::ranges::find(vendors_, vendor_key, &Vendor::key);
        if (vendor == vendors_.end())
        {
            vendors_.push_back(
                {.name = preset.vendor.empty() ? std::string(kNoVendor) : preset.vendor,
                 .key = vendor_key,
                 .families = {}});
            vendor = std::prev(vendors_.end());
        }
        const std::string family_key = lowercase(preset.family);
        auto family = std::ranges::find(vendor->families, family_key, &Family::key);
        if (family == vendor->families.end())
        {
            vendor->families.push_back(
                {.name = preset.family.empty() ? std::string(kNoFamily) : preset.family,
                 .key = family_key,
                 .presets = {}});
            family = std::prev(vendor->families.end());
        }
        family->presets.push_back(index);
    }
    const auto preset_year = [this](std::size_t index)
    {
        return year_rank(presets_[index].year);
    };
    for (Vendor &vendor : vendors_)
    {
        for (Family &family : vendor.families)
            std::ranges::stable_sort(family.presets, {}, preset_year);
        // Named families first; then a family's place is the year of its oldest preset,
        // which the sort above put first.
        std::ranges::stable_sort(
            vendor.families, {}, [&](const Family &family)
            { return std::pair(family.key.empty(), preset_year(family.presets.front())); });
    }
    std::ranges::stable_sort(vendors_,
                             [](const Vendor &left, const Vendor &right)
                             {
                                 const int left_rank = vendor_rank(left.key);
                                 const int right_rank = vendor_rank(right.key);
                                 if (left_rank != right_rank)
                                     return left_rank < right_rank;
                                 return left.key < right.key;
                             });
}

/// @brief Recomputes the rows for the search text and restores the highlight.
///
/// @throws None.
void CpuPresetPicker::rebuild()
{
    const std::optional<std::string> keep =
        highlighted_ ? row_value(rows_.at(*highlighted_)) : std::optional<std::string>(current_);
    const std::vector<std::string> words = search_words(filter_);
    rows_.clear();
    matches_ = 0;
    if (matches_words(kGenericSearchText, words))
        rows_.push_back({.kind = CpuPickerRowKind::Generic,
                         .text = std::string(kGenericText),
                         .current = current_.empty()});
    for (const Vendor &vendor : vendors_)
    {
        std::vector<std::pair<const Family *, std::vector<std::size_t>>> listed;
        std::size_t vendor_matches = 0;
        for (const Family &family : vendor.families)
        {
            std::vector<std::size_t> hits;
            std::ranges::copy_if(family.presets, std::back_inserter(hits), [&](std::size_t index)
                                 { return matches_words(search_texts_[index], words); });
            vendor_matches += hits.size();
            if (!hits.empty())
                listed.emplace_back(&family, std::move(hits));
        }
        if (vendor_matches == 0)
            continue;
        rows_.push_back(
            {.kind = CpuPickerRowKind::Vendor, .text = heading_text(vendor.name, vendor_matches)});
        for (const auto &[family, hits] : listed)
        {
            rows_.push_back({.kind = CpuPickerRowKind::Family,
                             .text = heading_text(family->name, hits.size())});
            for (const std::size_t index : hits)
                rows_.push_back(preset_row(index));
        }
        matches_ += vendor_matches;
    }
    if (rows_.empty())
        rows_.push_back(
            {.kind = CpuPickerRowKind::Note, .text = "No CPU preset matches '" + filter_ + "'"});
    highlighted_.reset();
    const std::vector<std::size_t> pickable = pickable_rows();
    if (keep)
    {
        const auto kept = std::ranges::find_if(pickable, [&](std::size_t row)
                                               { return row_value(rows_[row]) == *keep; });
        if (kept != pickable.end())
            highlighted_ = *kept;
    }
    if (!highlighted_ && !pickable.empty())
        highlighted_ = pickable.front();
}

/// @brief Builds the row of a preset.
///
/// @param index Index into presets_.
/// @return Preset row with its year, architectures, and origin mark.
/// @throws None.
CpuPickerRow CpuPresetPicker::preset_row(std::size_t index) const
{
    const core::CpuPreset &preset = presets_[index];
    std::string archs;
    for (const std::string &arch : preset.archs)
        archs += (archs.empty() ? "" : "/") + arch;
    std::string mark;
    if (preset.origin == core::CpuPresetOrigin::User)
    {
        mark = "user: " + preset.source.filename().string();
        if (replaces_shipped(preset))
            mark += ", replaces shipped";
    }
    return {.kind = CpuPickerRowKind::Preset,
            .text = preset.name,
            .year = preset.year > 0 ? std::to_string(preset.year) : std::string(),
            .archs = std::move(archs),
            .mark = std::move(mark),
            .current = preset.id == current_,
            .preset = index};
}

/// @brief Returns the value a row stores when picked.
///
/// @param row Row of rows_.
/// @return The preset's ID, an empty string for the generic row, nothing for other rows.
/// @throws None.
std::optional<std::string> CpuPresetPicker::row_value(const CpuPickerRow &row) const
{
    switch (row.kind)
    {
    case CpuPickerRowKind::Generic:
        return std::string();
    case CpuPickerRowKind::Preset:
        return presets_[row.preset].id;
    case CpuPickerRowKind::Vendor:
    case CpuPickerRowKind::Family:
    case CpuPickerRowKind::Note:
        break;
    }
    return std::nullopt;
}

/// @brief Lists the rows the highlight can move to.
///
/// @return Indexes into rows_ of the generic row and the presets, in order.
/// @throws None.
std::vector<std::size_t> CpuPresetPicker::pickable_rows() const
{
    std::vector<std::size_t> pickable;
    for (std::size_t index = 0; index < rows_.size(); ++index)
    {
        if (row_value(rows_[index]))
            pickable.push_back(index);
    }
    return pickable;
}

void CpuPresetPicker::set_filter(std::string_view filter)
{
    if (filter == filter_)
        return;
    filter_ = filter;
    rebuild();
}

const std::string &CpuPresetPicker::filter() const
{
    return filter_;
}

const std::vector<CpuPickerRow> &CpuPresetPicker::rows() const
{
    return rows_;
}

std::optional<std::size_t> CpuPresetPicker::highlighted_row() const
{
    return highlighted_;
}

void CpuPresetPicker::move_highlight(int steps)
{
    const std::vector<std::size_t> pickable = pickable_rows();
    if (pickable.empty() || !highlighted_)
        return;
    const auto position = std::ranges::find(pickable, *highlighted_);
    const auto current = static_cast<long long>(position - pickable.begin());
    const long long last = static_cast<long long>(pickable.size()) - 1;
    const long long target = std::clamp(current + steps, 0LL, last);
    highlighted_ = pickable[static_cast<std::size_t>(target)];
}

void CpuPresetPicker::highlight_edge(bool last)
{
    const std::vector<std::size_t> pickable = pickable_rows();
    if (!pickable.empty())
        highlighted_ = last ? pickable.back() : pickable.front();
}

std::optional<std::string> CpuPresetPicker::highlighted_value() const
{
    if (!highlighted_)
        return std::nullopt;
    return row_value(rows_.at(*highlighted_));
}

const core::CpuPreset *CpuPresetPicker::highlighted_preset() const
{
    if (!highlighted_ || rows_.at(*highlighted_).kind != CpuPickerRowKind::Preset)
        return nullptr;
    return &presets_.at(rows_.at(*highlighted_).preset);
}

bool CpuPresetPicker::replaces_shipped(const core::CpuPreset &preset) const
{
    return preset.origin == core::CpuPresetOrigin::User && replaced_ids_.contains(preset.id);
}

std::size_t CpuPresetPicker::match_count() const
{
    return matches_;
}

const std::vector<core::CpuPreset> &CpuPresetPicker::presets() const
{
    return presets_;
}

std::vector<CpuDetailLine> cpu_preset_details(const core::CpuPreset *cpu, bool replaces_shipped,
                                              const CpuDetailContext &context)
{
    std::vector<CpuDetailLine> lines;
    if (cpu == nullptr)
    {
        lines.push_back({.text = "(generic)", .tone = CpuDetailTone::Title});
        lines.push_back({.text = "No target CPU: the compiler's defaults for the target "
                                 "architecture, no -march flags.",
                         .tone = CpuDetailTone::Dim});
        append_arch_lines(lines, nullptr, context);
        append_kernel_cpu_line(lines, nullptr, context);
        append_optimization_lines(lines, nullptr, context);
        return lines;
    }
    lines.push_back({.text = cpu->name, .tone = CpuDetailTone::Title});
    lines.push_back({.text = join_parts({cpu->id, join_parts({cpu->vendor, cpu->family}, " "),
                                         cpu->year > 0 ? std::to_string(cpu->year) : std::string()},
                                        " · "),
                     .tone = CpuDetailTone::Dim});
    append_arch_lines(lines, cpu, context);
    lines.push_back({.label = "GCC flags", .text = cpu->compiler_flags()});
    if (cpu->rust_target_cpu() != cpu->march)
        lines.push_back({.label = "LLVM CPU", .text = cpu->rust_target_cpu()});
    append_kernel_cpu_line(lines, cpu, context);
    append_optimization_lines(lines, cpu, context);
    append_isa_lines(lines, *cpu, context.host_flags);
    std::string origin = cpu->origin == core::CpuPresetOrigin::User ? "user preset" : "shipped";
    if (replaces_shipped)
        origin += ", replaces the shipped one";
    lines.push_back({.label = "File",
                     .text = cpu->source.string() + " (" + origin + ")",
                     .tone = CpuDetailTone::Dim});
    return lines;
}

std::set<std::string> read_host_cpu_flags(const std::filesystem::path &cpuinfo)
{
    std::ifstream file(cpuinfo);
    std::string line;
    while (std::getline(file, line))
    {
        std::set<std::string> flags = core::cpuinfo_flags(line);
        if (!flags.empty())
            return flags;
    }
    return {};
}
} // namespace alfs::tui
