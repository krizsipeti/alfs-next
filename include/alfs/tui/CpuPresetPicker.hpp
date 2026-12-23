#pragma once

#include "alfs/core/Config.hpp"
#include "alfs/core/CpuPreset.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::tui
{
/// @brief What a row of the Target CPU picker is.
enum class CpuPickerRowKind : std::uint8_t
{
    /// @brief The empty value: the generic processor of the target architecture.
    Generic,
    /// @brief Heading of one vendor's presets.
    Vendor,
    /// @brief Heading of one family's presets under its vendor.
    Family,
    /// @brief A preset that can be picked.
    Preset,
    /// @brief Information only, such as "No CPU preset matches".
    Note
};

/// @brief One row of the Target CPU picker list.
// The empty initializers let rows be built with designated initializers that skip
// members without GCC's -Wmissing-field-initializers warning.
// NOLINTBEGIN(readability-redundant-member-init)
struct CpuPickerRow
{
    /// @brief What the row is; only Generic and Preset rows can be highlighted and picked.
    CpuPickerRowKind kind = CpuPickerRowKind::Note;
    /// @brief The vendor or family name with the number of listed presets, the preset's name,
    ///        the generic entry's text, or the note.
    std::string text{};
    /// @brief Release year of a preset, such as `2002`; empty when its file gives none.
    std::string year{};
    /// @brief Architectures a preset runs, such as `x86_64/i686`, the preferred one first.
    std::string archs{};
    /// @brief `user: <file name>` for a preset of `[distro].cpu_preset_paths`, with
    ///        `, replaces shipped` when it replaces a shipped preset of the same ID; empty for
    ///        shipped presets.
    std::string mark{};
    /// @brief Whether the row holds the current `[distro].target_cpu` (the generic row when
    ///        none is set).
    bool current = false;
    /// @brief Index into CpuPresetPicker::presets() of a Preset row.
    std::size_t preset = 0;
};
// NOLINTEND(readability-redundant-member-init)

/// @brief The Target CPU picker: the presets grouped by vendor and family, a type-to-filter
///        search, and the highlighted row.
///
/// @details Vendors and families are compared without case. `Generic` (the x86-64
/// levels and the generic 32-bit processors) comes first, the other vendors follow by
/// name, and presets without a vendor come last under `(no vendor)`. A vendor's
/// families are ordered by the year of their first preset, with the presets without a
/// family last under `(no family)`, and a family's presets by year; families and
/// presets without a year follow those with one, and ties keep the order of the preset
/// files. The generic row comes before every group. The highlight moves only over the
/// generic row and the presets.
class CpuPresetPicker
{
public:
    /// @brief Groups the presets and highlights the current target CPU.
    ///
    /// @param presets Presets to offer, in catalog order (shipped files, then the user's).
    /// @param replaced_ids IDs of the user presets that replace a shipped one.
    /// @param current Edited `[distro].target_cpu`; the generic row is highlighted when it is
    ///        empty or not among @p presets.
    /// @throws None.
    CpuPresetPicker(std::vector<core::CpuPreset> presets, std::set<std::string> replaced_ids,
                    std::string_view current);

    /// @brief Lists only the rows that match a search text.
    ///
    /// @details The text is split at blanks; a preset matches when every word occurs,
    /// ignoring case, in its ID, name, vendor, family, `march`, or year. The generic row
    /// matches words that occur in `generic`. Headings stay for groups with a match. The
    /// highlighted row stays when it is still listed, otherwise the first one is highlighted.
    ///
    /// @param filter Typed search text; empty lists every row.
    /// @throws None.
    void set_filter(std::string_view filter);

    /// @brief Returns the search text of the last set_filter().
    /// @return The text as typed.
    /// @throws None.
    [[nodiscard]] const std::string &filter() const;

    /// @brief Returns the listed rows: the generic row, then vendor and family headings with
    ///        their presets, or one Note row when nothing matches.
    /// @return Rows in display order.
    /// @throws None.
    [[nodiscard]] const std::vector<CpuPickerRow> &rows() const;

    /// @brief Returns the highlighted row.
    /// @return Index into rows(), or nothing when no row can be picked.
    /// @throws None.
    [[nodiscard]] std::optional<std::size_t> highlighted_row() const;

    /// @brief Moves the highlight over the rows that can be picked, skipping headings.
    /// @param steps Rows that can be picked to move by; negative moves up. The highlight stops
    ///        at the first and the last such row.
    /// @throws None.
    void move_highlight(int steps);

    /// @brief Highlights the first or the last row that can be picked.
    /// @param last True for the last row.
    /// @throws None.
    void highlight_edge(bool last);

    /// @brief Returns the value Enter stores.
    /// @return The highlighted preset's ID, an empty string for the generic row, or nothing
    ///         when no row is highlighted.
    /// @throws None.
    [[nodiscard]] std::optional<std::string> highlighted_value() const;

    /// @brief Returns the highlighted preset.
    /// @return The preset; nullptr for the generic row or when no row is highlighted.
    /// @throws None.
    [[nodiscard]] const core::CpuPreset *highlighted_preset() const;

    /// @brief Tells whether a preset replaces a shipped preset of the same ID.
    /// @param preset Preset of presets().
    /// @return True for a user preset whose ID a shipped preset had.
    /// @throws None.
    [[nodiscard]] bool replaces_shipped(const core::CpuPreset &preset) const;

    /// @brief Counts the presets that match the search text.
    /// @return Listed presets, without the generic row and the headings.
    /// @throws None.
    [[nodiscard]] std::size_t match_count() const;

    /// @brief Returns the offered presets.
    /// @return Presets in catalog order; CpuPickerRow::preset indexes into it.
    /// @throws None.
    [[nodiscard]] const std::vector<core::CpuPreset> &presets() const;

private:
    /// @brief Presets of one family, ordered for display.
    struct Family
    {
        /// @brief Heading: the family as the first of its presets spells it.
        std::string name;
        /// @brief Lowercase family, the grouping key.
        std::string key;
        /// @brief Indexes into presets_.
        std::vector<std::size_t> presets;
    };

    /// @brief Families of one vendor, ordered for display.
    struct Vendor
    {
        /// @brief Heading: the vendor as the first of its presets spells it.
        std::string name;
        /// @brief Lowercase vendor, the grouping key.
        std::string key;
        /// @brief Families in display order.
        std::vector<Family> families;
    };

    void group_presets();
    void rebuild();
    [[nodiscard]] CpuPickerRow preset_row(std::size_t index) const;
    [[nodiscard]] std::optional<std::string> row_value(const CpuPickerRow &row) const;
    [[nodiscard]] std::vector<std::size_t> pickable_rows() const;

    std::vector<core::CpuPreset> presets_;
    std::set<std::string> replaced_ids_;
    std::string current_;
    /// @brief Lowercase search text of each preset, its fields separated by newlines.
    std::vector<std::string> search_texts_;
    std::vector<Vendor> vendors_;
    std::string filter_;
    std::vector<CpuPickerRow> rows_;
    std::size_t matches_ = 0;
    std::optional<std::size_t> highlighted_;
};

/// @brief How a line of the Target CPU details is shown.
enum class CpuDetailTone : std::uint8_t
{
    /// @brief Ordinary text.
    Normal,
    /// @brief The preset's name.
    Title,
    /// @brief Secondary text, such as the ID line and the file.
    Dim,
    /// @brief A check that passed, such as a host processor with every extension.
    Good,
    /// @brief A problem, starting with `⚠`.
    Warning
};

/// @brief One line of the Target CPU details: a label column and text that may wrap.
// NOLINTBEGIN(readability-redundant-member-init): see CpuPickerRow.
struct CpuDetailLine
{
    /// @brief Label such as `Runs`; empty continues the line above.
    std::string label{};
    /// @brief Text.
    std::string text{};
    /// @brief How the line is shown.
    CpuDetailTone tone = CpuDetailTone::Normal;
};
// NOLINTEND(readability-redundant-member-init)

/// @brief The edited settings the Target CPU details depend on.
struct CpuDetailContext
{
    /// @brief Edited `[distro].profile`, such as `blfs-mlfs`.
    std::string profile;
    /// @brief Edited `[distro].target_arch`.
    std::string target_arch;
    /// @brief Selected `[build].optimize_preset`.
    std::string optimize_preset;
    /// @brief Edited custom flags, used by the `custom` preset.
    core::OptimizationFlags custom_flags;
    /// @brief Instruction-set flags of this host's processor (read_host_cpu_flags()); empty
    ///        when unknown.
    std::set<std::string> host_flags;
};

/// @brief Describes the highlighted row of the Target CPU picker.
///
/// @details For a preset: its name, ID, vendor, family, and year; the architectures it
/// runs and the target architecture picking it leaves (with core::target_arch_problem()
/// for the edited profile); its compiler flags (core::CpuPreset::compiler_flags()); the
/// processor family of the kernel on that architecture (core::kernel_cpu_family(): the
/// preset's `kernel_cpu`, the 32-bit default, or unchanged for another kernel, naming the
/// preset's family for a 32-bit one); the optimization preset with the resulting CFLAGS
/// and RUSTFLAGS (menu_optimization_flags()) and cpu_optimization_note(); its `isa`
/// extensions and those this host's processor lacks (core::missing_cpu_features()); and
/// its file. For the generic processor: the flags without a CPU, the kernel's family, and
/// the profile check of the edited architecture.
///
/// @param cpu Highlighted preset, or nullptr for the generic row.
/// @param replaces_shipped Whether @p cpu replaces a shipped preset of the same ID.
/// @param context Edited settings and the host's processor flags.
/// @return Lines in display order.
/// @throws None.
[[nodiscard]] std::vector<CpuDetailLine> cpu_preset_details(const core::CpuPreset *cpu,
                                                            bool replaces_shipped,
                                                            const CpuDetailContext &context);

/// @brief Reads the instruction-set flags of this host's first processor.
///
/// @param cpuinfo File in the format of /proc/cpuinfo.
/// @return The words of its first `flags` line (core::cpuinfo_flags()); empty when the file
///         cannot be read or has none.
/// @throws None.
[[nodiscard]] std::set<std::string>
read_host_cpu_flags(const std::filesystem::path &cpuinfo = "/proc/cpuinfo");
} // namespace alfs::tui
