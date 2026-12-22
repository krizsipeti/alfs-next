#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/PlaceholderRules.hpp"
#include "alfs/core/SystemConfig.hpp"
#include "alfs/parser/BookFetcher.hpp"

#include <array>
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

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

#ifndef ALFS_SOURCE_DIR
#define ALFS_SOURCE_DIR "."
#endif

namespace
{
using alfs::test::require;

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
/// @throws std::runtime_error If a valid file cannot be loaded or saved, or a check fails.
void test_book_revisions()
{
    const auto path = temporary_path("alfs-revisions-");
    write_text(path, "[books]\nblfs_revision = \"r12.2\"\nmlfs_revision = \"4f1c2d9e\"\n");
    auto config = alfs::core::DistroConfig::load_from_file(path.string());
    require(config.blfs_revision == "r12.2" && config.mlfs_revision == "4f1c2d9e",
            "the BLFS and MLFS revisions are read");
    require(config.lfs_revision.empty() && config.glfs_revision.empty(),
            "books without a revision stay unpinned");
    config.slfs_revision = "main";
    config.save_to_file(path.string());
    const auto saved = alfs::core::DistroConfig::load_from_file(path.string());
    require(saved.blfs_revision == "r12.2" && saved.slfs_revision == "main" &&
                saved.lfs_revision.empty(),
            "saving keeps the revisions and the SLFS default branch");
    const auto repos = alfs::parser::BookFetcher::default_repos(saved);
    require(repos[1].revision == "4f1c2d9e" && repos[1].branch == "multilib",
            "the MLFS repository gets its revision and the multilib branch");
    require(repos[2].revision == "r12.2" && repos[0].revision.empty(),
            "BLFS gets its revision and LFS stays unpinned");
    require(config_rejected(path, "[books]\nlfs_revision = \"--upload-pack=touch\"\n"),
            "a revision that looks like an option is rejected");
    require(config_rejected(path, "[books]\nlfs_revision = \"a b\"\n"),
            "a revision with a space is rejected");
    require(config_rejected(path, "[books]\nlfs_revision = \"main..x\"\n"),
            "a revision range is rejected");
    // Repositories and branches reach Git as arguments, too.
    require(config_rejected(path, "[books]\nblfs_repo = \"--upload-pack=touch\"\n"),
            "a repository that looks like an option is rejected");
    require(config_rejected(path, "[books]\nblfs_branch = \"--orphan=x\"\n"),
            "a branch that looks like an option is rejected");
    require(config_rejected(path, "[books]\nlfs_branch = \"a b\"\n"),
            "a branch with a space is rejected");
    std::filesystem::remove(path);
}

/// @brief Clones a local repository pinned to a tag, moves the pin, and validates checkouts.
/// @throws std::runtime_error If git fails, a checkout is not where the pin says, or another
///         check fails.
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
    require(tagged == alfs::parser::BookFetcher::resolve_revision(blfs()),
            "the checkout is at the pinned tag");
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
    require(moved_pin_rejected, "validation rejects a checkout that is not at the pin");
    alfs::parser::BookFetcher::sync_repo(blfs(), true);
    require(alfs::parser::BookFetcher::current_revision(blfs()) != tagged,
            "a refresh moves the checkout to the new pin");
    alfs::parser::BookFetcher::validate_repositories(config);

    config.blfs_revision = tagged;
    alfs::parser::BookFetcher::sync_repo(blfs());
    require(alfs::parser::BookFetcher::current_revision(blfs()) == tagged,
            "a commit pin checks out that commit");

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
        missing_rejected =
            std::string(error.what()).find("no commit, tag, or branch") != std::string::npos;
    }
    require(missing_rejected, "a revision the origin does not have is reported as missing");
    config.blfs_revision = tagged;
    require(alfs::parser::BookFetcher::current_revision(blfs()) == tagged,
            "a failed fetch leaves the checkout where it was");
    std::filesystem::remove_all(root);
}

/// @brief Checks that only the profile's base book is validated, and that it is the right flavour.
///
/// @details A local repository has a plain tag and a multilib tag (glibc's
/// page installs `/usr/lib32`). The MLFS base accepts only the multilib one
/// and the LFS base only the plain one; the unused base book is ignored.
/// @throws std::runtime_error If git cannot set up the repository or a check fails.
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
    require(rejected(), "an MLFS base pinned to a plain revision is rejected");
    config.mlfs_revision = "ml";
    alfs::parser::BookFetcher::sync_repo(alfs::parser::BookFetcher::default_repos(config)[1]);
    alfs::parser::BookFetcher::validate_repositories(config);

    config.profile = "blfs-lfs";
    config.lfs_revision = "ml";
    alfs::parser::BookFetcher::sync_repo(alfs::parser::BookFetcher::default_repos(config)[0]);
    require(rejected(), "an LFS base pinned to a multilib revision is rejected");
    config.lfs_revision = "plain";
    alfs::parser::BookFetcher::sync_repo(alfs::parser::BookFetcher::default_repos(config)[0]);
    config.mlfs_revision = "no-such-revision";
    alfs::parser::BookFetcher::validate_repositories(config);
    std::filesystem::remove_all(root);
}

/// @brief Checks `[replaceables]` parsing, its default, validation, and round trip.
/// @throws std::runtime_error If a valid file cannot be loaded or saved, or a check fails.
void test_replaceables()
{
    using alfs::core::DistroConfig;
    require(DistroConfig{}.replaceables.empty(), "placeholder values are empty by default");
    const auto path = temporary_path("alfs-next-replaceables-");
    write_text(path, "[replaceables]\n\"<username>\" = \"pkr\"\n\"<wlan0>\" = \"wlp2s0\"\n"
                     "\"<example.org>\" = \"\"\n");
    DistroConfig config = DistroConfig::load_from_file(path.string());
    require(config.replaceables == std::map<std::string, std::string>{{"<example.org>", ""},
                                                                      {"<username>", "pkr"},
                                                                      {"<wlan0>", "wlp2s0"}},
            "placeholder values are read, empty ones too");
    config.save_to_file(path.string());
    const DistroConfig saved = DistroConfig::load_from_file(path.string());
    require(saved.replaceables == config.replaceables, "saving keeps the placeholder values");
    // Without values the table is not written at all.
    config.replaceables.clear();
    config.save_to_file(path.string());
    {
        std::ifstream file(path);
        const std::string text((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
        require(text.find("replaceables") == std::string::npos,
                "empty placeholder values are not written");
    }
    require(config_rejected(path, "[replaceables]\nusername = \"pkr\"\n"),
            "a placeholder key without angle brackets is rejected");
    require(config_rejected(path, "[replaceables]\n\"<username>\" = 5\n"),
            "a placeholder value that is not a string is rejected");
    require(config_rejected(path, "[replaceables]\n\"<username>\" = \"a\\nb\"\n"),
            "a placeholder value with a newline is rejected");
    std::filesystem::remove(path);
}

/// @brief Checks `[firmware]`: defaults, release tags, digests, validation, and round trip.
/// @throws std::runtime_error If a valid file cannot be loaded or saved, or a check fails.
void test_firmware_settings()
{
    using alfs::core::DistroConfig;
    const DistroConfig defaults;
    require(defaults.firmware.effective_revision() == alfs::core::kFallbackFirmwareRevision,
            "the firmware revision defaults to the fallback");
    require(defaults.firmware.effective_intel_microcode_revision() ==
                alfs::core::kFallbackIntelMicrocodeRevision,
            "the Intel microcode revision defaults to the fallback");
    // The defaults are not written, so a saved file follows a newer alfs-next.
    require(defaults.to_toml().find("[firmware]") == std::string::npos,
            "default firmware settings are not written");

    const auto path = temporary_path("alfs-next-firmware-");
    const std::string digest(64, 'A');
    write_text(path, "[firmware]\nrevision = \"20250101\"\n"
                     "intel_microcode_revision = \"microcode-20250101\"\n"
                     "[firmware.sha256]\n\"amd-ucode/microcode_amd.bin\" = \"" +
                         digest + "\"\n");
    DistroConfig config = DistroConfig::load_from_file(path.string());
    require(config.load_warnings.empty(), "valid firmware settings give no warning");
    require(config.firmware.effective_revision() == "20250101", "the firmware revision is read");
    require(config.firmware.effective_intel_microcode_revision() == "microcode-20250101",
            "the Intel microcode revision is read");
    require(config.firmware.sha256 ==
                std::map<std::string, std::string>{
                    {"amd-ucode/microcode_amd.bin", std::string(64, 'a')}},
            "firmware digests are read");
    config.save_to_file(path.string());
    require(DistroConfig::load_from_file(path.string()).firmware == config.firmware,
            "saving keeps the firmware settings");

    require(config_rejected(path, "[firmware]\nrevision = \"../main\"\n"),
            "a firmware revision with a parent path is rejected");
    require(config_rejected(path, "[firmware]\nrevision = \"main?x=1\"\n"),
            "a firmware revision with a query is rejected");
    require(config_rejected(path, "[firmware]\nintel_microcode_revision = 5\n"),
            "a microcode revision that is not a string is rejected");
    require(config_rejected(path, "[firmware.sha256]\n\"a.bin\" = \"1234\"\n"),
            "a short firmware digest is rejected");
    require(config_rejected(path, "[firmware]\nsha256 = \"x\"\n"),
            "a firmware digest table that is not a table is rejected");
    std::filesystem::remove(path);
}

/// @brief Checks placeholder aliases and per-book defaults.
/// @throws std::runtime_error If a valid rules file cannot be loaded or a check fails.
void test_password_placeholders()
{
    using alfs::core::is_password_placeholder;
    require(is_password_placeholder("<password>") && is_password_placeholder("site-password"),
            "password and site-password are password placeholders");
    require(is_password_placeholder("<Secret>") && is_password_placeholder("<passphrase>"),
            "secret and passphrase are password placeholders");
    require(!is_password_placeholder("<username>") && !is_password_placeholder("<paper_size>"),
            "username and paper size are not password placeholders");
    const alfs::core::PlaceholderRules rules;
    const alfs::core::DistroConfig config;
    require(rules.default_value("<new-password>", alfs::core::BookSource::BLFS, config) ==
                "alfs-default",
            "a new password has the BLFS default");
    require(!rules.default_value("<username>", alfs::core::BookSource::BLFS, config),
            "the username has no default");
    require(rules.description("<password>").find("alfs-default") != std::string::npos,
            "the password description names the default");
}

/// @brief Checks placeholder aliases, descriptions, and per-book defaults from a rules file.
/// @throws std::runtime_error If the rules file cannot be loaded or a check fails.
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
    require(rules.canonical("<LOGIN>") == "<username>", "an alias maps to its key");
    require(rules.canonical("<other>") == "<other>", "an unknown placeholder maps to itself");
    require(rules.aliases_of("<username>") == std::vector<std::string>{"<LOGIN>", "<loginname>"},
            "the key lists its aliases");
    require(rules.description("<username>") == "Login name", "the key keeps its description");

    DistroConfig config;
    config.hostname = "gép";
    config.keymap = "de-latin1";
    // Without a domain there is no domain, realm, or FQDN default, and never a user name.
    std::map<std::string, std::string> values = rules.values_for(BookSource::BLFS, config);
    require(values == std::map<std::string, std::string>{{"<hostname>", "gép"}, {"<layout>", "de"}},
            "without a domain only the hostname and layout defaults are set");
    require(rules.default_value("<hostname>", BookSource::GLFS, config) == "gép-glfs",
            "a GLFS default can differ from the BLFS one");
    require(!rules.default_value("<layout>", BookSource::GLFS, config),
            "a default set only for another book is not used");

    config.domain_name = "example.hu";
    config.replaceables = {{"<LOGIN>", "alias"}, {"<username>", "pkr"}, {"<hostname>", ""}};
    values = rules.values_for(BookSource::BLFS, config);
    // A value under the key wins over one under an alias; every alias gets it.
    require(values.at("<username>") == "pkr", "a value under the key wins over one under an alias");
    require(values.at("<LOGIN>") == "pkr", "every alias gets the key's value");
    require(values.at("<loginname>") == "pkr", "the second alias gets the key's value too");
    require(values.at("<yourdomain>") == "example.hu",
            "the domain default follows the configured domain");
    require(values.at("<EXAMPLE.ORG>") == "EXAMPLE.HU",
            "the realm default is the upper-case domain");
    require(values.at("<belgarath.example.org>") == "gép.example.hu",
            "the FQDN default joins the hostname and the domain");
    // An empty configured value removes the default.
    require(!values.contains("<hostname>"), "an empty configured value removes the default");

    std::filesystem::remove(path);
}

/// @brief Checks keymap layouts, rejected rules files, and the shipped rules file.
/// @throws std::runtime_error If the shipped rules file cannot be loaded or a check fails.
void test_placeholder_rule_files()
{
    using alfs::core::BookSource;
    using alfs::core::DistroConfig;
    using alfs::core::PlaceholderRules;
    require(alfs::core::xkb_layout_from_keymap("hu") == "hu",
            "a keymap that is a layout maps to itself");
    require(alfs::core::xkb_layout_from_keymap("uk") == "gb",
            "the uk keymap maps to the gb layout");
    require(alfs::core::xkb_layout_from_keymap("dvorak").empty(),
            "a keymap without a layout maps to nothing");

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
        require(rejected, "an invalid rules file is rejected");
    }
    std::filesystem::remove(path);
    require(PlaceholderRules::load_from_file(path).canonical("<LOGIN>") == "<LOGIN>",
            "a missing rules file gives empty rules");

    const PlaceholderRules shipped = PlaceholderRules::load_from_file(
        std::filesystem::path(ALFS_SOURCE_DIR) / "rules" / "placeholders.toml");
    require(shipped.canonical("<LOGIN>") == "<username>",
            "the shipped rules map LOGIN to username");
    require(shipped.canonical("<loginname>") == "<username>",
            "the shipped rules map loginname to username");
    require(!shipped.default_value("<username>", BookSource::BLFS, DistroConfig{}),
            "the shipped rules have no username default");
    require(!shipped.default_value("<wlan0>", BookSource::BLFS, DistroConfig{}),
            "the shipped rules have no wireless device default");
}

/// @brief Checks that saving replaces the file atomically and keeps its mode and link.
/// @throws std::runtime_error If a file cannot be written or a check fails.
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
    require(fs::is_symlink(directory / "distro.toml"), "saving through a link keeps the link");
    require(alfs::core::DistroConfig::load_from_file(target.string()).name == "saved-atomically",
            "the link target gets the saved text");
    require((fs::status(target).permissions() & fs::perms::all) ==
                (fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read),
            "saving without a password hash keeps the file mode");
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
        require(failed, "saving into a read-only directory fails");
        require(alfs::core::DistroConfig::load_from_file(target.string()).name ==
                    "saved-atomically",
                "a failed save leaves the old file whole");
    }
    for (const auto &entry : fs::directory_iterator(directory))
        require(!entry.path().filename().string().starts_with(".real.toml."),
                "a failed save leaves no temporary file");
    fs::remove_all(directory);
}

/// @brief Checks `[distro].target_cpu` and `cpu_preset_paths`: read, saved only when set,
///        and rejected when mistyped or not spelled like a preset ID.
/// @throws std::runtime_error If a check fails.
void test_target_cpu_keys()
{
    const std::filesystem::path path = temporary_path("alfs-next-target-cpu-");
    write_text(path, "[distro]\ntarget_arch = \"i686\"\ntarget_cpu = \"intel-pentium4-northwood\"\n"
                     "cpu_preset_paths = [\"./cpus\", \"\", \"/etc/alfs/cpu.toml\"]\n");
    const alfs::core::DistroConfig loaded = alfs::core::DistroConfig::load_from_file(path.string());
    require(loaded.load_warnings.empty(), "target_cpu and cpu_preset_paths are known keys");
    require(loaded.target_cpu == "intel-pentium4-northwood", "the target CPU is read");
    require(loaded.cpu_preset_paths == std::vector<std::string>{"./cpus", "/etc/alfs/cpu.toml"},
            "the preset paths are read without empty entries");
    const std::string text = loaded.to_toml();
    require(text.find("target_cpu = 'intel-pentium4-northwood'") != std::string::npos ||
                text.find("target_cpu = \"intel-pentium4-northwood\"") != std::string::npos,
            "to_toml writes the target CPU: " + text);
    alfs::core::DistroConfig saved = loaded;
    saved.save_to_file(path.string());
    const alfs::core::DistroConfig reloaded =
        alfs::core::DistroConfig::load_from_file(path.string());
    require(reloaded.target_cpu == loaded.target_cpu &&
                reloaded.cpu_preset_paths == loaded.cpu_preset_paths,
            "the target CPU and its preset paths survive a save");

    const std::string defaults = alfs::core::DistroConfig().to_toml();
    require(defaults.find("target_cpu") == std::string::npos &&
                defaults.find("cpu_preset_paths") == std::string::npos,
            "to_toml leaves out an unset target CPU, so older plans keep their hash");

    require(config_rejected(path, "[distro]\ntarget_cpu = 686\n"),
            "a numeric target CPU is rejected");
    require(config_rejected(path, "[distro]\ntarget_cpu = \"Pentium 4\"\n"),
            "a target CPU that is not a preset ID is rejected");
    require(config_rejected(path, "[distro]\ntarget_cpu = \"-march=native\"\n"),
            "a target CPU starting with '-' is rejected");
    require(config_rejected(path, "[distro]\ncpu_preset_paths = \"./cpus\"\n"),
            "preset paths given as a string are rejected");
    std::filesystem::remove(path);
}

/// @brief Values of the wrong type and jobs below 1 are errors; unknown keys only warn,
/// and the shipped example and a saved file have none.
/// @throws std::runtime_error If a check fails.
void test_strict_values()
{
    const std::filesystem::path path = temporary_path("alfs-next-strict-");
    require(config_rejected(path, "[distro]\njobs = \"8\"\n"), "jobs as a string is rejected");
    require(config_rejected(path, "[distro]\njobs = 0\n"), "zero jobs is rejected");
    require(config_rejected(path, "[build]\nstrip = \"yes\"\n"), "strip as a string is rejected");
    require(config_rejected(path, "[system]\nhostname = 42\n"), "a numeric hostname is rejected");
    require(config_rejected(path, "[[users]]\nname = \"pkr\"\nsudo = \"yes\"\n"),
            "sudo as a string is rejected");
    try
    {
        write_text(path, "[distro]\njobs = \"8\"\n");
        (void)alfs::core::DistroConfig::load_from_file(path.string());
    }
    catch (const std::runtime_error &error)
    {
        require(std::string(error.what()) == "Invalid [distro].jobs: expected an integer",
                "the error names the key and the expected type");
    }

    write_text(path, "[build]\nstrip_binaries = true\n[later]\nx = 1\n"
                     "[[users]]\nname = \"pkr\"\nhome = \"/home/pkr\"\n"
                     "[mirrors]\n\"https://a/\" = \"https://b/\"\n");
    const alfs::core::DistroConfig typo = alfs::core::DistroConfig::load_from_file(path.string());
    require(!typo.strip_binaries, "a misspelled key does not set the setting");
    const std::vector<std::string> expected = {
        "Unknown key [build].strip_binaries in distro.toml is ignored",
        "Unknown table [later] in distro.toml is ignored",
        "Unknown key [[users]].home in distro.toml is ignored"};
    require(typo.load_warnings == expected, "unknown keys and tables are reported as warnings");

    const alfs::core::DistroConfig example = alfs::core::DistroConfig::load_from_file(
        (std::filesystem::path(ALFS_SOURCE_DIR) / "distro.example.toml").string());
    for (const std::string &warning : example.load_warnings)
        std::cerr << "distro.example.toml: " << warning << '\n';
    require(example.load_warnings.empty(), "the example config gives no warning");
    alfs::core::DistroConfig saved = example;
    saved.accounts.users.push_back({.name = "pkr"});
    saved.save_to_file(path.string());
    require(alfs::core::DistroConfig::load_from_file(path.string()).load_warnings.empty(),
            "a saved config gives no warning");
    std::filesystem::remove(path);
}

/// @brief Checks the configuration defaults, loading and saving `distro.toml`, the build
///        options, the network settings, and the refusal of invalid values.
/// @throws std::runtime_error If a check fails.
void test_options_round_trip()
{
    using namespace alfs::core;

    const DistroConfig default_config;
    require(default_config.test_level == "none", "tests are off by default");
    require(!default_config.run_tests, "test runs are off by default");
    require(!default_config.strip_binaries, "stripping is off by default");
    require(!default_config.save_temp_system, "the temporary system is not saved by default");
    require(default_config.temp_system_output == "./alfs-temp-system.tar.zst",
            "the temporary system archive has a default path");

    const auto config_path = alfs::test::make_temp_file("alfs-next-config", ".toml");
    {
        std::ofstream config_file(config_path);
        require(static_cast<bool>(config_file), "the temporary config file can be created");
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
    require(config.profile == "glfs", "the profile is read");
    require(config.image_output == "./test-disk.img", "the image output is read");
    require(config.image_format == "qcow2", "the image format is read");
    require(config.image_boot_mode == "uefi", "the image boot mode is read");
    require(config.image_size == "4G", "the image size is read");
    require(config.image_esp_size_mb == 512, "the ESP size is read");
    require(!config.image_generate_initramfs, "the initramfs setting is read");
    require(config.image_kernel_cmdline == "rw root=/dev/sda2", "the kernel command line is read");
    require(config.test_level == "all", "the test level is read");
    require(config.run_tests, "test level all runs tests");
    require(config.strip_binaries, "stripping is read");
    require(config.save_temp_system, "saving the temporary system is read");
    require(config.temp_system_output == "./test-temp-system.tar.zst",
            "the temporary system path is read");
    require(config.cache_dir == "./test-source-cache", "the cache directory is read");
    require(config.source_cache_dir == "/var/cache/alfs/prefetched",
            "the source cache directory is read");
    require(config.mirrors.size() == 2, "both mirrors are read");
    require(config.mirrors.at("https://ftp.gnu.org/gnu/") == "https://mirror.example.com/gnu/",
            "the GNU mirror is read");
    require(config.mirrors.at("https://www.kernel.org/pub/") ==
                "https://mirrors.example.net/kernel/",
            "the kernel mirror is read");
    require(config.del_la_files, "the libtool archive cleanup is read");
    require(config.optimize_preset == "custom", "the optimization preset is read");
    require(config.cflags == "-O3 -pipe -march=native", "CFLAGS are read");
    require(config.cxxflags == "-O3 -pipe -march=native", "CXXFLAGS are read");
    require(config.ldflags == "-Wl,-O1,--as-needed", "LDFLAGS are read");
    require(config.rustflags == "-C target-cpu=native -C opt-level=3", "RUSTFLAGS are read");
    const OptimizationFlags custom_flags = config.effective_optimization_flags(nullptr);
    require(custom_flags.cflags == config.cflags, "the custom preset uses the configured CFLAGS");
    require(custom_flags.cxxflags == config.cxxflags,
            "the custom preset uses the configured CXXFLAGS");
    require(custom_flags.ldflags == config.ldflags,
            "the custom preset uses the configured LDFLAGS");
    require(custom_flags.rustflags == config.rustflags,
            "the custom preset uses the configured RUSTFLAGS");
    DistroConfig preset_config;
    const OptimizationFlags none_flags = preset_config.effective_optimization_flags(nullptr);
    require(none_flags.cflags.empty() && none_flags.cxxflags.empty() &&
                none_flags.ldflags.empty() && none_flags.rustflags.empty(),
            "no preset sets no flags");
    preset_config.optimize_preset = "safe";
    const OptimizationFlags safe_flags = preset_config.effective_optimization_flags(nullptr);
    require(safe_flags.cflags == "-O2 -pipe", "the safe preset sets its CFLAGS");
    require(safe_flags.cxxflags == "-O2 -pipe", "the safe preset sets its CXXFLAGS");
    require(safe_flags.ldflags == "-Wl,-O1,--as-needed", "the safe preset sets its LDFLAGS");
    require(safe_flags.rustflags == "-C opt-level=2", "the safe preset sets its RUSTFLAGS");
    preset_config.optimize_preset = "native";
    const OptimizationFlags native_flags = preset_config.effective_optimization_flags(nullptr);
    require(native_flags.cflags == "-O3 -pipe -march=native", "the native preset sets its CFLAGS");
    require(native_flags.cxxflags == "-O3 -pipe -march=native",
            "the native preset sets its CXXFLAGS");
    require(native_flags.ldflags == "-Wl,-O1,--as-needed", "the native preset sets its LDFLAGS");
    require(native_flags.rustflags == "-C target-cpu=native -C opt-level=3",
            "the native preset sets its RUSTFLAGS");
    preset_config.optimize_preset = "aggressive";
    const OptimizationFlags aggressive_flags = preset_config.effective_optimization_flags(nullptr);
    require(aggressive_flags.cflags == "-O3 -pipe" && aggressive_flags.cxxflags == "-O3 -pipe",
            "the aggressive preset sets -O3 without a processor");
    require(aggressive_flags.ldflags == "-Wl,-O1,--as-needed",
            "the aggressive preset sets its LDFLAGS");
    require(aggressive_flags.rustflags == "-C opt-level=3",
            "the aggressive preset sets its RUSTFLAGS");
    require(optimization_preset_label("aggressive") == "aggressive (-O3 -pipe)",
            "the aggressive preset label shows its flags");
    require(optimization_preset_label("safe") == "safe (-O2 -pipe)",
            "the safe preset label shows its flags");
    require(optimization_preset_label("native") == "native (-O3 -pipe -march=native)",
            "the native preset label shows its flags");
    require(optimization_preset_label("none") == "none", "the none preset label is its name");
    require(optimization_preset_label("custom") == "custom", "the custom preset label is its name");
    require(!builtin_optimization_flags("custom"), "the custom preset has no built-in flags");
    preset_config.optimize_preset = "invalid";
    bool invalid_preset_rejected = false;
    try
    {
        (void)preset_config.effective_optimization_flags(nullptr);
    }
    catch (const std::runtime_error &)
    {
        invalid_preset_rejected = true;
    }
    require(invalid_preset_rejected, "an unknown optimization preset is rejected");
    require(config.mta == "exim", "the MTA is read");
    // An IP address without network_mode selects the static mode.
    require(config.network_mode == "static", "an IP address without a network mode selects static");
    require(config.network_mode_configured, "the inferred network mode counts as configured");
    require(config.network_device == "enp0s3", "the network device is read");
    require(config.ip_address == "192.168.1.10/24", "the IP address is read");
    require(config.gateway == "192.168.1.1", "the gateway is read");
    require(config.dns_server == "1.1.1.1", "the DNS server is read");
    require(config.domain_name == "localdomain", "the domain name is read");
    require(config.network_device_configured, "the network device counts as configured");
    require(config.ip_address_configured, "the IP address counts as configured");
    require(config.gateway_configured, "the gateway counts as configured");
    require(config.dns_server_configured, "the DNS server counts as configured");
    require(config.domain_name_configured, "the domain name counts as configured");
    require(config.hostname == "builder-host", "the hostname is read");
    require(config.timezone == "Europe/Helsinki", "the timezone is read");
    require(config.locale == "fi_FI.UTF-8", "the locale is read");
    require(config.keymap == "fi", "the keymap is read");
    require(config.paper_size == "letter", "the paper size is read");
    require(config.kernel_config == "/home/tester/.config", "the kernel config is read");
    require(config.kernel_config_configured, "the kernel config counts as configured");
    require(config.hostname_configured, "the hostname counts as configured");
    require(config.timezone_configured, "the timezone counts as configured");
    require(config.locale_configured, "the locale counts as configured");
    require(config.keymap_configured, "the keymap counts as configured");
    require(config.root_device_configured, "the root device counts as configured");
    require(config.root_fstype_configured, "the root file system type counts as configured");
    require(config.root_device == "/dev/nvme0n1p2", "the root device is read");
    require(config.root_fstype == "btrfs", "the root file system type is read");

    SystemConfig build_system;
    build_system.hostname = "plan-host";
    build_system.paper_size = "A4";
    config.apply_system_overrides(build_system);
    require(build_system.hostname == "builder-host",
            "the configured hostname overrides the system default");
    require(build_system.timezone == "Europe/Helsinki",
            "the configured timezone overrides the system default");
    require(build_system.locale == "fi_FI.UTF-8",
            "the configured locale overrides the system default");
    require(build_system.keymap == "fi", "the configured keymap overrides the system default");
    require(build_system.kernel_config == "/home/tester/.config",
            "the configured kernel config overrides the system default");
    require(build_system.root_device == "/dev/nvme0n1p2",
            "the configured root device overrides the system default");
    require(build_system.root_fstype == "btrfs",
            "the configured root file system type overrides the system default");
    require(build_system.network_mode == "static",
            "the configured network mode overrides the system default");
    require(build_system.network_device == "enp0s3",
            "the configured network device overrides the system default");
    require(build_system.ip_address == "192.168.1.10/24",
            "the configured IP address overrides the system default");
    require(build_system.gateway == "192.168.1.1",
            "the configured gateway overrides the system default");
    require(build_system.dns_server == "1.1.1.1",
            "the configured DNS server overrides the system default");
    require(build_system.domain_name == "localdomain",
            "the configured domain name overrides the system default");
    require(build_system.paper_size == "A4", "an unconfigured paper size keeps the system value");
    require(config.mlfs_dir == "./books/mlfs", "the MLFS directory is read");
    require(config.mlfs_repo == "https://git.linuxfromscratch.org/lfs.git",
            "the MLFS repository is read");
    require(config.slfs_dir == "./books/slfs", "the SLFS directory is read");
    require(config.slfs_repo == "https://github.com/glfs-book/slfs", "the SLFS repository is read");
    require(config.slfs_branch.empty(), "the SLFS branch defaults to empty");

    config.slfs_dir = "./custom/slfs";
    config.slfs_branch = "test-branch";
    config.save_to_file(config_path.string());

    auto saved_config = DistroConfig::load_from_file(config_path.string());
    require(saved_config.mlfs_dir == "./books/mlfs", "saving keeps the MLFS directory");
    require(saved_config.mlfs_repo == "https://git.linuxfromscratch.org/lfs.git",
            "saving keeps the MLFS repository");
    require(saved_config.slfs_dir == "./custom/slfs", "saving keeps the changed SLFS directory");
    require(saved_config.slfs_repo == "https://github.com/glfs-book/slfs",
            "saving keeps the SLFS repository");
    require(saved_config.slfs_branch == "test-branch", "saving keeps the changed SLFS branch");
    require(saved_config.test_level == "all", "saving keeps the test level");
    require(saved_config.run_tests, "saving keeps test runs on");
    require(saved_config.strip_binaries, "saving keeps stripping on");
    require(saved_config.save_temp_system, "saving keeps saving the temporary system");
    require(saved_config.temp_system_output == "./test-temp-system.tar.zst",
            "saving keeps the temporary system path");
    require(saved_config.cache_dir == "./test-source-cache", "saving keeps the cache directory");
    require(saved_config.source_cache_dir == "/var/cache/alfs/prefetched",
            "saving keeps the source cache directory");
    require(saved_config.mirrors.size() == 2, "saving keeps both mirrors");
    require(saved_config.mirrors.at("https://ftp.gnu.org/gnu/") ==
                "https://mirror.example.com/gnu/",
            "saving keeps the GNU mirror");
    require(saved_config.mirrors.at("https://www.kernel.org/pub/") ==
                "https://mirrors.example.net/kernel/",
            "saving keeps the kernel mirror");
    require(saved_config.del_la_files, "saving keeps the libtool archive cleanup");
    require(saved_config.optimize_preset == "custom", "saving keeps the optimization preset");
    require(saved_config.cflags == "-O3 -pipe -march=native", "saving keeps CFLAGS");
    require(saved_config.cxxflags == "-O3 -pipe -march=native", "saving keeps CXXFLAGS");
    require(saved_config.ldflags == "-Wl,-O1,--as-needed", "saving keeps LDFLAGS");
    require(saved_config.rustflags == "-C target-cpu=native -C opt-level=3",
            "saving keeps RUSTFLAGS");
    require(saved_config.mta == "exim", "saving keeps the MTA");
    require(saved_config.hostname == "builder-host", "saving keeps the hostname");
    require(saved_config.timezone == "Europe/Helsinki", "saving keeps the timezone");
    require(saved_config.locale == "fi_FI.UTF-8", "saving keeps the locale");
    require(saved_config.keymap == "fi", "saving keeps the keymap");
    require(saved_config.paper_size == "letter", "saving keeps the paper size");
    require(saved_config.kernel_config == "/home/tester/.config", "saving keeps the kernel config");
    require(saved_config.root_device == "/dev/nvme0n1p2", "saving keeps the root device");
    require(saved_config.root_fstype == "btrfs", "saving keeps the root file system type");
    require(saved_config.network_mode == "static", "saving keeps the network mode");
    require(saved_config.network_device == "enp0s3", "saving keeps the network device");
    require(saved_config.ip_address == "192.168.1.10/24", "saving keeps the IP address");
    require(saved_config.gateway == "192.168.1.1", "saving keeps the gateway");
    require(saved_config.dns_server == "1.1.1.1", "saving keeps the DNS server");
    require(saved_config.domain_name == "localdomain", "saving keeps the domain name");
    require(saved_config.network_device_configured, "saving keeps the network device configured");
    require(saved_config.ip_address_configured, "saving keeps the IP address configured");
    require(saved_config.gateway_configured, "saving keeps the gateway configured");
    require(saved_config.dns_server_configured, "saving keeps the DNS server configured");
    require(saved_config.domain_name_configured, "saving keeps the domain name configured");

    const auto repos = alfs::parser::BookFetcher::default_repos(saved_config);
    require(repos.size() == 5, "there are five book repositories");
    require(repos[0].name == "LFS", "the first repository is LFS");
    require(repos[0].target_dir == "./books/lfs", "LFS uses the default directory");
    require(repos[0].branch.empty(), "LFS has no branch");
    require(repos[1].name == "MLFS", "the second repository is MLFS");
    require(repos[1].target_dir == "./books/mlfs", "MLFS uses the configured directory");
    require(repos[1].repo_url == "https://git.linuxfromscratch.org/lfs.git",
            "MLFS uses the configured repository");
    require(repos[1].branch == "multilib", "MLFS uses the multilib branch");
    require(repos.back().name == "SLFS", "the last repository is SLFS");
    require(repos.back().target_dir == "./custom/slfs", "SLFS uses the configured directory");
    require(repos.back().repo_url == "https://github.com/glfs-book/slfs",
            "SLFS uses the configured repository");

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
    require(missing_mlfs_rejected, "an MLFS profile without the MLFS book is rejected");

    const auto legacy_config_path = config_path.string() + ".legacy";
    {
        std::ofstream legacy_config(legacy_config_path);
        legacy_config << R"(
[selection]
packages = ["glfs:mesa"]
)";
    }
    const auto inferred_config = DistroConfig::load_from_file(legacy_config_path);
    require(inferred_config.profile == "glfs", "the profile is inferred from the legacy config");
    require(inferred_config.cache_dir.empty(), "a legacy config has no cache directory");
    require(inferred_config.source_cache_dir.empty(),
            "a legacy config has no source cache directory");
    require(inferred_config.mirrors.empty(), "a legacy config has no mirrors");
    require(inferred_config.mta == "postfix", "a legacy config uses postfix");
    require(!inferred_config.del_la_files, "a legacy config keeps libtool archives");
    require(inferred_config.track_files, "a legacy config tracks files");
    require(inferred_config.track_method == "auto",
            "a legacy config picks the tracking method automatically");
    require(inferred_config.optimize_preset == "none",
            "a legacy config has no optimization preset");
    require(inferred_config.cflags.empty(), "a legacy config has no CFLAGS");
    require(inferred_config.cxxflags.empty(), "a legacy config has no CXXFLAGS");
    require(inferred_config.ldflags.empty(), "a legacy config has no LDFLAGS");
    require(inferred_config.rustflags.empty(), "a legacy config has no RUSTFLAGS");
    require(inferred_config.network_mode == "none", "a legacy config has no network");
    require(!inferred_config.network_mode_configured,
            "a legacy config has no configured network mode");
    require(inferred_config.network_device.empty(), "a legacy config has no network device");
    require(inferred_config.ip_address.empty(), "a legacy config has no IP address");
    require(inferred_config.gateway.empty(), "a legacy config has no gateway");
    require(inferred_config.dns_server.empty(), "a legacy config has no DNS server");
    require(inferred_config.domain_name.empty(), "a legacy config has no domain name");
    require(!inferred_config.network_device_configured,
            "a legacy config has no configured network device");
    require(!inferred_config.ip_address_configured, "a legacy config has no configured IP address");
    require(!inferred_config.gateway_configured, "a legacy config has no configured gateway");
    require(!inferred_config.dns_server_configured, "a legacy config has no configured DNS server");
    require(!inferred_config.domain_name_configured,
            "a legacy config has no configured domain name");
    require(!inferred_config.hostname_configured, "a legacy config has no configured hostname");
    require(!inferred_config.timezone_configured, "a legacy config has no configured timezone");
    require(!inferred_config.locale_configured, "a legacy config has no configured locale");
    require(!inferred_config.keymap_configured, "a legacy config has no configured keymap");
    require(!inferred_config.kernel_config_configured,
            "a legacy config has no configured kernel config");
    require(!inferred_config.root_device_configured,
            "a legacy config has no configured root device");
    require(!inferred_config.root_fstype_configured,
            "a legacy config has no configured root file system type");
    require(inferred_config.image_output == "./alfs-disk.img",
            "a legacy config uses the default image output");
    require(inferred_config.image_format == "raw", "a legacy config uses the raw image format");
    require(inferred_config.image_boot_mode == "hybrid",
            "a legacy config uses the hybrid boot mode");
    require(inferred_config.image_size == "auto", "a legacy config sizes the image automatically");
    require(inferred_config.image_esp_size_mb == 256, "a legacy config uses the default ESP size");
    require(inferred_config.image_generate_initramfs, "a legacy config generates an initramfs");
    require(inferred_config.image_kernel_cmdline == "rw quiet",
            "a legacy config uses the default kernel command line");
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
        require(rejected, "an invalid image setting is rejected");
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
        require(rejected, "an unknown tracking method is rejected");
        std::filesystem::remove(invalid_image_path);
    }

    config.track_files = false;
    config.track_method = "snapshot";
    config.package_format = "deb";
    config.package_dir = "./out-pkgs";
    config.custom_file = "./custom_packages.toml";
    config.save_to_file(config_path.string());
    auto reloaded_track = DistroConfig::load_from_file(config_path.string());
    require(reloaded_track.image_output == "./test-disk.img", "saving keeps the image output");
    require(reloaded_track.image_format == "qcow2", "saving keeps the image format");
    require(reloaded_track.image_boot_mode == "uefi", "saving keeps the image boot mode");
    require(reloaded_track.image_size == "4G", "saving keeps the image size");
    require(reloaded_track.image_esp_size_mb == 512, "saving keeps the ESP size");
    require(!reloaded_track.image_generate_initramfs, "saving keeps the initramfs setting");
    require(reloaded_track.image_kernel_cmdline == "rw root=/dev/sda2",
            "saving keeps the kernel command line");
    require(!reloaded_track.track_files, "saving keeps file tracking off");
    require(reloaded_track.track_method == "snapshot", "saving keeps the tracking method");
    require(reloaded_track.package_format == "deb", "saving keeps the package format");
    require(reloaded_track.package_dir == "./out-pkgs", "saving keeps the package directory");
    require(reloaded_track.custom_file == "./custom_packages.toml",
            "saving keeps the custom packages file");
    require(reloaded_track.source_cache_dir == "/var/cache/alfs/prefetched",
            "saving keeps the source cache directory");
    require(reloaded_track.mirrors.size() == 2, "saving keeps both mirrors");

    config.source_cache_dir = "./prefetched-sources";
    config.mirrors.clear();
    config.mirrors["https://example.org/sources/"] = "https://cdn.example.net/sources/";
    config.save_to_file(config_path.string());
    const auto reloaded_prefetch = DistroConfig::load_from_file(config_path.string());
    require(reloaded_prefetch.source_cache_dir == "./prefetched-sources",
            "saving keeps the changed source cache directory");
    require(reloaded_prefetch.mirrors.size() == 1, "saving keeps the one mirror");
    require(reloaded_prefetch.mirrors.at("https://example.org/sources/") ==
                "https://cdn.example.net/sources/",
            "saving keeps the mirror mapping");

    config.mirrors.clear();
    config.save_to_file(config_path.string());
    const auto reloaded_without_mirrors = DistroConfig::load_from_file(config_path.string());
    require(reloaded_without_mirrors.mirrors.empty(), "saving without mirrors writes none");
    require(reloaded_without_mirrors.source_cache_dir == "./prefetched-sources",
            "saving without mirrors keeps the source cache directory");

    config.test_level = "critical";
    config.run_tests = false;
    config.save_to_file(config_path.string());
    require(config.run_tests, "saving derives test runs from the critical test level");
    const auto reloaded_critical = DistroConfig::load_from_file(config_path.string());
    require(reloaded_critical.test_level == "critical", "the critical test level is kept");
    require(reloaded_critical.run_tests, "the critical test level runs tests");

    config.test_level = "none";
    config.run_tests = true;
    config.save_to_file(config_path.string());
    require(!config.run_tests, "saving derives no test runs from the none test level");
    const auto reloaded_none = DistroConfig::load_from_file(config_path.string());
    require(reloaded_none.test_level == "none", "the none test level is kept");
    require(!reloaded_none.run_tests, "the none test level runs no tests");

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
    require(invalid_test_level_rejected, "an unknown test level is rejected");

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
    require(options.keep_build_trees == std::vector<std::string>{"linux", "blfs:nvidia"},
            "the kept build trees are read");
    require(options.download_retries == 7 && options.download_timeout == 45,
            "the download retries and timeout are read");
    require(options.adaptive_jobs && options.memory_reserve_mb == 3072,
            "adaptive jobs and the memory reserve are read");
    require(options.build_tree_placement == "auto" && options.build_tree_dir == "/srv/fast",
            "the build tree placement and directory are read");
    require(options.locale_set == "minimal", "the locale set is read");
    require(options.console_font == "Lat2-Terminus16" && options.console_font_configured,
            "the console font is read and counts as configured");
    require(options.console_loglevel == 4 && options.console_loglevel_configured,
            "the console log level is read and counts as configured");
    require(options.fstab_file == "/etc/my-fstab" && options.fstab_file_configured,
            "the fstab file is read and counts as configured");
    require(options.secondary_dns_server == "9.9.9.9" && options.secondary_dns_server_configured,
            "the secondary DNS server is read and counts as configured");
    SystemConfig option_system;
    options.apply_system_overrides(option_system);
    require(option_system.console_font == "Lat2-Terminus16",
            "the configured console font overrides the system default");
    require(option_system.console_loglevel == 4,
            "the configured console log level overrides the system default");
    require(option_system.fstab_file == "/etc/my-fstab",
            "the configured fstab file overrides the system default");
    require(option_system.secondary_dns_server == "9.9.9.9",
            "the configured secondary DNS server overrides the system default");
    options.save_to_file(options_path);
    const auto reloaded_options = DistroConfig::load_from_file(options_path);
    require(reloaded_options.keep_build_trees == options.keep_build_trees,
            "saving keeps the kept build trees");
    require(reloaded_options.download_retries == 7 && reloaded_options.download_timeout == 45,
            "saving keeps the download retries and timeout");
    require(reloaded_options.adaptive_jobs && reloaded_options.memory_reserve_mb == 3072,
            "saving keeps adaptive jobs and the memory reserve");
    require(reloaded_options.build_tree_placement == "auto" &&
                reloaded_options.build_tree_dir == "/srv/fast",
            "saving keeps the build tree placement and directory");
    require(reloaded_options.locale_set == "minimal", "saving keeps the locale set");
    require(reloaded_options.console_loglevel == 4, "saving keeps the console log level");
    require(reloaded_options.fstab_file == "/etc/my-fstab", "saving keeps the fstab file");
    const DistroConfig defaults;
    require(defaults.keep_build_trees.empty() && defaults.download_retries == 4 &&
                defaults.download_timeout == 30 && defaults.locale_set == "full" &&
                defaults.console_loglevel == 0 && !defaults.adaptive_jobs &&
                defaults.memory_reserve_mb == 2048 && defaults.build_tree_placement == "sources" &&
                defaults.build_tree_dir.empty(),
            "the first-group options have their defaults");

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
        require(rejected, "an invalid build or system option is rejected");
    }

    {
        std::ofstream dhcp_config(options_path);
        dhcp_config << "[system]\nnetwork_mode = \"dhcp\"\nip_address = \"10.0.0.5/24\"\n";
    }
    const auto dhcp = DistroConfig::load_from_file(options_path);
    // An explicit mode wins over the address-based inference.
    require(dhcp.network_mode == "dhcp",
            "an explicit network mode wins over the address-based inference");
    require(dhcp.network_mode_configured, "the explicit network mode counts as configured");

    std::filesystem::remove(options_path);
    std::filesystem::remove(config_path);
    std::filesystem::remove(invalid_test_level_path);
}

} // namespace

/// @brief Verifies configuration parsing, source-cache round trips, and repository defaults.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("strict_values", test_strict_values);
    cases.run("target_cpu_keys", test_target_cpu_keys);
    cases.run("save_atomically", test_save_atomically);
    cases.run("options_round_trip", test_options_round_trip);
    cases.run("replaceables", test_replaceables);
    cases.run("password_placeholders", test_password_placeholders);
    cases.run("firmware_settings", test_firmware_settings);
    cases.run("placeholder_rules", test_placeholder_rules);
    cases.run("placeholder_rule_files", test_placeholder_rule_files);
    cases.run("book_revisions", test_book_revisions);
    cases.run("pinned_checkout", test_pinned_checkout);
    cases.run("base_book_flavour", test_base_book_flavour);
    return cases.finish();
}
