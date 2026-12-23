#pragma once

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/PlaceholderRules.hpp"
#include "alfs/runner/Executor.hpp"

#include <CLI/CLI.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace alfs::cli
{

/// @brief Default configuration file used by every subcommand's `-c,--config`.
inline constexpr const char *kDefaultConfigPath = "distro.toml";

/// @brief Default cycle-breaker rules used by `plan` and `add`; `menu` reads
///        `placeholders.toml` from the same directory.
inline constexpr const char *kDefaultRulesPath = "rules/cycle_breakers.toml";

/// @brief Sets the build tree placement of a build from its options or the configuration.
///
/// @param placement `--build-tree` value, or empty for `[build].build_tree_placement`.
/// @param directory `--build-tree-dir` value, or empty for `[build].build_tree_dir`.
/// @param config Loaded configuration.
/// @param build Build options receiving the placement and the absolute fast disk path.
/// @throws std::runtime_error For an unknown placement, or `disk` without a directory.
void apply_build_tree_placement(const std::string &placement, const std::string &directory,
                                const core::DistroConfig &config, runner::BuildOptions &build);

/// @brief Validator for `--test-level` (none, critical, or all).
/// @return CLI11 membership validator.
/// @throws None.
[[nodiscard]] CLI::IsMember test_level_validator();

/// @brief Validator for `--track-method` (auto, overlay, or snapshot).
/// @return CLI11 membership validator.
/// @throws None.
[[nodiscard]] CLI::IsMember track_method_validator();

/// @brief Loads a configuration file, or returns defaults when it does not exist.
///
/// @param path Configuration file path.
/// @return Loaded configuration, or a default-constructed one.
/// @throws std::runtime_error If an existing file cannot be parsed.
[[nodiscard]] core::DistroConfig load_config_if_present(const std::string &path);

/// @brief Loads distro.toml and prints its load warnings (unknown keys) to stderr.
/// @param path Configuration file.
/// @return Parsed settings.
/// @throws std::runtime_error If the file cannot be parsed or a value is invalid.
[[nodiscard]] core::DistroConfig load_distro_config(const std::string &path);

/// @brief Tells whether the `--config` file of a command should be read.
///
/// @details The default `distro.toml` may be missing (the command then uses
/// defaults), but a file named with `--config` must exist: a typo must not
/// silently build with default settings.
///
/// @param values Parsed options of a command with a `config` option.
/// @return True when the file exists.
/// @throws std::runtime_error If `--config` was given and the file does not exist.
[[nodiscard]] bool config_file_present(const core::OptionValues &values);

/// @brief Loads the `--config` file, or returns defaults when the default file is missing.
/// @param values Parsed options of a command with a `config` option.
/// @return Loaded configuration, or a default-constructed one.
/// @throws std::runtime_error If `--config` names a missing file or the file cannot be parsed.
[[nodiscard]] core::DistroConfig load_config_option(const core::OptionValues &values);

/// @brief Resolves `[system].kernel_version` against kernel.org into the version lock.
///
/// @details Does nothing for `book`; an explicit version that is already locked
/// is not asked again; `latest`/`latest-lts` are resolved anew. Reported as the
/// `kernel` step event.
///
/// @param config Configuration (its directory holds the lock).
/// @throws std::runtime_error If kernel.org cannot be reached or lists no such version.
void resolve_kernel_version(const core::DistroConfig &config);

/// @brief Refuses a kernel version request that `fetch` has not resolved yet.
///
/// @param config Configuration with `[system].kernel_version`.
/// @throws std::runtime_error If the request is not `book` and the version lock has no
///         matching entry.
void require_kernel_lock(const core::DistroConfig &config);

/// @brief Loads the book placeholder rules that sit next to the cycle-breaker rules.
///
/// @param rules_path Cycle-breaker rules file; `placeholders.toml` is read from its directory.
/// @return Parsed rules, empty when the file is absent.
/// @throws std::runtime_error If the placeholder rules are invalid.
[[nodiscard]] core::PlaceholderRules load_placeholder_rules(const std::string &rules_path);

/// @brief Loads the base book (LFS or MLFS) that the configured profile builds on.
///
/// @details Only one base book is ever loaded: MLFS for the multilib profiles
/// (`mlfs`, `blfs-mlfs`, `slfs-mlfs`, `glfs`), LFS otherwise.
///
/// @param config Distribution settings naming the profile and the book checkouts.
/// @param placeholder_rules Aliases and defaults of book placeholders.
/// @param warnings Receives the loader's warnings when given, else they go to stderr.
/// @return Parsed nodes of the base book; empty when its checkout is absent.
/// @throws std::runtime_error If a book XML file is invalid.
[[nodiscard]] std::vector<core::PackageNode>
load_base_book(const core::DistroConfig &config, const core::PlaceholderRules &placeholder_rules,
               std::vector<std::string> *warnings = nullptr);

/// @brief How load_configured_packages() treats a tracked custom package without a locked
///        release (`custom-update` not run since its `[package.source]` was added or changed).
enum class CustomLocks : std::uint8_t
{
    /// @brief Refuse it: `plan` and `add` build what they load.
    Required,
    /// @brief Load it without its upstream source and warn: the menu and `installed` only
    ///        show it.
    Optional
};

/// @brief Loads the profile's base book, the other configured books and the custom package file.
///
/// @details Book placeholders are filled with the `[replaceables]` values
/// and the rules' defaults for each book. Of LFS and MLFS only the base book
/// of the configured profile is loaded.
///
/// @param config Distribution settings naming the book checkouts.
/// @param placeholder_rules Aliases and defaults of book placeholders.
/// @param warnings Receives the loaders' warnings (such as replaced BLFS pages);
///        nullptr prints them to standard error.
/// @param custom_locks Whether a tracked custom package needs its locked release.
/// @return Parsed package nodes from every configured source.
/// @throws std::runtime_error If a repository, book XML file, or the custom packages file is
///         invalid, or, with CustomLocks::Required, a tracked custom package has no usable
///         locked release.
[[nodiscard]] std::vector<core::PackageNode> load_configured_packages(
    const core::DistroConfig &config, const core::PlaceholderRules &placeholder_rules,
    std::vector<std::string> *warnings = nullptr, CustomLocks custom_locks = CustomLocks::Required);

/// @brief Resolves the configured selection into a build plan.
///
/// @param packages Every loaded package node.
/// @param config Distribution settings and package selection.
/// @param rules_path Cycle-breaker rules file.
/// @param optional_flags_path Optional-dependency flag rules; empty selects
///        `optional_flags.toml` next to @p rules_path.
/// @details The arch rules (`arch_rules.toml` next to @p rules_path) adapt the plan
/// to `[distro].target_arch` and the `target_cpu` preset (core::ArchRules).
/// @return Resolved plan in execution order; with `[system].kernel_package_options`
///         its kernel node carries the packages' kernel settings
///         (core::apply_kernel_package_options()).
/// @throws std::runtime_error If a rule file or a CPU preset file is invalid, the target
///         CPU is unknown, or resolution fails.
[[nodiscard]] core::BuildPlan resolve_plan(const std::vector<core::PackageNode> &packages,
                                           const core::DistroConfig &config,
                                           const std::string &rules_path,
                                           const std::string &optional_flags_path);

/// @brief Embeds the base book's host checks and bootstrap setup into a plan.
///
/// @details Stores the book's `version-check.sh`, the Chapter 4/7 setup
/// commands, and gives every HostCrossUser node the cross-toolchain
/// environment preamble.
///
/// @param plan Plan to complete.
/// @param host_book Path of the LFS or MLFS book checkout.
/// @param uses_mlfs_base Whether @p host_book is the MLFS book.
/// @param init_system Active init system (`systemd` or `sysv`).
/// @throws std::runtime_error If the book's setup pages cannot be read.
void attach_host_setup(core::BuildPlan &plan, const std::string &host_book, bool uses_mlfs_base,
                       const std::string &init_system);

/// @brief Whether configured_optimization_flags() checks that this host can build the
///        target CPU.
enum class TargetCpuCheck : std::uint8_t
{
    /// @brief Refuse a target CPU this host cannot build: commands that compile packages
    ///        here (`build`, `add`).
    Host,
    /// @brief Only warn about one: `plan`, whose plan may be built on another host.
    Warn,
    /// @brief Do not look at the host: `status`, a dry run.
    None
};

/// @brief Computes the `[build]` optimization flags with the processor `[distro].target_cpu`
///        names.
///
/// @details `build`, `status`, and `add` must compute the same flags, because they are part
/// of every eligible node hash. The CPU presets are read only when a target CPU is set; their
/// warnings go to stderr. The books build for the host's architecture, so the host check
/// requires `target_arch` to be this host's architecture (or, on an x86_64 host, i686 or
/// i586) and its processor to have every instruction-set extension of the preset (a build
/// runs what it compiles: configure checks and test suites).
///
/// @param config Loaded configuration.
/// @param check Whether to refuse, warn about, or ignore a target CPU this host cannot build.
/// @return Flags for the package environment.
/// @throws std::runtime_error If the presets cannot be read, the target CPU is unknown or does
///         not run `target_arch`, the optimization preset is invalid or `native` with a target
///         CPU, or (with TargetCpuCheck::Host) this host cannot build for the target CPU.
[[nodiscard]] core::OptimizationFlags
configured_optimization_flags(const core::DistroConfig &config, TargetCpuCheck check);

/// @brief Refuses to build a plan for an architecture this host cannot build.
///
/// @details The books build for the host's architecture, so `target_arch` must be this
/// host's (`uname -m`); an x86_64 alfs-builder also builds 32-bit x86 systems (i686, i586),
/// whose chroot steps run as 32-bit programs, but not in live mode. For such a plan,
/// @p check_tools runs the `ia32` checks of `doctor`: the kernel runs 32-bit programs (IA32
/// emulation), and alfs-next was built with its 32-bit preload libraries. An empty
/// `target_arch` (a plan of an older alfs-next) is not checked.
///
/// @param target_arch `target_arch` of the plan.
/// @param live True for live mode (the running system is the target).
/// @param check_tools False with `--skip-tool-check`: only the architecture is checked.
/// @throws std::runtime_error If this host does not build for @p target_arch, live mode
///         gets a 32-bit plan, or a required `ia32` check fails.
void require_host_builds_arch(const std::string &target_arch, bool live, bool check_tools);

/// @brief Refuses to start a build when required host programs are missing.
///
/// @details Runs the "core" checks of `doctor` (programs, versions, kernel,
/// and for staged targets a rootless sandbox test). Warnings are printed but
/// do not stop the build.
///
/// @param live True for live mode (no rootless sandbox checks; setpriv).
/// @throws std::runtime_error When a required check fails.
void require_host_tools(bool live);

} // namespace alfs::cli
