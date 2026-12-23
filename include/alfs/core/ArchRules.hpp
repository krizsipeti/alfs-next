#pragma once

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/PackageNode.hpp"

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{
struct CpuPreset;

/// @brief The processor a plan builds for, as `rules/arch_rules.toml` sees it.
struct ArchTarget
{
    /// @brief `[distro].target_arch`: `x86_64`, `i686`, or `i586`.
    std::string arch = "x86_64";
    /// @brief ID of the `[distro].target_cpu` preset; empty without one.
    std::string cpu;
    /// @brief GCC `-march` of the target: the preset's, or `arch` for a 32-bit target
    ///        without a preset; empty for x86_64 without a preset.
    std::string march;
    /// @brief The preset's GCC `-mtune`; empty when the preset tunes for `march`.
    std::string mtune;
    /// @brief Processor features of the target, named like the flags of /proc/cpuinfo
    ///        (`sse2`): those of every processor of `arch` (architecture_isa()) and the
    ///        preset's `isa`.
    std::vector<std::string> isa;

    /// @brief Tells whether the plan builds for another processor than the build host's.
    ///
    /// @details True with a target CPU or a 32-bit target architecture: then the
    /// build must use neither the build host's processor features nor its
    /// machine name, so the arch rules apply. An x86_64 plan without a target CPU
    /// is built as the books describe.
    ///
    /// @return True when the arch rules apply.
    /// @throws None.
    [[nodiscard]] bool is_cross() const;

    /// @brief Tells whether the target processor has a feature.
    /// @param feature Feature named like the flags of /proc/cpuinfo, such as `sse2`.
    /// @return True when `isa` names @p feature.
    /// @throws None.
    [[nodiscard]] bool has_feature(std::string_view feature) const;
};

/// @brief Lists the processor features that every processor of an architecture has.
///
/// @details What GCC's `-march=<arch>` assumes, named like the flags of
/// /proc/cpuinfo: `i586` (the Pentium) has fpu, tsc, and cx8, `i686` (the
/// Pentium Pro) also cmov, and `x86_64` also mmx, fxsr, sse, sse2, syscall, and
/// lm. They are the `isa` of the generic-i586, generic-i686, and x86-64-v1 presets.
///
/// @param arch Target architecture.
/// @return The features; empty for an architecture alfs-next does not build.
/// @throws std::bad_alloc If the list cannot be allocated.
[[nodiscard]] std::vector<std::string> architecture_isa(std::string_view arch);

/// @brief Describes the processor a configuration builds for.
///
/// @param arch `[distro].target_arch`.
/// @param cpu Preset `[distro].target_cpu` names (from resolve_target_cpu()), or nullptr.
/// @return Target whose `march` and `mtune` come from @p cpu, and whose `isa` is
///         architecture_isa() of @p arch with the features of @p cpu added.
/// @throws std::bad_alloc If the strings cannot be copied.
[[nodiscard]] ArchTarget make_arch_target(std::string_view arch, const CpuPreset *cpu);

/// @brief Checks a target architecture against the base book of a profile.
///
/// @details alfs-next builds `x86_64`, `i686`, and `i586` systems; MLFS (the
/// base of the mlfs, glfs, blfs-mlfs, and slfs-mlfs profiles) is an x86_64
/// multilib book, so a 32-bit target needs a profile on the LFS base.
///
/// @param profile `[distro].profile`.
/// @param arch `[distro].target_arch`.
/// @return Empty when the pair can be planned, otherwise a sentence saying why not.
/// @throws std::bad_alloc If the message cannot be allocated.
[[nodiscard]] std::string target_arch_problem(std::string_view profile, std::string_view arch);

/// @brief Replaces the machine name the shell asks `uname -m` for.
///
/// @details Replaces `$(uname -m)` and `` `uname -m` `` where the shell runs the
/// substitution: in code and inside double quotes (classify_shell_text()), not
/// in single quotes, comments, or here-document bodies. Commands that run on the
/// build host need it, because there `uname -m` reports the host's `x86_64`.
///
/// @param commands Shell command block.
/// @param machine Machine name to put in, such as `i686`.
/// @return @p commands with the substitutions replaced.
/// @throws std::bad_alloc If the result cannot be allocated.
[[nodiscard]] std::string replace_machine_name(std::string_view commands, std::string_view machine);

/// @brief Book command changes for a system built for another processor than the
///        build host's (`rules/arch_rules.toml`, docs/cpu-presets.md).
///
/// @details The rules apply only when ArchTarget::is_cross() is true:
/// - `[[configure]]` adds flags to the first `./configure` call of each package;
/// - `[[replace]]` replaces text in every command of each package;
/// - `[[only]]` names packages that build only for some architectures (`archs`,
///   checked for every plan) or only for processors with some features (`isa`).
///
/// A `[[configure]]` or `[[replace]]` rule with `archs` applies only to plans for
/// those target architectures (on a 32-bit target the book's GCC also makes
/// 64-bit code, so it is configured differently than on x86_64); without `archs`
/// it applies to every one. With `isa` it applies only when the target processor
/// has every feature named (ArchTarget::isa), with `lacks_isa` only when it lacks
/// at least one: so a package that would assume SSE2 on 32-bit x86 is adapted
/// for a processor without it.
///
/// Flags and replacement texts may hold `{arch}`, `{march}`, `{mtune}`,
/// `{gcc_march}`, and `{gcc_mtune}` (the last two translated through
/// `[gcc_configure_names]`); a flag or replacement whose placeholder has no value
/// is left out. Besides the rules, apply() puts the target architecture into
/// `$(uname -m)` in the commands that run on the build host.
class ArchRules
{
public:
    /// @brief Loads the rules from a TOML file.
    ///
    /// @param toml_path Rules file; a missing file means no rules.
    /// @return Loaded rules.
    /// @throws std::runtime_error If the file is not valid TOML or a rule is malformed
    ///         (an unknown key or placeholder, a missing package, an unknown architecture,
    ///         a feature not named like the flags of /proc/cpuinfo, an `[[only]]` rule
    ///         with neither `archs` nor `isa`).
    [[nodiscard]] static ArchRules load_from_file(const std::filesystem::path &toml_path);

    /// @brief Tells why a package cannot be built for a target.
    ///
    /// @details The processor features of an `[[only]]` rule are checked only for a
    /// cross target (ArchTarget::is_cross()): an x86_64 plan without a target CPU is
    /// built for the build host's processor, about which the rules assume nothing.
    ///
    /// @param node_id Package node ID, such as `blfs:java`.
    /// @param target Processor the plan builds for.
    /// @return Empty when the package can be built, otherwise a sentence part without
    ///         its subject: `builds only for x86_64, not for target_arch i686: <reason>`,
    ///         or `builds only for processors with sse2, not for target_cpu
    ///         intel-pentium3: <reason>`.
    /// @throws std::bad_alloc If the message cannot be allocated.
    [[nodiscard]] std::string unsupported_reason(std::string_view node_id,
                                                 const ArchTarget &target) const;

    /// @brief Tells whether an `[[only]]` rule leaves a target out: its architecture or,
    ///        for a cross target, its processor.
    /// @param target Processor the plan builds for.
    /// @return True when some package cannot be built for @p target.
    /// @throws None.
    [[nodiscard]] bool restricts(const ArchTarget &target) const;

    /// @brief Changes the planned packages' commands for the target.
    ///
    /// @details Does nothing unless @p target is a cross target. Then replaces the
    /// machine name in every step of the build-host (`HostCrossUser`) packages
    /// when the architecture is not x86_64, applies the `[[configure]]` and
    /// `[[replace]]` rules for the target's architecture and processor, and adds a
    /// plan warning for each planned package such a rule names whose commands it
    /// no longer matches (the book changed). A second apply changes nothing more.
    ///
    /// @param plan Resolved plan to change.
    /// @param target Processor the plan builds for.
    /// @throws std::bad_alloc If a command cannot grow.
    void apply(BuildPlan &plan, const ArchTarget &target) const;

private:
    /// @brief The targets a `[[configure]]` or `[[replace]]` rule applies to.
    struct TargetCondition
    {
        /// @brief Target architectures; empty for every one.
        std::vector<std::string> archs;
        /// @brief Processor features the target must all have; empty for any processor.
        std::vector<std::string> isa;
        /// @brief Processor features of which the target must lack at least one; empty
        ///        for any processor.
        std::vector<std::string> lacks_isa;

        /// @brief Tells whether a rule with this condition applies to a target.
        /// @param target Processor the plan builds for.
        /// @return True when the target's architecture and features meet every part.
        /// @throws None.
        [[nodiscard]] bool matches(const ArchTarget &target) const;
    };

    /// @brief A `[[configure]]` rule: flags for the first `./configure` call.
    struct ConfigureRule
    {
        /// @brief Node IDs the rule applies to.
        std::vector<std::string> packages;
        /// @brief Targets the rule applies to.
        TargetCondition when;
        /// @brief Flags with placeholders.
        std::vector<std::string> flags;
    };

    /// @brief A `[[replace]]` rule: a text replaced in every command.
    struct ReplaceRule
    {
        /// @brief Node IDs the rule applies to.
        std::vector<std::string> packages;
        /// @brief Targets the rule applies to.
        TargetCondition when;
        /// @brief Text to find, without placeholders.
        std::string old_text;
        /// @brief Replacement with placeholders.
        std::string new_text;
    };

    /// @brief An `[[only]]` rule: the architectures and processors packages build for.
    struct OnlyRule
    {
        /// @brief Node IDs the rule applies to.
        std::vector<std::string> packages;
        /// @brief Target architectures the packages build for; empty for every one.
        std::vector<std::string> archs;
        /// @brief Processor features the packages need; empty for any processor.
        std::vector<std::string> isa;
        /// @brief Why the packages build only for them.
        std::string reason;
    };

    /// @brief Fills the placeholders of a flag or replacement text.
    /// @param text Text with placeholders (checked when the file was loaded).
    /// @param target Processor the plan builds for.
    /// @return The filled text, or nullopt when a placeholder has no value.
    /// @throws std::bad_alloc If the result cannot be allocated.
    [[nodiscard]] std::optional<std::string> expand(std::string_view text,
                                                    const ArchTarget &target) const;

    /// @brief Adds the flags of a `[[configure]]` rule to a package.
    /// @param node Planned package the rule names.
    /// @param rule Rule to apply.
    /// @param target Processor the plan builds for.
    /// @param warnings Receives a warning when the package has no `./configure` call.
    /// @throws std::bad_alloc If a command cannot grow.
    void apply_configure(PackageNode &node, const ConfigureRule &rule, const ArchTarget &target,
                         std::vector<std::string> &warnings) const;

    /// @brief Applies a `[[replace]]` rule to a package.
    ///
    /// @details A command that already holds the replacement counts as found; when
    /// the replacement holds the old text (a rule that inserts text next to it),
    /// such a command is left alone, so a second apply inserts nothing more.
    ///
    /// @param node Planned package the rule names.
    /// @param rule Rule to apply.
    /// @param target Processor the plan builds for.
    /// @param warnings Receives a warning when no command holds the text to replace.
    /// @throws std::bad_alloc If a command cannot grow.
    void apply_replace(PackageNode &node, const ReplaceRule &rule, const ArchTarget &target,
                       std::vector<std::string> &warnings) const;

    std::vector<ConfigureRule> configure_;
    std::vector<ReplaceRule> replace_;
    std::vector<OnlyRule> only_;
    /// @brief GCC `-march`/`-mtune` names that GCC's configure does not take, mapped to
    ///        names that make the same code.
    std::map<std::string, std::string, std::less<>> gcc_configure_names_;
};
} // namespace alfs::core
