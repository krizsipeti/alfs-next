#pragma once
#include "alfs/core/Accounts.hpp"
#include "alfs/core/FirmwareSettings.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::core
{
/// @brief Build-plan system settings type updated by explicit TOML overrides.
struct SystemConfig;
/// @brief Processor a system is built for (alfs/core/CpuPreset.hpp).
struct CpuPreset;

/// @brief Compiler and linker flags resolved from a build optimization preset.
struct OptimizationFlags
{
    /// @brief C compiler flags.
    std::string cflags;
    /// @brief C++ compiler flags.
    std::string cxxflags;
    /// @brief Linker flags.
    std::string ldflags;
    /// @brief Rust compiler flags.
    std::string rustflags;
};

/// @brief Returns the flags of a built-in optimization preset.
/// @details The one place the `safe`, `aggressive`, and `native` flags are spelled
/// out; the configuration and the menu's preset labels both read them from here.
/// They hold no target CPU flags (DistroConfig::effective_optimization_flags adds them).
/// @param preset `none`, `safe`, `aggressive`, or `native`.
/// @return Its flags (empty for `none`), or nothing for `custom` and unknown names.
/// @throws None.
[[nodiscard]] std::optional<OptimizationFlags> builtin_optimization_flags(std::string_view preset);

/// @brief Describes an optimization preset for a picker: `safe (-O2 -pipe)` and so on.
/// @param preset Preset name.
/// @return The name, with the C flags in parentheses for `safe`, `aggressive`, and `native`.
/// @throws None.
[[nodiscard]] std::string optimization_preset_label(std::string_view preset);

/// @brief Checks whether a profile name is supported by the planner.
///
/// @param profile Profile identifier to validate.
/// @return True when the profile is supported.
constexpr bool is_supported_profile(std::string_view profile)
{
    return profile == "lfs" || profile == "mlfs" || profile == "glfs" || profile == "blfs-lfs" ||
           profile == "blfs-mlfs" || profile == "slfs-lfs" || profile == "slfs-mlfs";
}

/// @brief Checks whether a profile uses the MLFS base book.
///
/// @param profile Profile identifier to inspect.
/// @return True when the profile selects the MLFS base.
constexpr bool profile_uses_mlfs_base(std::string_view profile)
{
    return profile == "mlfs" || profile == "glfs" || profile == "blfs-mlfs" ||
           profile == "slfs-mlfs";
}

/// @brief Checks a `[books].*_revision` value before it is handed to Git.
///
/// @details Accepts an empty value (no pin) and commit hashes, tags, and
/// branch names made of letters, digits, and `.`, `_`, `/`, `+`, `-`, except
/// names that start with `-` or `/` (which Git would read as an option or a
/// path) or contain `..`.
///
/// @param revision Configured revision.
/// @return True when the value may be used as a revision.
/// @throws None.
[[nodiscard]] bool is_valid_book_revision(std::string_view revision);

/// @brief Stores distribution, book, build, and system settings loaded from TOML.
struct DistroConfig
{
    std::string name = "custom-lfs";
    std::string profile = "lfs";
    std::string target_arch = "x86_64";
    /// @brief ID of the CPU preset the system is built for (docs/cpu-presets.md); empty builds
    ///        for the generic processor of `target_arch`.
    /// @details The preset limits `target_arch` to the architectures the processor runs and
    /// adds its flags to the `safe` and `aggressive` optimization presets.
    std::string target_cpu;
    /// @brief CPU preset files and directories (`*.toml`) read after the shipped
    ///        `rules/cpu_presets/`; relative paths start at the working directory.
    std::vector<std::string> cpu_preset_paths;
    std::string init_system = "systemd";
    int jobs = 8;
    /// @brief Lowers each package's job count so its compiler jobs fit in memory; `jobs` is the
    ///        upper limit.
    bool adaptive_jobs = false;
    /// @brief MiB kept free for the host while `adaptive_jobs` chooses (0 to 1048576).
    int memory_reserve_mb = 2048;
    /// @brief Where package trees are built: `sources`, `auto`, `ram`, or `disk`.
    std::string build_tree_placement = "sources";
    /// @brief Fast disk directory for `disk` and `auto` placement; empty for none.
    std::string build_tree_dir;
    /// @brief Optional persistent directory for verified downloaded source artifacts.
    std::string cache_dir;
    /// @brief Optional host directory of prefetched sources checked before any download.
    ///
    /// The directory is a local mirror of the sources directory (comparable to the
    /// `SRC_ARCHIVE` variable of `jhalfs`): every entry is checksum-verified before
    /// it is copied into the sources directory.
    std::string source_cache_dir;
    /// @brief Extra download attempts after a transient failure (0-20).
    int download_retries = 4;
    /// @brief Seconds a download may spend connecting to a server (1-600).
    int download_timeout = 30;
    /// @brief Packages whose build tree is kept under /usr/src after a successful build.
    ///
    /// Entries are node IDs (`lfs:ch-bootable-kernel`) or package names (`linux`),
    /// matched case-insensitively.
    std::vector<std::string> keep_build_trees;

    /// @brief Original URL prefixes mapped to replacement mirror prefixes.
    ///
    /// Keys are canonical URL prefixes recorded in the build plan, values are the
    /// replacement prefixes used first. A failed mirror falls back to the original
    /// upstream URL automatically, and the longest matching key wins.
    std::map<std::string, std::string> mirrors;

    /// @brief Values of book placeholders (`[replaceables]`), keyed as `<name>`.
    ///
    /// Keys are written like the book writes them (`<username>`, `<wlan0>`);
    /// `rules/placeholders.toml` maps other spellings of the same value onto
    /// one key. A value fills every command that uses the placeholder; an
    /// empty value overrides a rules default and keeps those commands out.
    std::map<std::string, std::string> replaceables;

    /// @brief `[firmware]`: release tags and expected digests of the kernel's built-in firmware.
    FirmwareSettings firmware;

    // Local directories
    std::string lfs_dir = "./books/lfs";
    std::string mlfs_dir = "./books/mlfs";
    std::string blfs_dir = "./books/blfs";
    std::string glfs_dir = "./books/glfs";
    std::string slfs_dir = "./books/slfs";

    // Remote Git repositories & optional branches/tags
    std::string lfs_repo = "https://git.linuxfromscratch.org/lfs.git";
    std::string mlfs_repo = "https://git.linuxfromscratch.org/lfs.git";
    std::string blfs_repo = "https://git.linuxfromscratch.org/blfs.git";
    std::string glfs_repo = "https://github.com/glfs-book/glfs";
    std::string slfs_repo = "https://github.com/glfs-book/slfs";

    std::string lfs_branch;
    std::string blfs_branch;
    std::string glfs_branch;
    std::string slfs_branch;
    /// @brief Commit, tag, or branch the LFS checkout is pinned to; empty follows `lfs_branch`.
    ///
    /// A pinned checkout is detached at the revision, `fetch` checks it out (fetching it
    /// first when needed), and loading the books refuses a checkout at another commit.
    std::string lfs_revision;
    /// @brief Commit, tag, or branch the MLFS checkout is pinned to; empty follows `multilib`.
    std::string mlfs_revision;
    /// @brief Commit, tag, or branch the BLFS checkout is pinned to; empty follows `blfs_branch`.
    std::string blfs_revision;
    /// @brief Commit, tag, or branch the GLFS checkout is pinned to; empty follows `glfs_branch`.
    std::string glfs_revision;
    /// @brief Commit, tag, or branch the SLFS checkout is pinned to; empty follows `slfs_branch`.
    std::string slfs_revision;
    /// @brief Optional TOML file defining custom packages (custom:<id>).
    std::string custom_file;
    /// @brief Directories of BLFS-format pages laid out like blfs-xml, added to the BLFS book.
    /// @details A page whose id is already in the book replaces it; versions come
    /// from the overlay's `.ent` files and the pages' own DOCTYPE entities.
    std::vector<std::string> blfs_overlay;

    bool include_recommended = true;
    bool include_optional = false;
    /// @brief BLFS mail transfer agent selected for the virtual server-mail dependency.
    std::string mta = "postfix";
    /// @brief Package test selection: none, critical toolchain packages, or all packages.
    std::string test_level = "none";
    /// @brief Legacy mirror of test_level for callers that still use a boolean setting.
    bool run_tests = false;
    /// @brief Removes obsolete Libtool archive files after successful chroot package builds.
    bool del_la_files = false;
    /// @brief Strips debug symbols from binaries and libraries after the build completes.
    bool strip_binaries = false;
    /// @brief Saves a rootfs archive immediately after Chapter 7 setup completes.
    bool save_temp_system = false;
    /// @brief Destination path for the temporary Chapter 7 rootfs snapshot.
    std::string temp_system_output = "./alfs-temp-system.tar.zst";
    /// @brief Records per-package installed file manifests in logs/manifests/.
    bool track_files = true;
    /// @brief File tracking method: "auto", "overlay", or "snapshot".
    std::string track_method = "auto";
    /// @brief Binary package output format ("none", "tar.zst", "deb", or "pacman").
    std::string package_format = "none";
    /// @brief Output directory for generated binary packages.
    std::string package_dir = "./packages";
    /// @brief Optimization preset applied to eligible chroot package builds.
    std::string optimize_preset = "none";
    /// @brief Custom C compiler flags used by the custom optimization preset.
    std::string cflags;
    /// @brief Custom C++ compiler flags used by the custom optimization preset.
    std::string cxxflags;
    /// @brief Custom linker flags used by the custom optimization preset.
    std::string ldflags;
    /// @brief Custom Rust compiler flags used by the custom optimization preset.
    std::string rustflags;
    /// @brief Output path for the generated disk image.
    std::string image_output = "./alfs-disk.img";
    /// @brief Disk image format, either raw or qcow2.
    std::string image_format = "raw";
    /// @brief Boot mode, either hybrid, uefi, or bios.
    std::string image_boot_mode = "hybrid";
    /// @brief Disk image size, such as auto, 4G, or 8192M.
    std::string image_size = "auto";
    /// @brief EFI System Partition size in MiB.
    std::uint64_t image_esp_size_mb = 256;
    /// @brief Whether to generate an initramfs when one is missing.
    bool image_generate_initramfs = true;
    /// @brief Kernel command line used for the generated image.
    std::string image_kernel_cmdline = "rw quiet";

    std::string hostname = "lfs";
    std::string timezone = "UTC";
    std::string locale = "C.UTF-8";
    std::string keymap = "us";
    std::string paper_size = "A4";
    std::string kernel_config;
    /// @brief Whether `plan` makes the kernel build turn on the kernel options
    ///        the planned packages' "Kernel Configuration" sections ask for.
    bool kernel_package_options = false;
    /// @brief Kernel version: `book` (default), `latest`, `latest-lts`, or an explicit `X.Y[.Z]`.
    ///
    /// Anything but `book` is resolved by `fetch` (kernel.org) into the version
    /// lock next to this file, and overrides the base book's `linux-*` entities.
    std::string kernel_version = "book";
    /// @brief Chapter 5 Linux API headers: `same` (follow kernel_version) or `book`.
    std::string kernel_headers = "same";
    /// @brief Glibc locales to install: "full" (every supported locale) or "minimal".
    std::string locale_set = "full";
    /// @brief Optional console font (for example `Lat2-Terminus16`).
    std::string console_font;
    /// @brief Kernel console log level 1-8, or 0 to keep the kernel default.
    int console_loglevel = 0;
    /// @brief Optional host file installed as the target's /etc/fstab.
    std::string fstab_file;
    /// @brief Whether console_font was explicitly present in the loaded TOML.
    bool console_font_configured = false;
    /// @brief Whether console_loglevel was explicitly present in the loaded TOML.
    bool console_loglevel_configured = false;
    /// @brief Whether fstab_file was explicitly present in the loaded TOML.
    bool fstab_file_configured = false;
    /// @brief Whether hostname was explicitly present in the loaded TOML.
    bool hostname_configured = false;
    /// @brief Whether timezone was explicitly present in the loaded TOML.
    bool timezone_configured = false;
    /// @brief Whether locale was explicitly present in the loaded TOML.
    bool locale_configured = false;
    /// @brief Whether keymap was explicitly present in the loaded TOML.
    bool keymap_configured = false;
    bool kernel_config_configured = false;
    /// @brief Whether root_device was explicitly present in the loaded TOML.
    bool root_device_configured = false;
    /// @brief Whether root_fstype was explicitly present in the loaded TOML.
    bool root_fstype_configured = false;
    std::string root_device = "/dev/sda2";
    std::string root_fstype = "ext4";
    /// @brief Network configuration the target gets: "none", "dhcp", or "static".
    ///
    /// When the key is missing, "static" is assumed if `ip_address` is set.
    std::string network_mode = "none";
    /// @brief Whether network_mode was present or inferred from `ip_address`.
    bool network_mode_configured = false;
    /// @brief Optional network interface name override.
    std::string network_device;
    /// @brief Optional static IPv4 address and prefix override.
    std::string ip_address;
    /// @brief Optional static network gateway override.
    std::string gateway;
    /// @brief Optional DNS server override.
    std::string dns_server;
    /// @brief Optional secondary DNS server override.
    std::string secondary_dns_server;
    /// @brief Optional DNS domain-name override.
    std::string domain_name;
    /// @brief Whether network_device was explicitly present in the loaded TOML.
    bool network_device_configured = false;
    /// @brief Whether ip_address was explicitly present in the loaded TOML.
    bool ip_address_configured = false;
    /// @brief Whether gateway was explicitly present in the loaded TOML.
    bool gateway_configured = false;
    /// @brief Whether dns_server was explicitly present in the loaded TOML.
    bool dns_server_configured = false;
    /// @brief Whether secondary_dns_server was explicitly present in the loaded TOML.
    bool secondary_dns_server_configured = false;
    /// @brief Whether domain_name was explicitly present in the loaded TOML.
    bool domain_name_configured = false;

    std::vector<std::string> selected_packages;

    /// @brief Login accounts: `[system].root_password_hash` and the `[[users]]` entries.
    ///
    /// Only crypt(3) hashes are stored, never plain text. `build` applies them in
    /// its own resumable step after the packages; the first user's name is the
    /// default of the `<username>` book placeholder.
    AccountSettings accounts;

    /// @brief Directory of the file this configuration was loaded from; not saved.
    ///
    /// The version lock (`alfs-versions.lock`) lives here. Empty for an
    /// in-memory configuration, which then uses the working directory.
    std::string config_dir;

    /// @brief What load_from_file() noticed but did not stop on: unknown tables and keys
    ///        (usually typos). Not saved; commands print them to stderr.
    std::vector<std::string> load_warnings;

    /// @brief Loads distribution settings from a TOML file.
    ///
    /// @param path Path to the TOML configuration file.
    /// @return Parsed settings and explicit-field metadata.
    /// @throws std::runtime_error If the configuration cannot be parsed.
    static DistroConfig load_from_file(const std::string &path);

    /// @brief Saves the current settings as TOML and synchronizes the legacy test flag.
    ///
    /// @details The file is replaced atomically through `write_file_atomically`
    /// (temporary file, fsync, rename, fsync of the directory; through a
    /// symbolic link its target is replaced). With a password hash in
    /// `accounts` or a package password in `replaceables` it gets mode 0600
    /// from the start, otherwise it keeps its mode.
    ///
    /// @param path Destination path for the configuration file.
    /// @throws std::runtime_error If test_level is invalid or the file cannot be written; the
    ///         old file is then unchanged.
    void save_to_file(const std::string &path);

    /// @brief Serializes the settings as the TOML text `save_to_file` writes.
    ///
    /// @return TOML document; `run_tests` follows `test_level` in the output.
    /// @throws std::runtime_error If test_level is invalid.
    [[nodiscard]] std::string to_toml() const;

    /// @brief Applies explicitly configured system values to a build plan.
    ///
    /// @param system System settings stored in the loaded build plan.
    void apply_system_overrides(SystemConfig &system) const;

    /// @brief Resolves the selected optimization preset into four environment flags.
    ///
    /// @details `safe` and `aggressive` add the target CPU's compiler flags to the C and C++
    /// flags and its `-C target-cpu` to the Rust flags; `none` stays empty (the book's
    /// defaults) and `custom` uses the configured flags as written.
    ///
    /// @param cpu The preset `target_cpu` names (see resolve_target_cpu()), or nullptr when
    ///        `target_cpu` is empty.
    /// @return Empty, preset, or user-supplied compiler and linker flags.
    /// @throws std::runtime_error If optimize_preset is not a supported value, @p cpu does not
    ///         match `target_cpu`, or `native` is combined with a target CPU.
    [[nodiscard]] OptimizationFlags effective_optimization_flags(const CpuPreset *cpu) const;
};
} // namespace alfs::core
