#include "alfs/core/ArchRules.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/CpuPreset.hpp"
#include "alfs/tui/CpuPresetChoices.hpp"
#include "alfs/tui/CpuPresetPicker.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;
namespace core = alfs::core;
using alfs::tui::CpuDetailContext;
using alfs::tui::CpuDetailLine;
using alfs::tui::CpuDetailTone;
using alfs::tui::CpuPickerRow;
using alfs::tui::CpuPickerRowKind;
using alfs::tui::CpuPresetPicker;
using alfs::tui::MenuCpuPresets;

/// @brief Removes the ` (<count>)` suffix of a heading.
/// @param heading Vendor or family heading.
/// @return The name alone.
/// @throws None.
std::string heading_name(const std::string &heading)
{
    return heading.substr(0, heading.rfind(" ("));
}

/// @brief Lists the names of the headings of one kind, in display order.
/// @param picker Picker to read.
/// @param kind Vendor or Family.
/// @return Heading names without their counts.
/// @throws None.
std::vector<std::string> headings(const CpuPresetPicker &picker, CpuPickerRowKind kind)
{
    std::vector<std::string> names;
    for (const CpuPickerRow &row : picker.rows())
    {
        if (row.kind == kind)
            names.push_back(heading_name(row.text));
    }
    return names;
}

/// @brief Lists the IDs of the listed presets in display order.
/// @param picker Picker to read.
/// @return Preset IDs.
/// @throws None.
std::vector<std::string> listed_ids(const CpuPresetPicker &picker)
{
    std::vector<std::string> ids;
    for (const CpuPickerRow &row : picker.rows())
    {
        if (row.kind == CpuPickerRowKind::Preset)
            ids.push_back(picker.presets().at(row.preset).id);
    }
    return ids;
}

/// @brief Lists the IDs of one family's presets, in display order.
/// @param picker Picker to read.
/// @param vendor Vendor heading name.
/// @param family Family heading name.
/// @return Preset IDs under that family.
/// @throws None.
std::vector<std::string> family_ids(const CpuPresetPicker &picker, std::string_view vendor,
                                    std::string_view family)
{
    std::vector<std::string> ids;
    std::string current_vendor;
    std::string current_family;
    for (const CpuPickerRow &row : picker.rows())
    {
        if (row.kind == CpuPickerRowKind::Vendor)
            current_vendor = heading_name(row.text);
        else if (row.kind == CpuPickerRowKind::Family)
            current_family = heading_name(row.text);
        else if (row.kind == CpuPickerRowKind::Preset && current_vendor == vendor &&
                 current_family == family)
            ids.push_back(picker.presets().at(row.preset).id);
    }
    return ids;
}

/// @brief Finds the row of a preset.
/// @param picker Picker to read.
/// @param id Preset ID.
/// @return The row, or nullptr when the preset is not listed.
/// @throws None.
const CpuPickerRow *find_row(const CpuPresetPicker &picker, std::string_view id)
{
    const auto found = std::ranges::find_if(picker.rows(),
                                            [&](const CpuPickerRow &row)
                                            {
                                                return row.kind == CpuPickerRowKind::Preset &&
                                                       picker.presets().at(row.preset).id == id;
                                            });
    return found == picker.rows().end() ? nullptr : &*found;
}

/// @brief Finds the first details line with a label.
/// @param lines Details.
/// @param label Label to look for.
/// @return The line, or nullptr.
/// @throws None.
const CpuDetailLine *find_line(const std::vector<CpuDetailLine> &lines, std::string_view label)
{
    const auto found =
        std::ranges::find_if(lines, [&](const CpuDetailLine &line) { return line.label == label; });
    return found == lines.end() ? nullptr : &*found;
}

/// @brief Tells whether a details line has a text.
/// @param lines Details.
/// @param text Exact text.
/// @param tone Expected tone.
/// @return True when such a line exists.
/// @throws None.
bool has_text(const std::vector<CpuDetailLine> &lines, std::string_view text, CpuDetailTone tone)
{
    return std::ranges::any_of(lines, [&](const CpuDetailLine &line)
                               { return line.text == text && line.tone == tone; });
}

/// @brief Counts the shipped presets of a vendor.
/// @param catalog Presets.
/// @param vendor Vendor as the files spell it.
/// @return Number of presets.
/// @throws None.
std::size_t vendor_count(const core::CpuPresetCatalog &catalog, std::string_view vendor)
{
    return static_cast<std::size_t>(
        std::ranges::count(catalog.presets(), vendor, &core::CpuPreset::vendor));
}

/// @brief Checks the groups, their order, and the highlight of the shipped presets.
/// @throws std::runtime_error If a check fails.
void test_shipped_grouping()
{
    const MenuCpuPresets presets = alfs::tui::load_menu_cpu_presets({});
    require(presets.error.empty() && presets.replaced_ids.empty(),
            "the shipped presets load without user presets: " + presets.error);
    const CpuPresetPicker picker(presets.catalog.presets(), presets.replaced_ids, "");
    const std::vector<CpuPickerRow> &rows = picker.rows();
    require(!rows.empty() && rows.front().kind == CpuPickerRowKind::Generic && rows.front().current,
            "the generic row comes first and is current without a target CPU");
    require(picker.highlighted_row() == 0 && picker.highlighted_value() == std::string(),
            "the generic row is highlighted without a target CPU");
    require(headings(picker, CpuPickerRowKind::Vendor) ==
                std::vector<std::string>{"Generic", "AMD", "Intel"},
            "Generic comes first, then the vendors by name");
    for (const CpuPickerRow &row : rows)
    {
        if (row.kind != CpuPickerRowKind::Vendor)
            continue;
        const std::string vendor = heading_name(row.text);
        require(row.text ==
                    vendor + " (" + std::to_string(vendor_count(presets.catalog, vendor)) + ")",
                "a vendor heading counts its presets: " + row.text);
    }
    std::vector<std::string> ids = listed_ids(picker);
    require(ids.size() == presets.catalog.presets().size() &&
                picker.match_count() == presets.catalog.presets().size(),
            "every preset is listed once");
    std::ranges::sort(ids);
    require(std::ranges::adjacent_find(ids) == ids.end(), "no preset is listed twice");

    const std::vector<std::string> families = headings(picker, CpuPickerRowKind::Family);
    require(families.size() >= 6 && families[0] == "x86-64 psABI level" && families[1] == "i686" &&
                families[2] == "i586",
            "families without years keep the order of the file");
    require(family_ids(picker, "Generic", "x86-64 psABI level") ==
                std::vector<std::string>{"x86-64-v1", "x86-64-v2", "x86-64-v3", "x86-64-v4"},
            "presets without years keep the order of the file");
    const auto intel = std::ranges::find(families, "P5");
    require(intel != families.end() && std::next(intel) != families.end() &&
                *std::next(intel) == "P6" && *std::next(intel, 2) == "NetBurst",
            "Intel's families start with the Pentium's, ordered by year");
    require(family_ids(picker, "Intel", "P5") ==
                std::vector<std::string>{"intel-pentium", "intel-pentium-mmx"},
            "a family lists its presets by year");
    require(family_ids(picker, "AMD", "K5") == std::vector<std::string>{"amd-k5"} &&
                headings(picker, CpuPickerRowKind::Family)[3] == "K5",
            "AMD's families start with the K5");

    // Years never go back within a family, and a family's first year never goes back
    // within a vendor (the shipped presets all have years except the generic ones).
    int family_year = 0;
    int previous_first_year = 0;
    bool first_in_family = false;
    for (const CpuPickerRow &row : rows)
    {
        if (row.kind == CpuPickerRowKind::Vendor)
            previous_first_year = 0;
        if (row.kind == CpuPickerRowKind::Family)
        {
            family_year = 0;
            first_in_family = true;
        }
        if (row.kind != CpuPickerRowKind::Preset || row.year.empty())
            continue;
        const int year = std::stoi(row.year);
        require(year >= family_year, "a family is ordered by year: " + row.text);
        if (first_in_family)
        {
            require(year >= previous_first_year, "families are ordered by year: " + row.text);
            previous_first_year = year;
            first_in_family = false;
        }
        family_year = year;
    }
    const CpuPickerRow *northwood = find_row(picker, "intel-pentium4-northwood");
    require(northwood != nullptr && northwood->year == "2002" && northwood->archs == "i686" &&
                northwood->mark.empty() && !northwood->current,
            "a shipped preset row shows its year and architectures without a mark");
    const CpuPickerRow *haswell = find_row(picker, "intel-haswell");
    require(haswell != nullptr && haswell->archs == "x86_64/i686",
            "the architectures are listed with the preferred one first");
}

/// @brief Writes the user presets of the tests: one joining a shipped group with a
///        lowercase vendor, one replacing a shipped preset, a new vendor, and one without
///        vendor, family, or year.
/// @param file File to write.
/// @throws std::runtime_error If the file cannot be written.
void write_user_presets(const std::filesystem::path &file)
{
    std::ofstream out(file);
    out << "[[cpu]]\nid = \"my-northwood-tuned\"\nname = \"Pentium 4 (Northwood, tuned)\"\n"
           "vendor = \"intel\"\nfamily = \"netburst\"\nyear = 2001\narchs = [\"i686\"]\n"
           "isa = [\"mmx\", \"sse\", \"sse2\"]\nmarch = \"pentium4\"\nmtune = \"generic\"\n"
           "extra_flags = \"-mfpmath=sse\"\nllvm_cpu = \"pentium-m\"\n\n"
           "[[cpu]]\nid = \"intel-pentium3\"\nname = \"Pentium III (mine)\"\nvendor = \"Intel\"\n"
           "family = \"P6\"\nyear = 1999\narchs = [\"i686\"]\nmarch = \"pentium3\"\n\n"
           "[[cpu]]\nid = \"via-c3\"\nname = \"C3 (Nehemiah)\"\nvendor = \"VIA\"\n"
           "family = \"C3\"\nyear = 2003\narchs = [\"i686\"]\nmarch = \"c3-2\"\n\n"
           "[[cpu]]\nid = \"my-box\"\nname = \"My box\"\narchs = [\"x86_64\"]\n"
           "march = \"x86-64-v2\"\n";
    if (!out.flush())
        throw std::runtime_error("cannot write " + file.string());
}

/// @brief Checks how user presets are grouped and marked.
/// @throws std::runtime_error If a check fails.
void test_user_presets()
{
    const alfs::test::TempDir directory("alfs-cpu-picker");
    write_user_presets(directory / "mine.toml");
    const MenuCpuPresets presets =
        alfs::tui::load_menu_cpu_presets({(directory / "mine.toml").string()});
    require(presets.error.empty(), "the user presets load: " + presets.error);
    require(presets.replaced_ids == std::set<std::string>{"intel-pentium3"},
            "only the preset with a shipped ID replaces one");
    const CpuPresetPicker picker(presets.catalog.presets(), presets.replaced_ids,
                                 "my-northwood-tuned");
    require(headings(picker, CpuPickerRowKind::Vendor) ==
                std::vector<std::string>{"Generic", "AMD", "Intel", "VIA", "(no vendor)"},
            "a lowercase vendor joins its group, a new one is sorted in, none comes last");
    const std::vector<std::string> netburst = family_ids(picker, "Intel", "NetBurst");
    require(netburst.size() >= 3 && netburst[0] == "intel-pentium4-willamette" &&
                netburst[1] == "my-northwood-tuned" && netburst[2] == "intel-pentium4-northwood",
            "a user preset joins its family in year order, whatever the case of its family");
    require(family_ids(picker, "(no vendor)", "(no family)") == std::vector<std::string>{"my-box"},
            "a preset without vendor and family is listed under placeholders");

    const CpuPickerRow *tuned = find_row(picker, "my-northwood-tuned");
    require(tuned != nullptr && tuned->mark == "user: mine.toml" && tuned->current,
            "a user preset is marked with its file and the current one is marked");
    const CpuPickerRow *replacing = find_row(picker, "intel-pentium3");
    require(replacing != nullptr && replacing->mark == "user: mine.toml, replaces shipped" &&
                replacing->text == "Pentium III (mine)",
            "a user preset replacing a shipped one is marked as such: " +
                (replacing == nullptr ? std::string() : replacing->mark));
    require(picker.rows().front().kind == CpuPickerRowKind::Generic &&
                !picker.rows().front().current,
            "the generic row is not current with a target CPU");
    require(picker.highlighted_preset() != nullptr &&
                picker.highlighted_preset()->id == "my-northwood-tuned",
            "the current target CPU is highlighted");
    require(picker.replaces_shipped(*presets.catalog.find("intel-pentium3")) &&
                !picker.replaces_shipped(*presets.catalog.find("my-northwood-tuned")) &&
                !picker.replaces_shipped(*presets.catalog.find("intel-pentium2")),
            "replaces_shipped names only the replacing user preset");
}

/// @brief Checks the type-to-filter search and the highlight movement.
/// @throws std::runtime_error If a check fails.
void test_filter_and_highlight()
{
    const MenuCpuPresets presets = alfs::tui::load_menu_cpu_presets({});
    CpuPresetPicker picker(presets.catalog.presets(), {}, "intel-pentium4-northwood");
    require(picker.highlighted_preset() != nullptr &&
                picker.highlighted_preset()->id == "intel-pentium4-northwood",
            "the current CPU is highlighted when the picker opens");

    picker.set_filter("  NORTHWOOD ");
    require(picker.rows().size() == 3 && picker.rows()[0].text == "Intel (1)" &&
                picker.rows()[1].text == "NetBurst (1)" && picker.match_count() == 1 &&
                picker.highlighted_row() == 2,
            "the search ignores case and blanks and keeps the headings of the match");
    picker.set_filter("zen4");
    require(listed_ids(picker) == std::vector<std::string>{"amd-zen4"} &&
                picker.highlighted_value() == std::string("amd-zen4"),
            "a hidden highlight moves to the first match");
    picker.set_filter("znver");
    require(listed_ids(picker).size() == 5 && picker.highlighted_value() == std::string("amd-zen4"),
            "the search looks in march, and a listed highlight stays");
    picker.set_filter("netburst 2004");
    require(listed_ids(picker) ==
                std::vector<std::string>{"intel-pentium4-prescott", "intel-pentium4-64bit"},
            "every word must match, in the family or the year");
    picker.set_filter("generic");
    require(picker.rows().front().kind == CpuPickerRowKind::Generic &&
                picker.match_count() == vendor_count(presets.catalog, "Generic"),
            "the generic row and the Generic vendor match 'generic'");
    picker.set_filter("no-such-cpu");
    require(picker.rows().size() == 1 && picker.rows().front().kind == CpuPickerRowKind::Note &&
                picker.rows().front().text == "No CPU preset matches 'no-such-cpu'",
            "a search without matches says so");
    require(!picker.highlighted_row() && !picker.highlighted_value() &&
                picker.highlighted_preset() == nullptr && picker.match_count() == 0,
            "nothing is highlighted without matches");
    picker.move_highlight(3);
    picker.highlight_edge(true);
    require(!picker.highlighted_row(), "moving without rows does nothing");
    picker.set_filter("");
    require(picker.filter().empty() &&
                picker.highlighted_value() == std::string("intel-pentium4-northwood"),
            "clearing the search highlights the current CPU again");

    CpuPresetPicker moving(presets.catalog.presets(), {}, "intel-pentium-mmx");
    moving.move_highlight(1);
    require(moving.highlighted_value() == std::string("intel-pentium-pro"),
            "the highlight skips the family heading");
    moving.move_highlight(-1);
    require(moving.highlighted_value() == std::string("intel-pentium-mmx"),
            "the highlight moves back");
    moving.highlight_edge(false);
    require(moving.highlighted_row() == 0, "Home highlights the generic row");
    moving.move_highlight(-5);
    require(moving.highlighted_row() == 0, "the highlight stops at the first row");
    moving.move_highlight(2);
    require(moving.highlighted_value() == std::string("x86-64-v2"),
            "the highlight counts only rows that can be picked");
    moving.highlight_edge(true);
    const std::optional<std::size_t> last = moving.highlighted_row();
    require(last == moving.rows().size() - 1, "End highlights the last preset");
    moving.move_highlight(10);
    require(moving.highlighted_row() == last, "the highlight stops at the last row");

    const CpuPresetPicker unknown(presets.catalog.presets(), {}, "gone");
    require(unknown.highlighted_row() == 0 &&
                std::ranges::none_of(unknown.rows(), &CpuPickerRow::current),
            "an unknown target CPU highlights the generic row and marks no row");
}

/// @brief Finds a preset the test needs.
/// @param presets Loaded presets.
/// @param id Preset ID.
/// @return The preset.
/// @throws std::runtime_error If no preset has the ID.
const core::CpuPreset *require_preset(const MenuCpuPresets &presets, std::string_view id)
{
    const core::CpuPreset *preset = presets.catalog.find(id);
    require(preset != nullptr, "preset " + std::string(id) + " is loaded");
    return preset;
}

/// @brief Builds the details context of the `lfs` profile on x86_64 with the `safe` preset.
/// @param host_flags Processor flags of the pretended host.
/// @return Context.
/// @throws None.
CpuDetailContext lfs_context(std::set<std::string> host_flags)
{
    return {.profile = "lfs",
            .target_arch = "x86_64",
            .optimize_preset = "safe",
            .custom_flags = {},
            .host_flags = std::move(host_flags)};
}

/// @brief Checks the details of a preset: its lines, the architecture, and the MLFS warning.
/// @throws std::runtime_error If a check fails.
void test_details()
{
    const MenuCpuPresets presets = alfs::tui::load_menu_cpu_presets({});
    const core::CpuPreset *northwood = require_preset(presets, "intel-pentium4-northwood");
    CpuDetailContext context = lfs_context({northwood->isa.begin(), northwood->isa.end()});
    std::vector<CpuDetailLine> lines = alfs::tui::cpu_preset_details(northwood, false, context);
    require(lines.size() > 2 && lines[0].text == northwood->name &&
                lines[0].tone == CpuDetailTone::Title &&
                lines[1].text == "intel-pentium4-northwood · Intel NetBurst · 2002",
            "the details start with the name and the ID, vendor, family, and year");
    require(find_line(lines, "Runs") != nullptr && find_line(lines, "Runs")->text == "i686",
            "the details list the architectures");
    require(find_line(lines, "Architecture")->text == "becomes i686 (now x86_64)",
            "the details say which architecture picking the CPU leaves");
    require(std::ranges::none_of(lines, [](const CpuDetailLine &line)
                                 { return line.tone == CpuDetailTone::Warning; }),
            "a 32-bit CPU on the LFS base draws no warning");
    require(find_line(lines, "GCC flags")->text == "-march=pentium4" &&
                find_line(lines, "LLVM CPU") == nullptr,
            "the details show the compiler flags, and the LLVM name only when it differs");
    require(find_line(lines, "Optimization")->text == "safe" &&
                find_line(lines, "CFLAGS")->text == "-O2 -pipe -march=pentium4" &&
                find_line(lines, "RUSTFLAGS")->text == "-C target-cpu=pentium4 -C opt-level=2",
            "the details show the flags of the selected optimization preset");
    require(
        has_text(lines, alfs::tui::cpu_optimization_note(northwood, "safe"), CpuDetailTone::Dim),
        "the details explain what the CPU adds to the optimization preset");
    require(find_line(lines, "ISA")->text == "fpu tsc cx8 cmov mmx fxsr sse sse2",
            "the details list the instruction-set extensions");
    require(find_line(lines, "This host")->text == "✓ has all 8 extensions" &&
                find_line(lines, "This host")->tone == CpuDetailTone::Good,
            "a host with every extension passes");
    require(find_line(lines, "File")->text.ends_with("intel.toml (shipped)"),
            "the details name the preset's file: " + find_line(lines, "File")->text);

    context.profile = "blfs-mlfs";
    lines = alfs::tui::cpu_preset_details(northwood, false, context);
    require(has_text(lines, "⚠ " + core::target_arch_problem("blfs-mlfs", "i686"),
                     CpuDetailTone::Warning),
            "a 32-bit-only CPU warns on the MLFS base before it is picked");
    const core::CpuPreset *haswell = require_preset(presets, "intel-haswell");
    lines = alfs::tui::cpu_preset_details(haswell, false, context);
    require(find_line(lines, "Architecture")->text == "stays x86_64" &&
                std::ranges::none_of(lines, [](const CpuDetailLine &line)
                                     { return line.text.find("LFS base") != std::string::npos; }),
            "a CPU that runs the edited architecture keeps it without the profile warning");
    require(find_line(lines, "Runs")->text == "x86_64, i686 (x86_64 preferred)",
            "the preferred architecture is named");
}

/// @brief Checks the kernel line of the details: the preset's `kernel_cpu`, the 32-bit
///        default without one, and an x86_64 kernel that keeps its processor settings.
/// @throws std::runtime_error If a check fails.
void test_kernel_cpu_details()
{
    const MenuCpuPresets presets = alfs::tui::load_menu_cpu_presets({});
    const core::CpuPreset *northwood = require_preset(presets, "intel-pentium4-northwood");
    CpuDetailContext context = lfs_context({});
    std::vector<CpuDetailLine> lines = alfs::tui::cpu_preset_details(northwood, false, context);
    const CpuDetailLine *kernel = find_line(lines, "Kernel CPU");
    require(kernel != nullptr && kernel->text == "MPENTIUM4" &&
                kernel->tone == CpuDetailTone::Normal,
            "a 32-bit CPU names the processor family of its kernel");
    require(find_line(lines, "GCC flags") < kernel && kernel < find_line(lines, "Optimization"),
            "the kernel line follows the compiler flags");

    core::CpuPreset plain = *northwood;
    plain.kernel_cpu.clear();
    lines = alfs::tui::cpu_preset_details(&plain, false, context);
    require(find_line(lines, "Kernel CPU")->text == "M686 (default for i686)",
            "a preset without kernel_cpu gets the default of its architecture");

    const core::CpuPreset *haswell = require_preset(presets, "intel-haswell");
    lines = alfs::tui::cpu_preset_details(haswell, false, context);
    kernel = find_line(lines, "Kernel CPU");
    require(kernel->text == "unchanged (x86_64 kernel); MPENTIUMM for a 32-bit kernel" &&
                kernel->tone == CpuDetailTone::Dim,
            "an x86_64 kernel keeps its processor settings: " + kernel->text);
    context.target_arch = "i686";
    lines = alfs::tui::cpu_preset_details(haswell, false, context);
    require(find_line(lines, "Kernel CPU")->text == "MPENTIUMM",
            "the same CPU names its family for an i686 kernel");

    context.target_arch = "i586";
    lines = alfs::tui::cpu_preset_details(nullptr, false, context);
    require(find_line(lines, "Kernel CPU")->text == "M586TSC (default for i586)",
            "the generic processor gets the default of the architecture");
    context.target_arch = "x86_64";
    lines = alfs::tui::cpu_preset_details(nullptr, false, context);
    require(find_line(lines, "Kernel CPU")->text == "unchanged (x86_64 kernel)",
            "the generic processor leaves an x86_64 kernel unchanged");
}

/// @brief Checks the host processor check of the details.
/// @throws std::runtime_error If a check fails.
void test_host_check_details()
{
    const MenuCpuPresets presets = alfs::tui::load_menu_cpu_presets({});
    const core::CpuPreset *northwood = require_preset(presets, "intel-pentium4-northwood");
    CpuDetailContext context = lfs_context({"fpu", "tsc", "cx8", "cmov", "fxsr", "sse"});
    std::vector<CpuDetailLine> lines = alfs::tui::cpu_preset_details(northwood, false, context);
    const CpuDetailLine *host = find_line(lines, "This host");
    require(host != nullptr && host->text == "⚠ lacks 2 of 8: mmx, sse2" &&
                host->tone == CpuDetailTone::Warning,
            "the extensions the host lacks are named in the preset's order: " +
                (host == nullptr ? std::string() : host->text));
    require(std::next(host) != lines.data() + lines.size() && std::next(host)->label.empty() &&
                std::next(host)->tone == CpuDetailTone::Warning &&
                std::next(host)->text.find("configure checks") != std::string::npos,
            "the details say why a missing extension matters");
    context.host_flags.clear();
    lines = alfs::tui::cpu_preset_details(northwood, false, context);
    require(find_line(lines, "This host")->text.starts_with("unknown") &&
                find_line(lines, "This host")->tone == CpuDetailTone::Dim,
            "a host without processor flags is not judged");
}

/// @brief Checks the flags the details show for each optimization preset and for the
///        generic processor.
/// @throws std::runtime_error If a check fails.
void test_optimization_details()
{
    const MenuCpuPresets presets = alfs::tui::load_menu_cpu_presets({});
    const core::CpuPreset *northwood = require_preset(presets, "intel-pentium4-northwood");
    const core::CpuPreset *penryn = require_preset(presets, "intel-core2-penryn");
    CpuDetailContext context = lfs_context({});
    std::vector<CpuDetailLine> lines = alfs::tui::cpu_preset_details(penryn, false, context);
    require(find_line(lines, "GCC flags")->text == "-march=core2 -msse4.1" &&
                find_line(lines, "LLVM CPU")->text == "penryn",
            "the extra flags and a different LLVM name are shown");

    context.optimize_preset = "custom";
    context.custom_flags = {.cflags = "-Os", .cxxflags = "-Os", .ldflags = "", .rustflags = ""};
    lines = alfs::tui::cpu_preset_details(northwood, false, context);
    require(find_line(lines, "CFLAGS")->text == "-Os" &&
                find_line(lines, "RUSTFLAGS")->text == "(the book's flags)" &&
                has_text(lines, alfs::tui::cpu_optimization_note(northwood, "custom"),
                         CpuDetailTone::Dim),
            "custom flags are shown as written");
    context.optimize_preset = "native";
    lines = alfs::tui::cpu_preset_details(northwood, false, context);
    require(find_line(lines, "CFLAGS")->text == "-O3 -pipe -march=native" &&
                has_text(lines, alfs::tui::cpu_optimization_note(northwood, "native"),
                         CpuDetailTone::Warning),
            "native with a CPU shows its flags and a warning");
    context.optimize_preset = "none";
    lines = alfs::tui::cpu_preset_details(northwood, false, context);
    require(find_line(lines, "CFLAGS")->text == "(the book's flags)",
            "none keeps the book's flags");

    context = {.profile = "mlfs",
               .target_arch = "i686",
               .optimize_preset = "safe",
               .custom_flags = {},
               .host_flags = {}};
    lines = alfs::tui::cpu_preset_details(nullptr, false, context);
    require(lines.front().text == "(generic)" && find_line(lines, "Runs") == nullptr &&
                find_line(lines, "Architecture")->text == "stays i686" &&
                find_line(lines, "CFLAGS")->text == "-O2 -pipe" &&
                find_line(lines, "ISA") == nullptr &&
                has_text(lines, "⚠ " + core::target_arch_problem("mlfs", "i686"),
                         CpuDetailTone::Warning),
            "the generic processor shows the flags without a CPU and the profile check");
}

/// @brief Checks the details of a user preset that replaces a shipped one.
/// @throws std::runtime_error If a check fails.
void test_user_preset_details()
{
    const alfs::test::TempDir directory("alfs-cpu-picker-details");
    write_user_presets(directory / "mine.toml");
    const MenuCpuPresets presets =
        alfs::tui::load_menu_cpu_presets({(directory / "mine.toml").string()});
    const CpuDetailContext context{.profile = "lfs",
                                   .target_arch = "i686",
                                   .optimize_preset = "aggressive",
                                   .custom_flags = {},
                                   .host_flags = {"mmx", "sse", "sse2"}};
    const core::CpuPreset *replacing = presets.catalog.find("intel-pentium3");
    std::vector<CpuDetailLine> lines = alfs::tui::cpu_preset_details(replacing, true, context);
    require(find_line(lines, "File")->text ==
                (directory / "mine.toml").string() + " (user preset, replaces the shipped one)",
            "the details name the user file and the replaced preset");
    require(find_line(lines, "ISA")->text == "none listed" &&
                find_line(lines, "This host") == nullptr,
            "a preset without extensions has nothing to check on the host");
    const core::CpuPreset *tuned = presets.catalog.find("my-northwood-tuned");
    lines = alfs::tui::cpu_preset_details(tuned, false, context);
    require(find_line(lines, "GCC flags")->text == "-march=pentium4 -mtune=generic -mfpmath=sse" &&
                find_line(lines, "LLVM CPU")->text == "pentium-m" &&
                find_line(lines, "CFLAGS")->text ==
                    "-O3 -pipe -march=pentium4 -mtune=generic -mfpmath=sse" &&
                find_line(lines, "RUSTFLAGS")->text == "-C target-cpu=pentium-m -C opt-level=3",
            "a user preset's -mtune, extra flags, and LLVM name reach the flags");
    require(find_line(lines, "File")->text.ends_with("(user preset)"),
            "a user preset that replaces nothing is marked as the user's");
}

/// @brief Checks the host flag reader, the architecture a CPU leaves, and the flags overload.
/// @throws std::runtime_error If a check fails.
void test_helpers()
{
    const alfs::test::TempDir directory("alfs-cpu-picker-cpuinfo");
    {
        std::ofstream file(directory / "cpuinfo");
        file << "processor\t: 0\nvendor_id\t: GenuineIntel\nflags\t\t: fpu sse sse2\n"
                "vmx flags\t: ept\n\nprocessor\t: 1\nflags\t\t: fpu\n";
        std::ofstream other(directory / "no-flags");
        other << "processor\t: 0\nFeatures\t: fp asimd\n";
    }
    require(alfs::tui::read_host_cpu_flags(directory / "cpuinfo") ==
                std::set<std::string>{"fpu", "sse", "sse2"},
            "the host flags are the first processor's");
    require(alfs::tui::read_host_cpu_flags(directory / "no-flags").empty() &&
                alfs::tui::read_host_cpu_flags(directory / "missing").empty(),
            "a file without flags or no file gives no flags");
    std::ifstream cpuinfo("/proc/cpuinfo");
    const std::string text((std::istreambuf_iterator<char>(cpuinfo)),
                           std::istreambuf_iterator<char>());
    require(alfs::tui::read_host_cpu_flags() == core::cpuinfo_flags(text),
            "the line reader agrees with core::cpuinfo_flags on this host's /proc/cpuinfo");

    const MenuCpuPresets presets = alfs::tui::load_menu_cpu_presets({});
    const core::CpuPreset *northwood = presets.catalog.find("intel-pentium4-northwood");
    const core::CpuPreset *haswell = presets.catalog.find("intel-haswell");
    require(alfs::tui::arch_for_cpu(nullptr, "i686") == "i686" &&
                alfs::tui::arch_for_cpu(northwood, "x86_64") == "i686" &&
                alfs::tui::arch_for_cpu(haswell, "i686") == "i686" &&
                alfs::tui::arch_for_cpu(haswell, "i586") == "x86_64",
            "a CPU keeps an architecture it runs, otherwise its preferred one is taken");

    core::DistroConfig config;
    config.optimize_preset = "aggressive";
    config.target_cpu = "something-else";
    require(alfs::tui::menu_optimization_flags(config, northwood).cflags ==
                "-O3 -pipe -march=pentium4",
            "the given CPU replaces target_cpu");
    require(alfs::tui::menu_optimization_flags(config, nullptr).cflags == "-O3 -pipe",
            "no CPU gives the flags without one");
    config.optimize_preset = "native";
    require(alfs::tui::menu_optimization_flags(config, northwood).cflags ==
                "-O3 -pipe -march=native",
            "native leaves the CPU out instead of failing");
}
} // namespace

/// @brief Verifies the Target CPU picker of the menu: groups, order, search, marks,
///        highlight, details, and the host check.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws None.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("shipped_grouping", test_shipped_grouping);
    cases.run("user_presets", test_user_presets);
    cases.run("filter_and_highlight", test_filter_and_highlight);
    cases.run("details", test_details);
    cases.run("kernel_cpu_details", test_kernel_cpu_details);
    cases.run("host_check_details", test_host_check_details);
    cases.run("optimization_details", test_optimization_details);
    cases.run("user_preset_details", test_user_preset_details);
    cases.run("helpers", test_helpers);
    return cases.finish();
}
