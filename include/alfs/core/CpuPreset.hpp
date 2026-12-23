#pragma once

#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{
struct DistroConfig;

/// @brief Where a CPU preset was defined.
enum class CpuPresetOrigin : std::uint8_t
{
    /// @brief Shipped with alfs-next in `rules/cpu_presets/`.
    Builtin,
    /// @brief Read from a file or directory of `[distro].cpu_preset_paths`.
    User
};

/// @brief One processor a system can be built for: the target architectures it
///        runs and the compiler settings that suit it.
///
/// @details Read from the `[[cpu]]` entries of a preset file (docs/cpu-presets.md).
/// `[distro].target_cpu` names a preset by its `id`.
struct CpuPreset
{
    /// @brief Unique name stored in `[distro].target_cpu`, such as `intel-pentium4-northwood`.
    std::string id;
    /// @brief Name shown to people, such as `Pentium 4 (Northwood)`.
    std::string name;
    /// @brief Manufacturer, such as `Intel` or `AMD`; empty when the file gives none.
    std::string vendor;
    /// @brief Microarchitecture or product family, such as `NetBurst`; may be empty.
    std::string family;
    /// @brief Year of the first release; 0 when the file gives none.
    int year = 0;
    /// @brief Target architectures the processor runs (`i586`, `i686`, `x86_64`), the
    ///        preferred one first.
    std::vector<std::string> archs;
    /// @brief Instruction-set extensions the preset's code may use, named like the
    ///        `flags` of /proc/cpuinfo (`mmx`, `sse2`, `avx2`).
    std::vector<std::string> isa;
    /// @brief GCC `-march` value, such as `pentium4`.
    std::string march;
    /// @brief GCC `-mtune` value; empty tunes for `march`.
    std::string mtune;
    /// @brief Further C and C++ compiler flags, such as `-mfpmath=sse`.
    std::string extra_flags;
    /// @brief LLVM name of the processor (Clang's `-march`, Rust's `-C target-cpu`);
    ///        empty when it equals `march`.
    std::string llvm_cpu;
    /// @brief Processor family of a 32-bit x86 kernel for this processor, such as
    ///        `MPENTIUMM` (see core::is_x86_32_kernel_cpu()); empty: the architecture's
    ///        default (core::kernel_cpu_family()).
    std::string kernel_cpu;
    /// @brief File the preset was read from.
    std::filesystem::path source;
    /// @brief Shipped or user preset.
    CpuPresetOrigin origin = CpuPresetOrigin::Builtin;

    /// @brief Tells whether the processor runs a target architecture.
    /// @param arch Target architecture, such as `i686`.
    /// @return True when @p arch is one of `archs`.
    /// @throws None.
    [[nodiscard]] bool supports_arch(std::string_view arch) const;

    /// @brief Returns the C and C++ flags that select the processor.
    /// @return `-march=<march>`, then `-mtune=<mtune>` when it differs, then `extra_flags`.
    /// @throws None.
    [[nodiscard]] std::string compiler_flags() const;

    /// @brief Returns the processor name Rust's `-C target-cpu` takes.
    /// @return `llvm_cpu`, or `march` when it is empty.
    /// @throws None.
    [[nodiscard]] std::string rust_target_cpu() const;
};

/// @brief Checks whether a target architecture may appear in a CPU preset.
/// @param arch Architecture name.
/// @return True for `i586`, `i686`, and `x86_64`.
/// @throws None.
[[nodiscard]] bool is_cpu_preset_arch(std::string_view arch);

/// @brief Checks whether a target architecture is 32-bit x86.
/// @param arch Architecture name, such as `i686`.
/// @return True for `i386`, `i486`, `i586`, and `i686`.
/// @throws None.
[[nodiscard]] bool is_x86_32_arch(std::string_view arch);

/// @brief Checks the spelling of a CPU preset ID (`[distro].target_cpu`).
/// @param id Preset ID.
/// @return True for 1 to 64 lowercase letters, digits, `.`, `_`, and `-`, starting with
///         a letter or digit.
/// @throws None.
[[nodiscard]] bool is_valid_cpu_preset_id(std::string_view id);

/// @brief Checks the spelling of a processor feature, which presets (`isa`) and
///        `rules/arch_rules.toml` name like the flags of /proc/cpuinfo (`sse2`).
/// @param name Feature name.
/// @return True for 1 to 32 lowercase letters, digits, and `_`, starting with a letter
///         or digit.
/// @throws None.
[[nodiscard]] bool is_valid_cpu_feature_name(std::string_view name);

/// @brief Reads the instruction-set flags of the first processor in /proc/cpuinfo.
/// @param cpuinfo Text of /proc/cpuinfo.
/// @return The words of its first `flags` line; empty when there is none.
/// @throws None.
[[nodiscard]] std::set<std::string> cpuinfo_flags(std::string_view cpuinfo);

/// @brief Lists the instruction-set extensions of a preset that a processor lacks.
/// @param preset CPU preset.
/// @param processor_flags Flags of the processor, as cpuinfo_flags() returns them.
/// @return The `isa` entries missing from @p processor_flags, in the preset's order.
/// @throws None.
[[nodiscard]] std::vector<std::string>
missing_cpu_features(const CpuPreset &preset, const std::set<std::string> &processor_flags);

/// @brief The CPU presets that can be selected: the shipped ones and the user's.
///
/// @details Files are added in order. An ID defined twice by files of the same
/// origin is an error; a user preset with the ID of a shipped one replaces it
/// (with a warning).
class CpuPresetCatalog
{
public:
    /// @brief Reads every `[[cpu]]` entry of a preset file.
    ///
    /// @param file TOML file.
    /// @param origin Whether the file is shipped or the user's.
    /// @throws std::runtime_error If the file cannot be read or parsed, has no `[[cpu]]`
    ///         entry, or an entry is invalid or repeats an ID; the catalog is then unchanged.
    void add_file(const std::filesystem::path &file, CpuPresetOrigin origin);

    /// @brief Reads a preset file, or every `*.toml` file of a directory in name order.
    ///
    /// @param path File or directory.
    /// @param origin Whether the presets are shipped or the user's.
    /// @throws std::runtime_error If @p path does not exist or a file is rejected by add_file().
    void add_path(const std::filesystem::path &path, CpuPresetOrigin origin);

    /// @brief Finds a preset by ID.
    /// @param id Preset ID.
    /// @return The preset, or nullptr when there is none; valid until the catalog changes.
    /// @throws None.
    [[nodiscard]] const CpuPreset *find(std::string_view id) const;

    /// @brief Returns every preset in the order the files define them.
    /// @return Presets; a replaced shipped preset keeps its place.
    /// @throws None.
    [[nodiscard]] const std::vector<CpuPreset> &presets() const;

    /// @brief Returns what the files had that was ignored, such as unknown keys.
    /// @return One sentence per warning.
    /// @throws None.
    [[nodiscard]] const std::vector<std::string> &warnings() const;

    /// @brief Records a warning about the catalog, such as missing shipped presets.
    /// @param warning Sentence to keep.
    /// @throws None.
    void add_warning(std::string warning);

private:
    std::vector<CpuPreset> presets_;
    std::vector<std::string> warnings_;
};

/// @brief Directory of the shipped presets, found like the other rule files.
inline constexpr std::string_view kCpuPresetDirectory = "rules/cpu_presets";

/// @brief Loads the shipped presets and those of `[distro].cpu_preset_paths`.
///
/// @details The shipped directory is found by `locate_rules_directory`; when it
/// is missing, the catalog holds only the user's presets and a warning. User
/// paths are used as given (relative ones from the working directory).
///
/// @param config Configuration naming the user's preset files and directories.
/// @return Catalog with its warnings.
/// @throws std::runtime_error If a user path is missing or a file is rejected.
[[nodiscard]] CpuPresetCatalog load_cpu_presets(const DistroConfig &config);

/// @brief Finds the preset `[distro].target_cpu` names and checks `target_arch` against it.
///
/// @param config Configuration with `target_cpu` and `target_arch`.
/// @param catalog Presets to look in.
/// @return The preset, or nullptr when no target CPU is configured.
/// @throws std::runtime_error If the ID is not in the catalog or the processor does not
///         run `target_arch`.
[[nodiscard]] const CpuPreset *resolve_target_cpu(const DistroConfig &config,
                                                  const CpuPresetCatalog &catalog);
} // namespace alfs::core
