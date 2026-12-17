#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/PlaceholderRules.hpp"
#include "alfs/core/SystemConfig.hpp"
#include "alfs/parser/BookFetcher.hpp"
#include "TestTempDir.hpp"

#include <array>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

#ifndef ALFS_SOURCE_DIR
#define ALFS_SOURCE_DIR "."
#endif

namespace
{
/// @brief Creates a fresh empty `.toml` file in the temporary directory.
/// @param stem File name prefix; a trailing '-' is dropped.
/// @return Path of the new file; the caller removes it.
/// @throws std::runtime_error If it cannot be created.
std::filesystem::path temporary_path(std::string stem)
{
    if (stem.ends_with('-'))
        stem.pop_back();
    return alfs::test::make_temp_file(stem, ".toml");
}

/// @brief Writes a text file.
/// @param path Destination.
/// @param text Contents.
/// @throws None.
void write_text(const std::filesystem::path &path, const std::string &text)
{
    std::ofstream file(path);
    file << text;
}

/// @brief Tells whether loading a configuration text throws std::runtime_error.
/// @param path Scratch file.
/// @param text Configuration text.
/// @return True when the text is rejected.
/// @throws None.
bool config_rejected(const std::filesystem::path &path, const std::string &text)
{
    write_text(path, text);
    try
    {
        (void)alfs::core::DistroConfig::load_from_file(path.string());
    }
    catch (const std::runtime_error &)
    {
        return true;
    }
    return false;
}

/// @brief Runs a shell command and fails the test when it does not succeed.
/// @param command Command line; the caller quotes its paths.
/// @throws std::runtime_error If the command fails.
void run_or_fail(const std::string &command)
{
    if (std::system(command.c_str()) != 0)
        throw std::runtime_error("Command failed: " + command);
}

/// @brief Checks `[books].*_revision` parsing, validation, and round trip.
/// @throws std::runtime_error If a valid file cannot be loaded or saved.
void test_book_revisions()
{
    const auto path = temporary_path("alfs-revisions-");
    write_text(path, "[books]\nblfs_revision = \"r12.2\"\nmlfs_revision = \"4f1c2d9e\"\n");
    auto config = alfs::core::DistroConfig::load_from_file(path.string());
    assert(config.blfs_revision == "r12.2" && config.mlfs_revision == "4f1c2d9e");
    assert(config.lfs_revision.empty() && config.glfs_revision.empty());
    config.slfs_revision = "main";
    config.save_to_file(path.string());
    const auto saved = alfs::core::DistroConfig::load_from_file(path.string());
    assert(saved.blfs_revision == "r12.2" && saved.slfs_revision == "main" &&
           saved.lfs_revision.empty());
    const auto repos = alfs::parser::BookFetcher::default_repos(saved);
    assert(repos[1].revision == "4f1c2d9e" && repos[1].branch == "multilib");
    assert(repos[2].revision == "r12.2" && repos[0].revision.empty());
    assert(config_rejected(path, "[books]\nlfs_revision = \"--upload-pack=touch\"\n"));
    assert(config_rejected(path, "[books]\nlfs_revision = \"a b\"\n"));
    assert(config_rejected(path, "[books]\nlfs_revision = \"main..x\"\n"));
    // Repositories and branches reach Git as arguments, too.
    assert(config_rejected(path, "[books]\nblfs_repo = \"--upload-pack=touch\"\n"));
    assert(config_rejected(path, "[books]\nblfs_branch = \"--orphan=x\"\n"));
    assert(config_rejected(path, "[books]\nlfs_branch = \"a b\"\n"));
    std::filesystem::remove(path);
}

/// @brief Clones a local repository pinned to a tag, moves the pin, and validates checkouts.
/// @throws std::runtime_error If git fails or a checkout is not where the pin says.
void test_pinned_checkout()
{
    const std::filesystem::path root = alfs::test::make_temp_dir("alfs-pin");
    const std::filesystem::path origin = root / "origin";
    const std::string git =
        "git -c user.name=alfs -c user.email=alfs@example.invalid -C '" + origin.string() + "' ";
    std::filesystem::create_directories(origin);
    run_or_fail("git init -q -b main '" + origin.string() + "'");
    run_or_fail(git + "commit -q --allow-empty -m first && " + git + "tag v1");
    run_or_fail(git + "commit -q --allow-empty -m second");

    alfs::core::DistroConfig config;
    config.profile = "blfs-lfs";
    config.blfs_dir = (root / "blfs").string();
    config.blfs_repo = origin.string();
    config.blfs_revision = "v1";
    const auto blfs = [&]
    {
        return alfs::parser::BookFetcher::default_repos(config)[2];
    };
    alfs::parser::BookFetcher::sync_repo(blfs());
    const std::string tagged = alfs::parser::BookFetcher::current_revision(blfs());
    assert(tagged == alfs::parser::BookFetcher::resolve_revision(blfs()));
    alfs::parser::BookFetcher::validate_repositories(config);

    config.blfs_revision = "main";
    bool moved_pin_rejected = false;
    try
    {
        alfs::parser::BookFetcher::validate_repositories(config);
    }
    catch (const std::runtime_error &)
    {
        moved_pin_rejected = true;
    }
    assert(moved_pin_rejected);
    alfs::parser::BookFetcher::sync_repo(blfs(), true);
    assert(alfs::parser::BookFetcher::current_revision(blfs()) != tagged);
    alfs::parser::BookFetcher::validate_repositories(config);

    config.blfs_revision = tagged;
    alfs::parser::BookFetcher::sync_repo(blfs());
    assert(alfs::parser::BookFetcher::current_revision(blfs()) == tagged);

    // A revision the origin does not have fails the fetch; the checkout must
    // not move to whatever an earlier fetch left in FETCH_HEAD.
    config.blfs_revision = "no-such-revision";
    bool missing_rejected = false;
    try
    {
        alfs::parser::BookFetcher::sync_repo(blfs(), true);
    }
    catch (const std::runtime_error &error)
    {
        missing_rejected = std::string(error.what()).find("no commit, tag, or branch") !=
                           std::string::npos;
    }
    assert(missing_rejected);
    config.blfs_revision = tagged;
    assert(alfs::parser::BookFetcher::current_revision(blfs()) == tagged);
    std::filesystem::remove_all(root);
}

/// @brief Checks that only the profile's base book is validated, and that it is the right flavour.
///
/// @details A local repository has a plain tag and a multilib tag (glibc's
/// page installs `/usr/lib32`). The MLFS base accepts only the multilib one
/// and the LFS base only the plain one; the unused base book is ignored.
/// @throws std::runtime_error If git cannot set up the repository.
void test_base_book_flavour()
{
    const std::filesystem::path root = alfs::test::make_temp_dir("alfs-flavour");
    const std::filesystem::path origin = root / "origin";
    const std::string git =
        "git -c user.name=alfs -c user.email=alfs@example.invalid -C '" + origin.string() + "' ";
    std::filesystem::create_directories(origin / "chapter08");
    run_or_fail("git init -q -b main '" + origin.string() + "'");
    write_text(origin / "chapter08" / "glibc.xml", "<screen>--libdir=/usr/lib</screen>\n");
    run_or_fail(git + "add -A && " + git + "commit -q -m plain && " + git + "tag plain");
    write_text(origin / "chapter08" / "glibc.xml", "<screen>--libdir=/usr/lib32</screen>\n");
    run_or_fail(git + "commit -q -am multilib && " + git + "tag ml && " + git + "branch multilib");

    alfs::core::DistroConfig config;
    config.lfs_dir = (root / "lfs").string();
    config.lfs_repo = origin.string();
    config.mlfs_dir = (root / "mlfs").string();
    config.mlfs_repo = origin.string();
    const auto rejected = [&config]
    {
        try
        {
            alfs::parser::BookFetcher::validate_repositories(config);
        }
        catch (const std::runtime_error &error)
        {
            return std::string(error.what()).find("multilib") != std::string::npos;
        }
        return false;
    };

    config.profile = "mlfs";
    config.lfs_revision = "no-such-revision";
    config.mlfs_revision = "plain";
    alfs::parser::BookFetcher::sync_repo(alfs::parser::BookFetcher::default_repos(config)[1]);
    assert(rejected());
    config.mlfs_revision = "ml";
    alfs::parser::BookFetcher::sync_repo(alfs::parser::BookFetcher::default_repos(config)[1]);
    alfs::parser::BookFetcher::validate_repositories(config);

    config.profile = "blfs-lfs";
    config.lfs_revision = "ml";
    alfs::parser::BookFetcher::sync_repo(alfs::parser::BookFetcher::default_repos(config)[0]);
    assert(rejected());
    config.lfs_revision = "plain";
    alfs::parser::BookFetcher::sync_repo(alfs::parser::BookFetcher::default_repos(config)[0]);
    config.mlfs_revision = "no-such-revision";
    alfs::parser::BookFetcher::validate_repositories(config);
    std::filesystem::remove_all(root);
}

/// @brief Checks `[replaceables]` parsing, its default, validation, and round trip.
/// @throws std::runtime_error If a valid file cannot be loaded or saved.
void test_replaceables()
{
    using alfs::core::DistroConfig;
    assert(DistroConfig{}.replaceables.empty());
    const auto path = temporary_path("alfs-next-replaceables-");
    write_text(path, "[replaceables]\n\"<username>\" = \"pkr\"\n\"<wlan0>\" = \"wlp2s0\"\n"
                     "\"<example.org>\" = \"\"\n");
    DistroConfig config = DistroConfig::load_from_file(path.string());
    assert((config.replaceables == std::map<std::string, std::string>{{"<example.org>", ""},
                                                                      {"<username>", "pkr"},
                                                                      {"<wlan0>", "wlp2s0"}}));
    config.save_to_file(path.string());
    const DistroConfig saved = DistroConfig::load_from_file(path.string());
    assert(saved.replaceables == config.replaceables);
    // Without values the table is not written at all.
    config.replaceables.clear();
    config.save_to_file(path.string());
    {
        std::ifstream file(path);
        const std::string text((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
        assert(text.find("replaceables") == std::string::npos);
    }
    assert(config_rejected(path, "[replaceables]\nusername = \"pkr\"\n"));
    assert(config_rejected(path, "[replaceables]\n\"<username>\" = 5\n"));
    assert(config_rejected(path, "[replaceables]\n\"<username>\" = \"a\\nb\"\n"));
    std::filesystem::remove(path);
}

/// @brief Checks `[firmware]`: defaults, release tags, digests, validation, and round trip.
/// @throws std::runtime_error If a valid file cannot be loaded or saved.
void test_firmware_settings()
{
    using alfs::core::DistroConfig;
    const DistroConfig defaults;
    assert(defaults.firmware.effective_revision() == alfs::core::kFallbackFirmwareRevision);
    assert(defaults.firmware.effective_intel_microcode_revision() ==
           alfs::core::kFallbackIntelMicrocodeRevision);
    // The defaults are not written, so a saved file follows a newer alfs-next.
    assert(defaults.to_toml().find("[firmware]") == std::string::npos);

    const auto path = temporary_path("alfs-next-firmware-");
    const std::string digest(64, 'A');
    write_text(path, "[firmware]\nrevision = \"20250101\"\n"
                     "intel_microcode_revision = \"microcode-20250101\"\n"
                     "[firmware.sha256]\n\"amd-ucode/microcode_amd.bin\" = \"" + digest + "\"\n");
    DistroConfig config = DistroConfig::load_from_file(path.string());
    assert(config.load_warnings.empty());
    assert(config.firmware.effective_revision() == "20250101");
    assert(config.firmware.effective_intel_microcode_revision() == "microcode-20250101");
    assert((config.firmware.sha256 ==
            std::map<std::string, std::string>{{"amd-ucode/microcode_amd.bin",
                                                std::string(64, 'a')}}));
    config.save_to_file(path.string());
    assert(DistroConfig::load_from_file(path.string()).firmware == config.firmware);

    assert(config_rejected(path, "[firmware]\nrevision = \"../main\"\n"));
    assert(config_rejected(path, "[firmware]\nrevision = \"main?x=1\"\n"));
    assert(config_rejected(path, "[firmware]\nintel_microcode_revision = 5\n"));
    assert(config_rejected(path, "[firmware.sha256]\n\"a.bin\" = \"1234\"\n"));
    assert(config_rejected(path, "[firmware]\nsha256 = \"x\"\n"));
    std::filesystem::remove(path);
}

/// @brief Checks placeholder aliases and per-book defaults.
/// @throws std::runtime_error If a valid rules file cannot be loaded.
void test_password_placeholders()
{
    using alfs::core::is_password_placeholder;
    assert(is_password_placeholder("<password>") && is_password_placeholder("site-password"));
    assert(is_password_placeholder("<Secret>") && is_password_placeholder("<passphrase>"));
    assert(!is_password_placeholder("<username>") && !is_password_placeholder("<paper_size>"));
    const alfs::core::PlaceholderRules rules;
    const alfs::core::DistroConfig config;
    assert(rules.default_value("<new-password>", alfs::core::BookSource::BLFS, config) ==
           "alfs-default");
    assert(!rules.default_value("<username>", alfs::core::BookSource::BLFS, config));
    assert(rules.description("<password>").find("alfs-default") != std::string::npos);
}

void test_placeholder_rules()
{
    using alfs::core::BookSource;
    using alfs::core::DistroConfig;
    using alfs::core::PlaceholderRules;
    const auto path = temporary_path("alfs-next-placeholders-");
    write_text(path, R"([aliases]
"<LOGIN>" = "<username>"
"<loginname>" = "<username>"
"<yourdomain>" = "<example.org>"
[defaults]
"<hostname>" = "{hostname}"
"<example.org>" = "{domain}"
"<EXAMPLE.ORG>" = "{DOMAIN}"
"<belgarath.example.org>" = "{fqdn}"
[defaults.glfs]
"<hostname>" = "{hostname}-glfs"
[defaults.blfs]
"<layout>" = "{xkb_layout}"
[descriptions]
"<username>" = "Login name"
)");
    const PlaceholderRules rules = PlaceholderRules::load_from_file(path);
    assert(rules.canonical("<LOGIN>") == "<username>");
    assert(rules.canonical("<other>") == "<other>");
    assert((rules.aliases_of("<username>") == std::vector<std::string>{"<LOGIN>", "<loginname>"}));
    assert(rules.description("<username>") == "Login name");

    DistroConfig config;
    config.hostname = "gép";
    config.keymap = "de-latin1";
    // Without a domain there is no domain, realm, or FQDN default, and never a user name.
    std::map<std::string, std::string> values = rules.values_for(BookSource::BLFS, config);
    assert(
        (values == std::map<std::string, std::string>{{"<hostname>", "gép"}, {"<layout>", "de"}}));
    assert(rules.default_value("<hostname>", BookSource::GLFS, config) == "gép-glfs");
    assert(!rules.default_value("<layout>", BookSource::GLFS, config));

    config.domain_name = "example.hu";
    config.replaceables = {{"<LOGIN>", "alias"}, {"<username>", "pkr"}, {"<hostname>", ""}};
    values = rules.values_for(BookSource::BLFS, config);
    // A value under the key wins over one under an alias; every alias gets it.
    assert(values.at("<username>") == "pkr");
    assert(values.at("<LOGIN>") == "pkr");
    assert(values.at("<loginname>") == "pkr");
    assert(values.at("<yourdomain>") == "example.hu");
    assert(values.at("<EXAMPLE.ORG>") == "EXAMPLE.HU");
    assert(values.at("<belgarath.example.org>") == "gép.example.hu");
    // An empty configured value removes the default.
    assert(!values.contains("<hostname>"));

    std::filesystem::remove(path);
}

/// @brief Checks keymap layouts, rejected rules files, and the shipped rules file.
/// @throws std::runtime_error If the shipped rules file cannot be loaded.
void test_placeholder_rule_files()
{
    using alfs::core::BookSource;
    using alfs::core::DistroConfig;
    using alfs::core::PlaceholderRules;
    assert(alfs::core::xkb_layout_from_keymap("hu") == "hu");
    assert(alfs::core::xkb_layout_from_keymap("uk") == "gb");
    assert(alfs::core::xkb_layout_from_keymap("dvorak").empty());

    const auto path = temporary_path("alfs-next-placeholders-");
    for (const std::string &invalid :
         {std::string("[aliases]\nLOGIN = \"<username>\"\n"),
          std::string("[aliases]\n\"<a>\" = \"<b>\"\n\"<b>\" = \"<c>\"\n"),
          std::string("[defaults]\n\"<a>\" = \"{nobody}\"\n"),
          std::string("[defaults.nobook]\n\"<a>\" = \"x\"\n")})
    {
        write_text(path, invalid);
        bool rejected = false;
        try
        {
            (void)PlaceholderRules::load_from_file(path);
        }
        catch (const std::runtime_error &)
        {
            rejected = true;
        }
        assert(rejected);
    }
    std::filesystem::remove(path);
    assert(PlaceholderRules::load_from_file(path).canonical("<LOGIN>") == "<LOGIN>");

    const PlaceholderRules shipped = PlaceholderRules::load_from_file(
        std::filesystem::path(ALFS_SOURCE_DIR) / "rules" / "placeholders.toml");
    assert(shipped.canonical("<LOGIN>") == "<username>");
    assert(shipped.canonical("<loginname>") == "<username>");
    assert(!shipped.default_value("<username>", BookSource::BLFS, DistroConfig{}));
    assert(!shipped.default_value("<wlan0>", BookSource::BLFS, DistroConfig{}));
}

/// @brief Checks that saving replaces the file atomically and keeps its mode and link.
/// @throws std::runtime_error If a file cannot be written.
void test_save_atomically()
{
    namespace fs = std::filesystem;
    const fs::path directory = alfs::test::make_temp_dir("alfs-save");
    fs::create_directories(directory);
    const fs::path target = directory / "real.toml";
    write_text(target, "# old\n");
    fs::permissions(target, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read);
    fs::create_symlink("real.toml", directory / "distro.toml");
    alfs::core::DistroConfig config;
    config.name = "saved-atomically";
    config.save_to_file((directory / "distro.toml").string());
    // The link stays a link, its target gets the text, and no password hash
    // means the mode is kept.
    assert(fs::is_symlink(directory / "distro.toml"));
    assert(alfs::core::DistroConfig::load_from_file(target.string()).name ==
           "saved-atomically");
    assert((fs::status(target).permissions() & fs::perms::all) ==
           (fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read));
    // A directory that cannot take the temporary file leaves the old file whole.
    if (::geteuid() != 0)
    {
        fs::permissions(directory, fs::perms::owner_read | fs::perms::owner_exec);
        config.name = "not-saved";
        bool failed = false;
        try
        {
            config.save_to_file(target.string());
        }
        catch (const std::runtime_error &)
        {
            failed = true;
        }
        fs::permissions(directory, fs::perms::owner_all);
        assert(failed);
        assert(alfs::core::DistroConfig::load_from_file(target.string()).name ==
               "saved-atomically");
    }
    for (const auto &entry : fs::directory_iterator(directory))
        assert(!entry.path().filename().string().starts_with(".real.toml."));
    fs::remove_all(directory);
}

} // namespace

/// @brief Verifies configuration parsing, source-cache round trips, and repository defaults.
///
/// @return Zero when all configuration checks pass.
/// @throws std::runtime_error If loading, saving, or repository validation fails.
/// @brief Values of the wrong type and jobs below 1 are errors; unknown keys only warn,
/// and the shipped example and a saved file have none.
/// @throws None. Failures abort through assert.
void test_strict_values()
{
    const std::filesystem::path path = temporary_path("alfs-next-strict-");
    assert(config_rejected(path, "[distro]\njobs = \"8\"\n"));
    assert(config_rejected(path, "[distro]\njobs = 0\n"));
    assert(config_rejected(path, "[build]\nstrip = \"yes\"\n"));
    assert(config_rejected(path, "[system]\nhostname = 42\n"));
    assert(config_rejected(path, "[[users]]\nname = \"pkr\"\nsudo = \"yes\"\n"));
    try
    {
        write_text(path, "[distro]\njobs = \"8\"\n");
        (void)alfs::core::DistroConfig::load_from_file(path.string());
    }
    catch (const std::runtime_error &error)
    {
        assert(std::string(error.what()) == "Invalid [distro].jobs: expected an integer");
    }

    write_text(path, "[build]\nstrip_binaries = true\n[later]\nx = 1\n"
                     "[[users]]\nname = \"pkr\"\nhome = \"/home/pkr\"\n"
                     "[mirrors]\n\"https://a/\" = \"https://b/\"\n");
    const alfs::core::DistroConfig typo = alfs::core::DistroConfig::load_from_file(path.string());
    assert(!typo.strip_binaries);
    const std::vector<std::string> expected = {
        "Unknown key [build].strip_binaries in distro.toml is ignored",
        "Unknown table [later] in distro.toml is ignored",
        "Unknown key [[users]].home in distro.toml is ignored"};
    assert(typo.load_warnings == expected);

    const alfs::core::DistroConfig example = alfs::core::DistroConfig::load_from_file(
        (std::filesystem::path(ALFS_SOURCE_DIR) / "distro.example.toml").string());
    for (const std::string &warning : example.load_warnings)
        std::cerr << "distro.example.toml: " << warning << '\n';
    assert(example.load_warnings.empty());
    alfs::core::DistroConfig saved = example;
    saved.accounts.users.push_back({.name = "pkr"});
    saved.save_to_file(path.string());
    assert(alfs::core::DistroConfig::load_from_file(path.string()).load_warnings.empty());
    std::filesystem::remove(path);
}

int main()
{
    using namespace alfs::core;

    test_strict_values();

    test_save_atomically();
    const DistroConfig default_config;
    assert(default_config.test_level == "none");
    assert(!default_config.run_tests);
    assert(!default_config.strip_binaries);
    assert(!default_config.save_temp_system);
    assert(default_config.temp_system_output == "./alfs-temp-system.tar.zst");

    const auto config_path =
        alfs::test::make_temp_file("alfs-next-config", ".toml");
    {
        std::ofstream config_file(config_path);
        if (!config_file)
        {
            std::cerr << "Failed to create temporary config file\n";
            return 1;
        }
        config_file << R"(
[distro]
profile = "glfs"
[build]
run_tests = true
strip = true
save_temp_system = true
temp_system_output = "./test-temp-system.tar.zst"
cache_dir = "./test-source-cache"
source_cache_dir = "/var/cache/alfs/prefetched"
del_la_files = true
optimize_preset = "custom"
cflags = "-O3 -pipe -march=native"
cxxflags = "-O3 -pipe -march=native"
ldflags = "-Wl,-O1,--as-needed"
rustflags = "-C target-cpu=native -C opt-level=3"
[dependencies]
include_recommended = true
include_optional = false
mta = "exim"
[system]
hostname = "builder-host"
timezone = "Europe/Helsinki"
locale = "fi_FI.UTF-8"
keymap = "fi"
paper_size = "letter"
kernel_config = "/home/tester/.config"
root_device = "/dev/nvme0n1p2"
root_fstype = "btrfs"
network_device = "enp0s3"
ip_address = "192.168.1.10/24"
gateway = "192.168.1.1"
dns_server = "1.1.1.1"
domain_name = "localdomain"
[image]
output = "./test-disk.img"
format = "qcow2"
boot_mode = "uefi"
size = "4G"
esp_size_mb = 512
generate_initramfs = false
kernel_cmdline = "rw root=/dev/sda2"
[books]
lfs_dir = "./books/lfs"
mlfs_dir = "./books/mlfs"
blfs_dir = "./books/blfs"
glfs_dir = "./books/glfs"
lfs_repo = "https://git.linuxfromscratch.org/lfs.git"
mlfs_repo = "https://git.linuxfromscratch.org/lfs.git"
blfs_repo = "https://git.linuxfromscratch.org/blfs.git"
glfs_repo = "https://github.com/glfs-book/glfs"
lfs_branch = ""
blfs_branch = ""
glfs_branch = ""

[mirrors]
"https://ftp.gnu.org/gnu/" = "https://mirror.example.com/gnu/"
"https://www.kernel.org/pub/" = "https://mirrors.example.net/kernel/"
)";
    }

    auto config = DistroConfig::load_from_file(config_path.string());
    assert(config.profile == "glfs");
    assert(config.image_output == "./test-disk.img");
    assert(config.image_format == "qcow2");
    assert(config.image_boot_mode == "uefi");
    assert(config.image_size == "4G");
    assert(config.image_esp_size_mb == 512);
    assert(!config.image_generate_initramfs);
    assert(config.image_kernel_cmdline == "rw root=/dev/sda2");
    assert(config.test_level == "all");
    assert(config.run_tests);
    assert(config.strip_binaries);
    assert(config.save_temp_system);
    assert(config.temp_system_output == "./test-temp-system.tar.zst");
    assert(config.cache_dir == "./test-source-cache");
    assert(config.source_cache_dir == "/var/cache/alfs/prefetched");
    assert(config.mirrors.size() == 2);
    assert(config.mirrors.at("https://ftp.gnu.org/gnu/") == "https://mirror.example.com/gnu/");
    assert(config.mirrors.at("https://www.kernel.org/pub/") ==
           "https://mirrors.example.net/kernel/");
    assert(config.del_la_files);
    assert(config.optimize_preset == "custom");
    assert(config.cflags == "-O3 -pipe -march=native");
    assert(config.cxxflags == "-O3 -pipe -march=native");
    assert(config.ldflags == "-Wl,-O1,--as-needed");
    assert(config.rustflags == "-C target-cpu=native -C opt-level=3");
    const OptimizationFlags custom_flags = config.effective_optimization_flags();
    assert(custom_flags.cflags == config.cflags);
    assert(custom_flags.cxxflags == config.cxxflags);
    assert(custom_flags.ldflags == config.ldflags);
    assert(custom_flags.rustflags == config.rustflags);
    DistroConfig preset_config;
    const OptimizationFlags none_flags = preset_config.effective_optimization_flags();
    assert(none_flags.cflags.empty() && none_flags.cxxflags.empty() && none_flags.ldflags.empty() &&
           none_flags.rustflags.empty());
    preset_config.optimize_preset = "safe";
    const OptimizationFlags safe_flags = preset_config.effective_optimization_flags();
    assert(safe_flags.cflags == "-O2 -pipe");
    assert(safe_flags.cxxflags == "-O2 -pipe");
    assert(safe_flags.ldflags == "-Wl,-O1,--as-needed");
    assert(safe_flags.rustflags == "-C opt-level=2");
    preset_config.optimize_preset = "native";
    const OptimizationFlags native_flags = preset_config.effective_optimization_flags();
    assert(native_flags.cflags == "-O3 -pipe -march=native");
    assert(native_flags.cxxflags == "-O3 -pipe -march=native");
    assert(native_flags.ldflags == "-Wl,-O1,--as-needed");
    assert(native_flags.rustflags == "-C target-cpu=native -C opt-level=3");
    assert(optimization_preset_label("safe") == "safe (-O2 -pipe)");
    assert(optimization_preset_label("native") == "native (-O3 -pipe -march=native)");
    assert(optimization_preset_label("none") == "none");
    assert(optimization_preset_label("custom") == "custom");
    assert(!builtin_optimization_flags("custom"));
    preset_config.optimize_preset = "invalid";
    bool invalid_preset_rejected = false;
    try
    {
        (void)preset_config.effective_optimization_flags();
    }
    catch (const std::runtime_error &)
    {
        invalid_preset_rejected = true;
    }
    assert(invalid_preset_rejected);
    assert(config.mta == "exim");
    // An IP address without network_mode selects the static mode.
    assert(config.network_mode == "static");
    assert(config.network_mode_configured);
    assert(config.network_device == "enp0s3");
    assert(config.ip_address == "192.168.1.10/24");
    assert(config.gateway == "192.168.1.1");
    assert(config.dns_server == "1.1.1.1");
    assert(config.domain_name == "localdomain");
    assert(config.network_device_configured);
    assert(config.ip_address_configured);
    assert(config.gateway_configured);
    assert(config.dns_server_configured);
    assert(config.domain_name_configured);
    assert(config.hostname == "builder-host");
    assert(config.timezone == "Europe/Helsinki");
    assert(config.locale == "fi_FI.UTF-8");
    assert(config.keymap == "fi");
    assert(config.paper_size == "letter");
    assert(config.kernel_config == "/home/tester/.config");
    assert(config.kernel_config_configured);
    assert(config.hostname_configured);
    assert(config.timezone_configured);
    assert(config.locale_configured);
    assert(config.keymap_configured);
    assert(config.root_device_configured);
    assert(config.root_fstype_configured);
    assert(config.root_device == "/dev/nvme0n1p2");
    assert(config.root_fstype == "btrfs");

    SystemConfig build_system;
    build_system.hostname = "plan-host";
    build_system.paper_size = "A4";
    config.apply_system_overrides(build_system);
    assert(build_system.hostname == "builder-host");
    assert(build_system.timezone == "Europe/Helsinki");
    assert(build_system.locale == "fi_FI.UTF-8");
    assert(build_system.keymap == "fi");
    assert(build_system.kernel_config == "/home/tester/.config");
    assert(build_system.root_device == "/dev/nvme0n1p2");
    assert(build_system.root_fstype == "btrfs");
    assert(build_system.network_mode == "static");
    assert(build_system.network_device == "enp0s3");
    assert(build_system.ip_address == "192.168.1.10/24");
    assert(build_system.gateway == "192.168.1.1");
    assert(build_system.dns_server == "1.1.1.1");
    assert(build_system.domain_name == "localdomain");
    assert(build_system.paper_size == "A4");
    assert(config.mlfs_dir == "./books/mlfs");
    assert(config.mlfs_repo == "https://git.linuxfromscratch.org/lfs.git");
    assert(config.slfs_dir == "./books/slfs");
    assert(config.slfs_repo == "https://github.com/glfs-book/slfs");
    assert(config.slfs_branch.empty());

    config.slfs_dir = "./custom/slfs";
    config.slfs_branch = "test-branch";
    config.save_to_file(config_path.string());

    auto saved_config = DistroConfig::load_from_file(config_path.string());
    assert(saved_config.mlfs_dir == "./books/mlfs");
    assert(saved_config.mlfs_repo == "https://git.linuxfromscratch.org/lfs.git");
    assert(saved_config.slfs_dir == "./custom/slfs");
    assert(saved_config.slfs_repo == "https://github.com/glfs-book/slfs");
    assert(saved_config.slfs_branch == "test-branch");
    assert(saved_config.test_level == "all");
    assert(saved_config.run_tests);
    assert(saved_config.strip_binaries);
    assert(saved_config.save_temp_system);
    assert(saved_config.temp_system_output == "./test-temp-system.tar.zst");
    assert(saved_config.cache_dir == "./test-source-cache");
    assert(saved_config.source_cache_dir == "/var/cache/alfs/prefetched");
    assert(saved_config.mirrors.size() == 2);
    assert(saved_config.mirrors.at("https://ftp.gnu.org/gnu/") ==
           "https://mirror.example.com/gnu/");
    assert(saved_config.mirrors.at("https://www.kernel.org/pub/") ==
           "https://mirrors.example.net/kernel/");
    assert(saved_config.del_la_files);
    assert(saved_config.optimize_preset == "custom");
    assert(saved_config.cflags == "-O3 -pipe -march=native");
    assert(saved_config.cxxflags == "-O3 -pipe -march=native");
    assert(saved_config.ldflags == "-Wl,-O1,--as-needed");
    assert(saved_config.rustflags == "-C target-cpu=native -C opt-level=3");
    assert(saved_config.mta == "exim");
    assert(saved_config.hostname == "builder-host");
    assert(saved_config.timezone == "Europe/Helsinki");
    assert(saved_config.locale == "fi_FI.UTF-8");
    assert(saved_config.keymap == "fi");
    assert(saved_config.paper_size == "letter");
    assert(saved_config.kernel_config == "/home/tester/.config");
    assert(saved_config.root_device == "/dev/nvme0n1p2");
    assert(saved_config.root_fstype == "btrfs");
    assert(saved_config.network_mode == "static");
    assert(saved_config.network_device == "enp0s3");
    assert(saved_config.ip_address == "192.168.1.10/24");
    assert(saved_config.gateway == "192.168.1.1");
    assert(saved_config.dns_server == "1.1.1.1");
    assert(saved_config.domain_name == "localdomain");
    assert(saved_config.network_device_configured);
    assert(saved_config.ip_address_configured);
    assert(saved_config.gateway_configured);
    assert(saved_config.dns_server_configured);
    assert(saved_config.domain_name_configured);

    const auto repos = alfs::parser::BookFetcher::default_repos(saved_config);
    assert(repos.size() == 5);
    assert(repos[0].name == "LFS");
    assert(repos[0].target_dir == "./books/lfs");
    assert(repos[0].branch.empty());
    assert(repos[1].name == "MLFS");
    assert(repos[1].target_dir == "./books/mlfs");
    assert(repos[1].repo_url == "https://git.linuxfromscratch.org/lfs.git");
    assert(repos[1].branch == "multilib");
    assert(repos.back().name == "SLFS");
    assert(repos.back().target_dir == "./custom/slfs");
    assert(repos.back().repo_url == "https://github.com/glfs-book/slfs");

    DistroConfig branch_validation;
    branch_validation.lfs_dir = config_path.string() + ".missing-lfs";
    branch_validation.mlfs_dir = config_path.string() + ".missing-mlfs";
    branch_validation.profile = "lfs";
    alfs::parser::BookFetcher::validate_repositories(branch_validation);
    branch_validation.profile = "blfs-lfs";
    alfs::parser::BookFetcher::validate_repositories(branch_validation);
    branch_validation.profile = "mlfs";
    bool missing_mlfs_rejected = false;
    try
    {
        alfs::parser::BookFetcher::validate_repositories(branch_validation);
    }
    catch (const std::runtime_error &)
    {
        missing_mlfs_rejected = true;
    }
    assert(missing_mlfs_rejected);

    const auto legacy_config_path = config_path.string() + ".legacy";
    {
        std::ofstream legacy_config(legacy_config_path);
        legacy_config << R"(
[selection]
packages = ["glfs:mesa"]
)";
    }
    const auto inferred_config = DistroConfig::load_from_file(legacy_config_path);
    assert(inferred_config.profile == "glfs");
    assert(inferred_config.cache_dir.empty());
    assert(inferred_config.source_cache_dir.empty());
    assert(inferred_config.mirrors.empty());
    assert(inferred_config.mta == "postfix");
    assert(!inferred_config.del_la_files);
    assert(inferred_config.track_files);
    assert(inferred_config.track_method == "auto");
    assert(inferred_config.optimize_preset == "none");
    assert(inferred_config.cflags.empty());
    assert(inferred_config.cxxflags.empty());
    assert(inferred_config.ldflags.empty());
    assert(inferred_config.rustflags.empty());
    assert(inferred_config.network_mode == "none");
    assert(!inferred_config.network_mode_configured);
    assert(inferred_config.network_device.empty());
    assert(inferred_config.ip_address.empty());
    assert(inferred_config.gateway.empty());
    assert(inferred_config.dns_server.empty());
    assert(inferred_config.domain_name.empty());
    assert(!inferred_config.network_device_configured);
    assert(!inferred_config.ip_address_configured);
    assert(!inferred_config.gateway_configured);
    assert(!inferred_config.dns_server_configured);
    assert(!inferred_config.domain_name_configured);
    assert(!inferred_config.hostname_configured);
    assert(!inferred_config.timezone_configured);
    assert(!inferred_config.locale_configured);
    assert(!inferred_config.keymap_configured);
    assert(!inferred_config.kernel_config_configured);
    assert(!inferred_config.root_device_configured);
    assert(!inferred_config.root_fstype_configured);
    assert(inferred_config.image_output == "./alfs-disk.img");
    assert(inferred_config.image_format == "raw");
    assert(inferred_config.image_boot_mode == "hybrid");
    assert(inferred_config.image_size == "auto");
    assert(inferred_config.image_esp_size_mb == 256);
    assert(inferred_config.image_generate_initramfs);
    assert(inferred_config.image_kernel_cmdline == "rw quiet");
    std::filesystem::remove(legacy_config_path);

    const auto invalid_image_path = config_path.string() + ".invalid";
    for (const auto &[key, value] : std::array<std::pair<std::string, std::string>, 2>{
             std::pair{"format", "invalid"}, std::pair{"boot_mode", "invalid"}})
    {
        {
            std::ofstream invalid_file(invalid_image_path);
            invalid_file << "[image]\n" << key << " = \"" << value << "\"\n";
        }
        bool rejected = false;
        try
        {
            (void)DistroConfig::load_from_file(invalid_image_path);
        }
        catch (const std::runtime_error &)
        {
            rejected = true;
        }
        assert(rejected);
    }
    std::filesystem::remove(invalid_image_path);

    {
        {
            std::ofstream invalid_file(invalid_image_path);
            invalid_file << "[build]\ntrack_method = \"diff\"\n";
        }
        bool rejected = false;
        try
        {
            (void)DistroConfig::load_from_file(invalid_image_path);
        }
        catch (const std::runtime_error &)
        {
            rejected = true;
        }
        assert(rejected);
        std::filesystem::remove(invalid_image_path);
    }

    config.track_files = false;
    config.track_method = "snapshot";
    config.package_format = "deb";
    config.package_dir = "./out-pkgs";
    config.custom_file = "./custom_packages.toml";
    config.save_to_file(config_path.string());
    auto reloaded_track = DistroConfig::load_from_file(config_path.string());
    assert(reloaded_track.image_output == "./test-disk.img");
    assert(reloaded_track.image_format == "qcow2");
    assert(reloaded_track.image_boot_mode == "uefi");
    assert(reloaded_track.image_size == "4G");
    assert(reloaded_track.image_esp_size_mb == 512);
    assert(!reloaded_track.image_generate_initramfs);
    assert(reloaded_track.image_kernel_cmdline == "rw root=/dev/sda2");
    assert(!reloaded_track.track_files);
    assert(reloaded_track.track_method == "snapshot");
    assert(reloaded_track.package_format == "deb");
    assert(reloaded_track.package_dir == "./out-pkgs");
    assert(reloaded_track.custom_file == "./custom_packages.toml");
    assert(reloaded_track.source_cache_dir == "/var/cache/alfs/prefetched");
    assert(reloaded_track.mirrors.size() == 2);

    config.source_cache_dir = "./prefetched-sources";
    config.mirrors.clear();
    config.mirrors["https://example.org/sources/"] = "https://cdn.example.net/sources/";
    config.save_to_file(config_path.string());
    const auto reloaded_prefetch = DistroConfig::load_from_file(config_path.string());
    assert(reloaded_prefetch.source_cache_dir == "./prefetched-sources");
    assert(reloaded_prefetch.mirrors.size() == 1);
    assert(reloaded_prefetch.mirrors.at("https://example.org/sources/") ==
           "https://cdn.example.net/sources/");

    config.mirrors.clear();
    config.save_to_file(config_path.string());
    const auto reloaded_without_mirrors = DistroConfig::load_from_file(config_path.string());
    assert(reloaded_without_mirrors.mirrors.empty());
    assert(reloaded_without_mirrors.source_cache_dir == "./prefetched-sources");

    config.test_level = "critical";
    config.run_tests = false;
    config.save_to_file(config_path.string());
    assert(config.run_tests);
    const auto reloaded_critical = DistroConfig::load_from_file(config_path.string());
    assert(reloaded_critical.test_level == "critical");
    assert(reloaded_critical.run_tests);

    config.test_level = "none";
    config.run_tests = true;
    config.save_to_file(config_path.string());
    assert(!config.run_tests);
    const auto reloaded_none = DistroConfig::load_from_file(config_path.string());
    assert(reloaded_none.test_level == "none");
    assert(!reloaded_none.run_tests);

    const auto invalid_test_level_path = config_path.string() + ".invalid";
    {
        std::ofstream invalid_config(invalid_test_level_path);
        invalid_config << "[build]\ntest_level = \"sometimes\"\n";
    }
    bool invalid_test_level_rejected = false;
    try
    {
        (void)DistroConfig::load_from_file(invalid_test_level_path);
    }
    catch (const std::runtime_error &)
    {
        invalid_test_level_rejected = true;
    }
    assert(invalid_test_level_rejected);

    // First-group options: kept build trees, downloads, console, locales, fstab, DNS.
    const auto options_path = config_path.string() + ".options";
    {
        std::ofstream options_config(options_path);
        options_config << "[build]\n"
                       << "keep_build_trees = [\"linux\", \"\", \"blfs:nvidia\"]\n"
                       << "download_retries = 7\n"
                       << "download_timeout = 45\n"
                       << "adaptive_jobs = true\n"
                       << "memory_reserve_mb = 3072\n"
                       << "build_tree_placement = \"auto\"\n"
                       << "build_tree_dir = \"/srv/fast\"\n"
                       << "[system]\n"
                       << "locale_set = \"minimal\"\n"
                       << "console_font = \"Lat2-Terminus16\"\n"
                       << "console_loglevel = 4\n"
                       << "fstab_file = \"/etc/my-fstab\"\n"
                       << "secondary_dns_server = \"9.9.9.9\"\n";
    }
    auto options = DistroConfig::load_from_file(options_path);
    assert((options.keep_build_trees == std::vector<std::string>{"linux", "blfs:nvidia"}));
    assert(options.download_retries == 7 && options.download_timeout == 45);
    assert(options.adaptive_jobs && options.memory_reserve_mb == 3072);
    assert(options.build_tree_placement == "auto" && options.build_tree_dir == "/srv/fast");
    assert(options.locale_set == "minimal");
    assert(options.console_font == "Lat2-Terminus16" && options.console_font_configured);
    assert(options.console_loglevel == 4 && options.console_loglevel_configured);
    assert(options.fstab_file == "/etc/my-fstab" && options.fstab_file_configured);
    assert(options.secondary_dns_server == "9.9.9.9" && options.secondary_dns_server_configured);
    SystemConfig option_system;
    options.apply_system_overrides(option_system);
    assert(option_system.console_font == "Lat2-Terminus16");
    assert(option_system.console_loglevel == 4);
    assert(option_system.fstab_file == "/etc/my-fstab");
    assert(option_system.secondary_dns_server == "9.9.9.9");
    options.save_to_file(options_path);
    const auto reloaded_options = DistroConfig::load_from_file(options_path);
    assert(reloaded_options.keep_build_trees == options.keep_build_trees);
    assert(reloaded_options.download_retries == 7 && reloaded_options.download_timeout == 45);
    assert(reloaded_options.adaptive_jobs && reloaded_options.memory_reserve_mb == 3072);
    assert(reloaded_options.build_tree_placement == "auto" &&
           reloaded_options.build_tree_dir == "/srv/fast");
    assert(reloaded_options.locale_set == "minimal");
    assert(reloaded_options.console_loglevel == 4);
    assert(reloaded_options.fstab_file == "/etc/my-fstab");
    const DistroConfig defaults;
    assert(defaults.keep_build_trees.empty() && defaults.download_retries == 4 &&
           defaults.download_timeout == 30 && defaults.locale_set == "full" &&
           defaults.console_loglevel == 0 && !defaults.adaptive_jobs &&
           defaults.memory_reserve_mb == 2048 && defaults.build_tree_placement == "sources" &&
           defaults.build_tree_dir.empty());

    for (const std::string &invalid : {std::string("[build]\ndownload_retries = 21\n"),
                                       std::string("[build]\ndownload_timeout = 0\n"),
                                       std::string("[build]\nmemory_reserve_mb = -1\n"),
                                       std::string("[build]\nbuild_tree_placement = \"tmpfs\"\n"),
                                       std::string("[build]\nkeep_build_trees = \"linux\"\n"),
                                       std::string("[system]\nlocale_set = \"some\"\n"),
                                       std::string("[system]\nconsole_loglevel = 9\n"),
                                       std::string("[system]\nconsole_font = \"bad font\"\n"),
                                       std::string("[system]\nnetwork_mode = \"wifi\"\n"),
                                       std::string("[system]\nnetwork_mode = \"static\"\n")})
    {
        {
            std::ofstream invalid_config(options_path);
            invalid_config << invalid;
        }
        bool rejected = false;
        try
        {
            (void)DistroConfig::load_from_file(options_path);
        }
        catch (const std::runtime_error &)
        {
            rejected = true;
        }
        assert(rejected);
    }

    {
        std::ofstream dhcp_config(options_path);
        dhcp_config << "[system]\nnetwork_mode = \"dhcp\"\nip_address = \"10.0.0.5/24\"\n";
    }
    const auto dhcp = DistroConfig::load_from_file(options_path);
    // An explicit mode wins over the address-based inference.
    assert(dhcp.network_mode == "dhcp");
    assert(dhcp.network_mode_configured);

    std::filesystem::remove(options_path);
    std::filesystem::remove(config_path);
    std::filesystem::remove(invalid_test_level_path);
    test_replaceables();
    test_password_placeholders();
    test_firmware_settings();
    test_placeholder_rules();
    test_placeholder_rule_files();
    test_book_revisions();
    test_pinned_checkout();
    test_base_book_flavour();
    std::cout << "All config tests passed!\n";
    return 0;
}
