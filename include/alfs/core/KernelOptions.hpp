#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{

struct BuildPlan;
struct PackageNode;

/// @brief Bit of KernelOption::allowed: the option may be off (`n`).
inline constexpr std::uint8_t kKernelStateOff = 1;
/// @brief Bit of KernelOption::allowed: the option may be a module (`m`).
inline constexpr std::uint8_t kKernelStateModule = 2;
/// @brief Bit of KernelOption::allowed: the option may be built in (`y`).
inline constexpr std::uint8_t kKernelStateBuiltin = 4;
/// @brief Every state: the option does not matter for the package.
inline constexpr std::uint8_t kKernelStateAny =
    kKernelStateOff | kKernelStateModule | kKernelStateBuiltin;

/// @brief One kernel configuration option a book page asks for.
///
/// @details Read from the `mconf`-style `<screen>` of a page's "Kernel
/// Configuration" section (`role="kernel"`): `[*]`, `<*/M>`, `< /*/M>`,
/// `[ ]`, `(*)`, `-*-`, or `(value)` in front of the prompt and the symbol in
/// brackets at the end (`[KVM]` or `[CONFIG_KVM]`).
struct KernelOption
{
    /// @brief Kconfig symbol without the `CONFIG_` prefix, such as `KVM`.
    std::string symbol;
    /// @brief States the page accepts (kKernelStateOff/Module/Builtin bits);
    ///        0 for an option that takes a value (see @ref value).
    std::uint8_t allowed = 0;
    /// @brief Value of a string or number option, such as `landlock`; empty otherwise.
    std::string value;
    /// @brief Menu prompt as the page shows it, such as `Kernel-based Virtual Machine support`.
    std::string prompt;
    /// @brief Prompts of the enclosing menus, outermost first.
    std::vector<std::string> menu_path;
    /// @brief `# ...` comment lines of the screen right before the option, joined by spaces.
    std::string comment;
    /// @brief Symbol of an enclosing option the page marks as optional (such as
    ///        `DRM_AMDGPU` for `DRM_AMDGPU_SI`): the option is set only when that
    ///        one is on. Empty when it applies unconditionally.
    std::string depends_on;
    /// @brief Section ID of another page the option was taken from (such as
    ///        `wireless-kernel`), empty when the page lists it itself.
    std::string via;

    // NOLINTNEXTLINE(modernize-use-constraints): enable_if inside nlohmann's macro.
    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(KernelOption, symbol, allowed, value, prompt,
                                                menu_path, comment, depends_on, via)
};

/// @brief What the build does with a consolidated kernel option.
enum class KernelOptionAction
{
    /// @brief Set to `y`.
    Enable,
    /// @brief Set to `m`.
    Module,
    /// @brief Set to `y` unless it already is `y` or `m`.
    EnableOrModule,
    /// @brief Set to `n`.
    Disable,
    /// @brief Turn a built-in `y` into `m`; leave `n` and `m`.
    NotBuiltin,
    /// @brief Nothing: every state is fine or the choice depends on the hardware.
    Optional,
    /// @brief Nothing: a value the user has to choose (such as `LSM`).
    Manual,
    /// @brief Nothing: the packages ask for states that exclude each other.
    Conflict
};

/// @brief One kernel option merged over every package that asks for it.
struct KernelRequirement
{
    /// @brief Kconfig symbol without the `CONFIG_` prefix.
    std::string symbol;
    /// @brief Intersection of the packages' accepted states; 0 for a value option
    ///        or a conflict.
    std::uint8_t allowed = 0;
    /// @brief Value of a value option (the first package's when they differ).
    std::string value;
    /// @brief Action the build takes.
    KernelOptionAction action = KernelOptionAction::Optional;
    /// @brief Menu prompt of the first package that lists it.
    std::string prompt;
    /// @brief Enclosing menus of the first package that lists it.
    std::vector<std::string> menu_path;
    /// @brief Node IDs of the packages that ask for it, in plan order.
    std::vector<std::string> packages;
    /// @brief The page comments, one per distinct text.
    std::vector<std::string> comments;
    /// @brief Optional enclosing option every asking package names (see
    ///        KernelOption::depends_on); empty when one package asks unconditionally.
    std::string depends_on;
    /// @brief Readable explanation of a conflict; empty otherwise.
    std::string conflict;
};

/// @brief Tells whether a node is the base book's kernel build (`ch-bootable-kernel`).
///
/// @param node Package node.
/// @return True for the LFS/MLFS kernel page.
/// @throws None.
[[nodiscard]] bool is_kernel_node(const PackageNode &node);

/// @brief Derives the build action from accepted states.
///
/// @param allowed Accepted states (kKernelState* bits); 0 means a value option.
/// @return Action for those states.
/// @throws None.
[[nodiscard]] KernelOptionAction kernel_option_action(std::uint8_t allowed);

/// @brief Writes accepted states the way the books do, such as `<*/M>` or `[*]`.
///
/// @param allowed Accepted states.
/// @param value Value of a value option.
/// @return Marker text.
/// @throws None.
[[nodiscard]] std::string kernel_states_marker(std::uint8_t allowed, std::string_view value);

/// @brief Names an action for listings, such as `built in` or `built in or module`.
///
/// @param action Action.
/// @return Lowercase description.
/// @throws None.
[[nodiscard]] std::string_view kernel_action_label(KernelOptionAction action);

/// @brief Merges the kernel options of packages into one entry per symbol.
///
/// @details The accepted states of the packages are intersected: `<*/M>` and
/// `[*]` give `y`, `< /*/M>` and `<*/M>` give `y` or `m`. When no state
/// remains the entry is a Conflict naming the packages. Value options with
/// different values are conflicts too.
///
/// @param packages Packages in plan order; only their `kernel_options` are read.
/// @return Requirements sorted by symbol.
/// @throws None.
[[nodiscard]] std::vector<KernelRequirement>
consolidate_kernel_options(const std::vector<const PackageNode *> &packages);

/// @brief Merges the kernel options of a plan's packages, in execution order.
///
/// @param plan Resolved plan.
/// @return Requirements sorted by symbol.
/// @throws None.
[[nodiscard]] std::vector<KernelRequirement> consolidate_kernel_options(const BuildPlan &plan);

/// @brief Encodes the requirements the build applies as `SYMBOL action` lines.
///
/// @details Optional, Manual, and Conflict entries are left out. The action
/// words are `y`, `m`, `ym`, `n`, and `nm` (see kernel_options_script()); an
/// entry with `depends_on` gets that symbol as a third word.
///
/// @param requirements Consolidated requirements.
/// @return Settings in symbol order.
/// @throws None.
[[nodiscard]] std::vector<std::string>
kernel_option_settings(const std::vector<KernelRequirement> &requirements);

/// @brief Builds the shell commands that apply settings to a configured kernel tree.
///
/// @details Runs in the kernel source directory after `.config` exists. A
/// setting with a third word is skipped unless that option is `y` or `m`:
/// `scripts/config` sets each symbol, `make olddefconfig` resolves the
/// dependencies, and every setting the result does not hold is reported on
/// standard error as `[KERNEL-OPTIONS] CONFIG_X is n, wanted y` (the build
/// goes on: the symbol may not exist in this kernel version or depend on
/// something else).
///
/// @param settings Lines from kernel_option_settings().
/// @return Script text, or an empty string when there are no settings.
/// @throws None.
[[nodiscard]] std::string kernel_options_script(const std::vector<std::string> &settings);

/// @brief Writes requirements as a Kconfig fragment (`CONFIG_X=y`, `# CONFIG_X is not set`).
///
/// @details `EnableOrModule` is written as `=y`; `NotBuiltin` as `=m`. Optional,
/// Manual, and Conflict entries are written as comments naming the packages,
/// so the fragment can be merged with `scripts/kconfig/merge_config.sh`.
///
/// @param requirements Consolidated requirements.
/// @return Fragment text ending in a newline.
/// @throws None.
[[nodiscard]] std::string
kernel_config_fragment(const std::vector<KernelRequirement> &requirements);

/// @brief Orders actions for listings: what the build sets first, then what it leaves.
///
/// @param action Action.
/// @return Rank, 0 first.
/// @throws None.
[[nodiscard]] int kernel_action_rank(KernelOptionAction action);

/// @brief Formats requirements as the text listing of `alfs-builder kernel-options`.
///
/// @details One group per action (kernel_action_rank() order) with a
/// heading; each option is one line with its symbol, book marker, and the
/// asking packages in parentheses, then its menu path and prompt, and its
/// condition, comments, and conflict when there are any.
///
/// @param requirements Consolidated requirements.
/// @return Text ending in a newline; a note when there are no requirements.
/// @throws None.
[[nodiscard]] std::string
format_kernel_requirements(const std::vector<KernelRequirement> &requirements);

/// @brief Gives the plan's kernel node the settings of the planned packages.
///
/// @details Fills `PackageNode::kernel_settings` of the kernel node (part of
/// its hash, so a changed set rebuilds the kernel) and adds a plan warning for
/// every conflict. Without a kernel node in the plan it only warns.
///
/// @param plan Resolved plan to update.
/// @return Number of settings the kernel node got.
/// @throws None.
std::size_t apply_kernel_package_options(BuildPlan &plan);

/// @brief Tells whether a symbol is a processor family of the 32-bit x86 kernel.
///
/// @details The "Processor family" choice of `arch/x86/Kconfig.cpu` since Linux 6.15:
/// M586TSC, M586MMX, M686, MPENTIUMII, MPENTIUMIII, MPENTIUMM, MPENTIUM4, MK6, MK7,
/// MCRUSOE, MEFFICEON, MGEODEGX1, MGEODE_LX, MCYRIXIII, MVIAC3_2, MVIAC7, and MATOM.
///
/// @param symbol Kconfig symbol without `CONFIG_`.
/// @return True for one of those families.
/// @throws None.
[[nodiscard]] bool is_x86_32_kernel_cpu(std::string_view symbol);

/// @brief Tells whether the kernel of a 32-bit x86 processor family needs an i686.
///
/// @param symbol Family from is_x86_32_kernel_cpu().
/// @return True for the families whose kernel needs a processor of family 6 or newer
///         (`X86_MINIMUM_CPU_FAMILY` 6), false for the others and for unknown symbols.
/// @throws None.
[[nodiscard]] bool x86_32_kernel_cpu_needs_i686(std::string_view symbol);

/// @brief Chooses the processor family of a plan's kernel.
///
/// @param target_arch Plan architecture, such as `i586`.
/// @param preset_kernel_cpu `kernel_cpu` of the target CPU preset, or empty.
/// @return For a 32-bit x86 architecture the preset's family, else `M686` for `i686` and
///         `M586TSC` for the others; empty for any other architecture (its kernel keeps
///         the book's processor settings).
/// @throws None.
[[nodiscard]] std::string kernel_cpu_family(std::string_view target_arch,
                                            std::string_view preset_kernel_cpu);

/// @brief Encodes the kernel settings that build a 32-bit x86 kernel for a processor family.
///
/// @details `64BIT n` (a 64-bit `[system].kernel_config` would otherwise keep the kernel
/// 64-bit), `HIGHMEM4G y` (the LFS book's kernel page asks a 32-bit system for it; without
/// it the kernel uses only about 880 MB of RAM), every other family of the choice `n`,
/// families older kernels have too (M486, MK8, MCORE2, ...), and @p family `y`: only when
/// the other members of a Kconfig choice are off does the wanted one win.
///
/// @param family Processor family from kernel_cpu_family().
/// @return Lines in the format of kernel_option_settings(); empty for an empty family.
/// @throws None.
[[nodiscard]] std::vector<std::string> kernel_cpu_settings(std::string_view family);

/// @brief Tells whether a settings line is one of kernel_cpu_settings().
///
/// @param setting Line of `PackageNode::kernel_settings`.
/// @return True when its symbol is `64BIT`, `HIGHMEM4G`, or a processor family of the
///         32-bit kernel.
/// @throws None.
[[nodiscard]] bool is_kernel_cpu_setting(std::string_view setting);

/// @brief Finds the processor family that a kernel node's settings select.
///
/// @param settings `PackageNode::kernel_settings` of the kernel node.
/// @return The family kernel_cpu_settings() turned on, or empty when there is none.
/// @throws None.
[[nodiscard]] std::string kernel_cpu_setting_family(const std::vector<std::string> &settings);

/// @brief Gives the plan's kernel node the settings of a 32-bit x86 processor family.
///
/// @details Replaces the settings of the same symbols that apply_kernel_package_options()
/// gave it (a package chooses neither the processor nor these 32-bit settings) and appends
/// kernel_cpu_settings(). The
/// settings are part of the kernel node's hash, so another family rebuilds the kernel.
/// Nothing changes for an empty family or a plan without a kernel node.
///
/// @param plan Resolved plan to update.
/// @param family Processor family from kernel_cpu_family().
/// @return Number of settings added.
/// @throws None.
std::size_t apply_kernel_cpu_settings(BuildPlan &plan, std::string_view family);

} // namespace alfs::core
