#include "alfs/core/Accounts.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/PlaceholderRules.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/runner/AccountSetup.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/tui/UserSettings.hpp"

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>

#include <crypt.h>
#include <sys/stat.h>

#include "TestTempDir.hpp"

#ifndef ALFS_SOURCE_DIR
#define ALFS_SOURCE_DIR "."
#endif

namespace
{
namespace fs = std::filesystem;
using alfs::core::AccountSettings;
using alfs::core::DistroConfig;
using alfs::core::SudoAccess;
using alfs::core::UserAccount;

/// @brief A valid SHA-512 crypt hash used as fixture ("secret" with salt "saltsalt").
const std::string kHashA = "$6$saltsalt$TVLlQcbpFVof5W3Yz4DTP6gRstiNuHwwTt6GLc1E5n0U0aDehy0S5knV8"
                           "wiOQSpT0Y77vwPZN.Pq.H91p5hVO1";
/// @brief A second valid SHA-512 crypt hash.
const std::string kHashB = "$6$rounds=5000$abc$" + std::string(86, 'x');

/// @brief Scratch directory removed on destruction.
struct TemporaryDirectory
{
    fs::path path = alfs::test::make_temp_dir("alfs-next-accounts");
    TemporaryDirectory() { fs::create_directories(path); }
    ~TemporaryDirectory()
    {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    TemporaryDirectory(TemporaryDirectory &&) = delete;
    TemporaryDirectory &operator=(TemporaryDirectory &&) = delete;
};

/// @brief Writes a text file.
/// @param path Destination.
/// @param text Contents.
/// @throws None.
void write_text(const fs::path &path, const std::string &text)
{
    std::ofstream file(path);
    file << text;
}

/// @brief Reads a whole text file.
/// @param path File.
/// @return Contents, empty when missing.
/// @throws None.
std::string read_text(const fs::path &path)
{
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

/// @brief Writes an executable shell script.
/// @param path Destination.
/// @param body Script after the `#!/bin/sh` line.
/// @throws None.
void write_executable(const fs::path &path, const std::string &body)
{
    write_text(path, "#!/bin/sh\n" + body);
    fs::permissions(path, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec);
}

/// @brief Tells whether loading a configuration text throws std::runtime_error.
/// @param dir Scratch directory.
/// @param text Configuration text.
/// @return True when the text is rejected.
/// @throws None.
bool rejected(const fs::path &dir, const std::string &text)
{
    write_text(dir / "bad.toml", text);
    try
    {
        (void)DistroConfig::load_from_file((dir / "bad.toml").string());
    }
    catch (const std::runtime_error &)
    {
        return true;
    }
    return false;
}

/// @brief Loads `[system]`/`[[users]]`, round-trips them, and rejects invalid values.
/// @throws std::runtime_error If loading a valid file fails.
void test_config_parsing()
{
    const TemporaryDirectory temp;
    const fs::path path = temp.path / "distro.toml";
    write_text(path, "[system]\nroot_password_hash = \"" + kHashA +
                         "\"\n\n[[users]]\nname = \"pkr\"\ngroups = [\"wheel\", \"audio\"]\n"
                         "password_hash = \"" +
                         kHashB +
                         "\"\nsudo = \"nopasswd\"\nexpire_password = true\n\n"
                         "[[users]]\nname = \"guest\"\nshell = \"/bin/sh\"\n");
    DistroConfig config = DistroConfig::load_from_file(path.string());
    assert(config.accounts.root_password_hash == kHashA);
    assert(config.accounts.users.size() == 2);
    const UserAccount &pkr = config.accounts.users[0];
    assert(pkr.name == "pkr" && pkr.groups.size() == 2 && pkr.groups[1] == "audio");
    assert(pkr.shell == "/bin/bash" && pkr.password_hash == kHashB);
    assert(pkr.sudo == SudoAccess::NoPassword && pkr.expire_password);
    const UserAccount &guest = config.accounts.users[1];
    assert(guest.shell == "/bin/sh" && guest.password_hash.empty());
    assert(guest.sudo == SudoAccess::None && !guest.expire_password);
    assert(config.accounts.wants_sudo());

    // A config holding password hashes is readable by its owner only, even
    // when the file it replaces was world-readable.
    std::ofstream(temp.path / "saved.toml") << "# old\n";
    fs::permissions(temp.path / "saved.toml", fs::perms::owner_read | fs::perms::owner_write |
                                                  fs::perms::group_read | fs::perms::others_read);
    config.save_to_file((temp.path / "saved.toml").string());
    assert((fs::status(temp.path / "saved.toml").permissions() & fs::perms::all) ==
           (fs::perms::owner_read | fs::perms::owner_write));
    const DistroConfig reloaded = DistroConfig::load_from_file((temp.path / "saved.toml").string());
    assert(reloaded.accounts == config.accounts);

    // So is one holding a package password in [replaceables].
    DistroConfig package_password;
    package_password.replaceables = {{"<new-password>", "s3cret"}};
    fs::permissions(temp.path / "saved.toml", fs::perms::owner_read | fs::perms::owner_write |
                                                  fs::perms::group_read | fs::perms::others_read);
    package_password.save_to_file((temp.path / "saved.toml").string());
    assert((fs::status(temp.path / "saved.toml").permissions() & fs::perms::all) ==
           (fs::perms::owner_read | fs::perms::owner_write));

    const DistroConfig empty;
    assert(empty.to_toml().find("users") == std::string::npos);
    assert(empty.to_toml().find("root_password_hash") == std::string::npos);

    const fs::path dir = temp.path;
    assert(rejected(dir, "[system]\nroot_password_hash = \"secret\"\n"));
    assert(rejected(dir, "[system]\nroot_password_hash = \"$1$abc$def\"\n"));
    assert(rejected(dir, "[[users]]\nname = \"Pkr\"\n"));
    assert(rejected(dir, "[[users]]\nname = \"root\"\n"));
    assert(rejected(dir, "[[users]]\ngroups = [\"wheel\"]\n"));
    assert(rejected(dir, "[[users]]\nname = \"a\"\n[[users]]\nname = \"a\"\n"));
    assert(rejected(dir, "[[users]]\nname = \"a\"\nsudo = \"yes\"\n"));
    assert(rejected(dir, "[[users]]\nname = \"a\"\nshell = \"bash\"\n"));
    assert(rejected(dir, "[[users]]\nname = \"a\"\nshell = \"/bin/ba sh\"\n"));
    assert(rejected(dir, "[[users]]\nname = \"a\"\ngroups = [\"wh eel\"]\n"));
    assert(rejected(dir, "[[users]]\nname = \"a\"\ngroups = \"wheel\"\n"));
    assert(rejected(dir, "[[users]]\nname = \"a\"\npassword_hash = \"plain\"\n"));
}

/// @brief Checks the hash, name, and shell validators.
/// @throws None.
void test_validators()
{
    using alfs::core::is_valid_account_name;
    using alfs::core::is_valid_login_shell;
    using alfs::core::is_valid_password_hash;
    assert(is_valid_password_hash(kHashA));
    assert(is_valid_password_hash(kHashB));
    assert(is_valid_password_hash("$y$j9T$abcdefgh$" + std::string(43, 'A')));
    assert(!is_valid_password_hash("$y$j9T$abcdefgh$" + std::string(42, 'A')));
    assert(!is_valid_password_hash("$6$saltsalt$" + std::string(85, 'x')));
    assert(!is_valid_password_hash("$6$saltsaltsaltsalts$" + std::string(86, 'x')));
    assert(!is_valid_password_hash("$6$rounds=$abc$" + std::string(86, 'x')));
    assert(!is_valid_password_hash("$6$sa:t$" + std::string(86, 'x')));
    assert(!is_valid_password_hash("!"));
    assert(!is_valid_password_hash(""));
    assert(is_valid_account_name("pkr") && is_valid_account_name("_svc-1"));
    assert(!is_valid_account_name("1abc") && !is_valid_account_name("a.b"));
    assert(!is_valid_account_name(std::string(33, 'a')));
    assert(is_valid_login_shell("/usr/bin/zsh"));
    assert(!is_valid_login_shell("/bin/sh'") && !is_valid_login_shell("/"));
    assert(alfs::core::parse_sudo_access("password") == SudoAccess::Password);
    assert(!alfs::core::parse_sudo_access("all"));
}

/// @brief Hashes a password and verifies it with libxcrypt.
/// @throws std::runtime_error If hashing fails.
void test_hash_password()
{
    const std::string first = alfs::core::hash_password("correct horse");
    const std::string second = alfs::core::hash_password("correct horse");
    assert(first.starts_with("$6$") && alfs::core::is_valid_password_hash(first));
    assert(first != second);
    crypt_data data{};
    const char *again = crypt_r("correct horse", first.c_str(), &data);
    assert(again != nullptr && first == again);
    const char *wrong = crypt_r("wrong horse", first.c_str(), &data);
    assert(wrong != nullptr && first != wrong);
    bool threw = false;
    try
    {
        (void)alfs::core::hash_password("");
    }
    catch (const std::runtime_error &)
    {
        threw = true;
    }
    assert(threw);
    // crypt_r() would stop at the NUL and hash only "correct".
    bool refused_nul = false;
    try
    {
        (void)alfs::core::hash_password(std::string_view("correct\0horse", 13));
    }
    catch (const std::runtime_error &error)
    {
        refused_nul = std::string(error.what()).find("NUL") != std::string::npos;
    }
    assert(refused_nul);
}

/// @brief The first user's name is the `<username>` default; `[replaceables]` wins.
/// @throws std::runtime_error If the shipped rules cannot be loaded.
void test_username_default()
{
    const auto rules = alfs::core::PlaceholderRules::load_from_file(fs::path(ALFS_SOURCE_DIR) /
                                                                    "rules" / "placeholders.toml");
    DistroConfig config;
    config = DistroConfig{};
    assert(!alfs::core::missing_username_account_warning(config, rules));
    config.replaceables["<username>"] = "root";
    assert(!alfs::core::missing_username_account_warning(config, rules));
    config.replaceables["<username>"] = "pkr";
    const auto missing = alfs::core::missing_username_account_warning(config, rules);
    assert(missing && missing->find("pkr") != std::string::npos &&
           missing->find("[[users]]") != std::string::npos);

    config.replaceables.clear();
    auto values = rules.values_for(alfs::core::BookSource::BLFS, config);
    assert(!values.contains("<username>") || values.at("<username>").empty());
    config.accounts.users.push_back({.name = "pkr"});
    config.accounts.users.push_back({.name = "other"});
    values = rules.values_for(alfs::core::BookSource::BLFS, config);
    assert(values.at("<username>") == "pkr");
    assert(!alfs::core::missing_username_account_warning(config, rules));
    assert(rules.default_value("<username>", alfs::core::BookSource::LFS, config) == "pkr");
    config.replaceables["<username>"] = "someone";
    values = rules.values_for(alfs::core::BookSource::BLFS, config);
    assert(values.at("<username>") == "someone");
    const auto mismatch = alfs::core::missing_username_account_warning(config, rules);
    assert(mismatch && mismatch->find("someone") != std::string::npos);
}

/// @brief Password hashes do not make a plan stale; names and sudo do.
/// @throws std::runtime_error If hashing fails.
void test_plan_hash()
{
    DistroConfig config;
    config.accounts.users.push_back({.name = "pkr"});
    const std::string base = alfs::core::plan_config_hash(config);
    DistroConfig changed = config;
    changed.accounts.root_password_hash = kHashA;
    changed.accounts.users[0].password_hash = kHashB;
    changed.accounts.users[0].groups = {"wheel"};
    changed.accounts.users[0].expire_password = true;
    assert(alfs::core::plan_config_hash(changed) == base);
    changed.accounts.users[0].sudo = SudoAccess::Password;
    assert(alfs::core::plan_config_hash(changed) != base);
    changed = config;
    changed.accounts.users[0].name = "other";
    assert(alfs::core::plan_config_hash(changed) != base);
}

/// @brief Checks when a build needs a root password.
/// @throws None.
void test_missing_root_password()
{
    alfs::core::BuildPlan plan;
    plan.nodes["blfs:wget"].book = alfs::core::BookSource::BLFS;
    AccountSettings accounts;
    assert(!alfs::core::missing_root_password(plan, accounts) && "add-on packages need none");
    plan.nodes["lfs:shadow"].book = alfs::core::BookSource::LFS;
    const std::optional<std::string> problem = alfs::core::missing_root_password(plan, accounts);
    assert(problem && problem->find("root_password_hash") != std::string::npos);
    plan.nodes.erase("lfs:shadow");
    plan.nodes["mlfs:shadow"].book = alfs::core::BookSource::MLFS;
    assert(alfs::core::missing_root_password(plan, accounts) && "MLFS is a base system too");
    accounts.root_password_hash = kHashA;
    assert(!alfs::core::missing_root_password(plan, accounts));
}

/// @brief Settings used by the script tests: an existing and a new user.
/// @return Accounts with a root hash, sudo levels, groups, and an expiry.
/// @throws None.
AccountSettings sample_accounts()
{
    AccountSettings accounts;
    accounts.root_password_hash = kHashA;
    accounts.users.push_back({.name = "olduser",
                              .groups = {"wheel", "nosuchgroup"},
                              .password_hash = kHashB,
                              .sudo = SudoAccess::NoPassword,
                              .expire_password = true});
    accounts.users.push_back({.name = "newbie", .shell = "/bin/sh", .sudo = SudoAccess::Password});
    accounts.users.push_back({.name = "plain"});
    return accounts;
}

/// @brief Checks the password lines, the settings hash, and the password file.
/// @throws std::runtime_error If the file cannot be written.
void test_password_lines_and_hash()
{
    const AccountSettings accounts = sample_accounts();
    assert(alfs::runner::account_password_lines(accounts) ==
           "root:" + kHashA + "\nolduser:" + kHashB + "\n");
    assert(alfs::runner::account_settings_hash(AccountSettings{}).empty());
    const std::string hash = alfs::runner::account_settings_hash(accounts);
    assert(hash.size() == 64);
    AccountSettings changed = accounts;
    changed.users[1].groups.emplace_back("audio");
    assert(alfs::runner::account_settings_hash(changed) != hash);
    changed = accounts;
    changed.users[0].password_hash = kHashA;
    assert(alfs::runner::account_settings_hash(changed) != hash);

    const std::string script = alfs::runner::account_setup_script(accounts, "/root/.alfs-chpasswd");
    assert(script.find(kHashA) == std::string::npos && script.find(kHashB) == std::string::npos);
    assert(script.find("_alfs_sudoers 'olduser'") != std::string::npos);
    const std::string users_pass = alfs::runner::account_setup_script(
        accounts, "/root/.alfs-chpasswd", alfs::runner::AccountPass::Users);
    assert(users_pass.find("_alfs_sudoers 'olduser'") == std::string::npos);
    assert(users_pass.find("_alfs_drop_sudoers 'plain'") == std::string::npos);
    assert(users_pass.find("chpasswd -e") != std::string::npos);

    const TemporaryDirectory temp;
    const fs::path file = temp.path / "root" / ".alfs-chpasswd";
    alfs::runner::write_account_password_file(file, "root:x\n");
    alfs::runner::write_account_password_file(file, "root:y\n");
    assert(read_text(file) == "root:y\n");
    struct stat info{};
    assert(::stat(file.c_str(), &info) == 0 && (info.st_mode & 0777) == 0600);
}

/// @brief Runs the generated script with bash against stub account tools.
/// @throws std::runtime_error If a fixture cannot be written.
void test_script_with_stubs()
{
    const TemporaryDirectory temp;
    const fs::path bin = temp.path / "bin";
    const fs::path log = temp.path / "calls.log";
    const fs::path sudoers = temp.path / "sudoers.d";
    fs::create_directories(bin);
    fs::create_directories(sudoers);
    const std::string record = R"(printf '%s\n' "$(basename "$0") $*" >> ')" + log.string() + "'\n";
    write_executable(bin / "id", "[ \"$2\" = olduser ] && exit 0\nexit 1\n");
    write_executable(bin / "getent", "[ \"$2\" = wheel ]\n");
    for (const char *tool : {"useradd", "usermod", "chage"})
        write_executable(bin / tool, record);
    write_executable(bin / "chpasswd", record + "cat >> '" + log.string() + "'\n");
    write_executable(bin / "visudo", record + "grep -q 'ALL=(ALL:ALL)' \"$2\" || exit 1\nexit 0\n");
    // A rule alfs-next wrote for "plain" is removed; a hand-written one stays.
    write_text(sudoers / "plain", std::string(alfs::runner::kSudoersMarker) + "\nplain ALL\n");
    write_text(sudoers / "keep", "keep ALL=(ALL) ALL\n");
    const fs::path passwords = temp.path / "chpasswd.in";
    write_text(passwords, alfs::runner::account_password_lines(sample_accounts()));

    std::string script = alfs::runner::account_setup_script(sample_accounts(), passwords.string());
    const std::string dir_line = "_alfs_sudoers_dir='/etc/sudoers.d'";
    script.replace(script.find(dir_line), dir_line.size(),
                   "_alfs_sudoers_dir='" + sudoers.string() + "'");
    write_text(temp.path / "accounts.sh", script);
    const std::string command = "PATH='" + bin.string() + ":/usr/bin:/bin' bash '" +
                                (temp.path / "accounts.sh").string() + "' > '" +
                                (temp.path / "out.log").string() + "' 2>&1";
    // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
    const int rc = std::system(command.c_str());
    const std::string output = read_text(temp.path / "out.log");
    if (rc != 0)
        std::cerr << output;
    assert(rc == 0);
    const std::string calls = read_text(log);
    assert(calls.find("usermod -s /bin/bash -a -G wheel olduser") != std::string::npos);
    assert(calls.find("useradd -m -s /bin/sh newbie") != std::string::npos);
    assert(calls.find("useradd -m -s /bin/bash plain") != std::string::npos);
    assert(calls.find("chpasswd -e\nroot:" + kHashA + "\nolduser:" + kHashB) != std::string::npos);
    assert(calls.find("chage -d 0 olduser") != std::string::npos);
    assert(calls.find("chage -d 0 newbie") == std::string::npos);
    assert(output.find("group nosuchgroup does not exist") != std::string::npos);
    assert(read_text(sudoers / "olduser").find("olduser ALL=(ALL:ALL) NOPASSWD: ALL") !=
           std::string::npos);
    assert(read_text(sudoers / "newbie").find("newbie ALL=(ALL:ALL) ALL") != std::string::npos);
    struct stat info{};
    assert(::stat((sudoers / "newbie").c_str(), &info) == 0 && (info.st_mode & 0777) == 0440);
    assert(!fs::exists(sudoers / "plain") && fs::exists(sudoers / "keep"));
    assert(!fs::exists(sudoers / ".alfs-newbie.tmp"));

    // A rule visudo rejects fails the step and is never moved into place.
    write_executable(bin / "visudo", "exit 1\n");
    fs::remove(sudoers / "newbie");
    // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
    assert(std::system(command.c_str()) != 0);
    assert(!fs::exists(sudoers / "newbie") && !fs::exists(sudoers / ".alfs-olduser.tmp"));
}

/// @brief Build options of the executor test: existing target, no export or tracking.
/// @param rootfs Target root.
/// @param logs Log directory.
/// @return Options with sample_accounts().
/// @throws None.
alfs::runner::BuildOptions accounts_options(const fs::path &rootfs, const fs::path &logs)
{
    alfs::runner::BuildOptions options;
    options.rootfs_dir = rootfs;
    options.sources_dir = rootfs / "sources";
    options.log_dir = logs;
    options.skip_setup = true;
    options.no_export = true;
    options.track_files = false;
    options.accounts = sample_accounts();
    return options;
}

/// @brief Runs the account step through the executor with a recording sandbox shim.
/// @details Checks the checkpoint hash, that `--resume` skips unchanged accounts
/// and applies changed ones, and that the password file is gone afterwards.
/// @throws std::runtime_error If the executor fails.
void test_executor_step()
{
    const TemporaryDirectory temp;
    const fs::path rootfs = temp.path / "rootfs";
    const fs::path logs = temp.path / "logs";
    const fs::path bin = temp.path / "bin";
    const fs::path calls = temp.path / "bwrap.log";
    fs::create_directories(rootfs / "sources");
    fs::create_directories(logs / "packages");
    fs::create_directories(bin);
    // Records each sandbox run and whether the password file was there with mode 0600.
    write_executable(bin / "bwrap",
                     "f='" + (rootfs / "root" / ".alfs-chpasswd").string() +
                         "'\nif [ -f \"$f\" ]; then stat -c 'run %a' \"$f\"; else echo 'run "
                         "none'; fi >> '" +
                         calls.string() + "'\nexit 0\n");
    setenv("ALFS_BWRAP", (bin / "bwrap").c_str(), 1); // NOLINT(concurrency-mt-unsafe)

    alfs::core::BuildPlan plan;
    plan.profile = "lfs";
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "true";
    alfs::runner::BuildOptions options = accounts_options(rootfs, logs);
    assert(alfs::runner::Executor(options).execute_plan(plan));
    assert(read_text(calls) == "run 600\n");
    assert(!fs::exists(rootfs / "root" / ".alfs-chpasswd"));
    const alfs::runner::BuildCheckpoint saved = alfs::runner::load_build_checkpoint(
        logs / "build-state.json", rootfs, rootfs / "sources", plan);
    assert(saved.accounts_hash == alfs::runner::account_settings_hash(options.accounts));

    options.resume = true;
    assert(alfs::runner::Executor(options).execute_plan(plan));
    assert(read_text(calls) == "run 600\n");

    options.accounts.root_password_hash.clear();
    options.accounts.users[0].password_hash.clear();
    assert(alfs::runner::Executor(options).execute_plan(plan));
    assert(read_text(calls) == "run 600\nrun none\n");

    options.dry_run = true;
    options.accounts.users.pop_back();
    assert(alfs::runner::Executor(options).execute_plan(plan));
    assert(read_text(calls) == "run 600\nrun none\n");

    // With an add-on package the users pass runs before it, the final pass after it.
    alfs::core::PackageNode package;
    package.node_id = "blfs:needs-user";
    package.name = "needs-user";
    package.book = alfs::core::BookSource::BLFS;
    package.context = alfs::core::ExecContext::ChrootRoot;
    package.steps.push_back({alfs::core::CommandRole::Build, {"usermod -a -G x olduser"}, false});
    plan.execution_order.push_back(package.node_id);
    plan.nodes.emplace(package.node_id, package);
    fs::remove(calls);
    fs::remove(logs / "build-state.json");
    options = accounts_options(rootfs, logs);
    assert(alfs::runner::Executor(options).execute_plan(plan));
    assert(read_text(calls) == "run 600\nrun none\nrun 600\n");
    options.resume = true;
    assert(alfs::runner::Executor(options).execute_plan(plan));
    assert(read_text(calls) == "run 600\nrun none\nrun 600\n");
    unsetenv("ALFS_BWRAP"); // NOLINT(concurrency-mt-unsafe)
}
/// @brief Checks the menu's FTXUI-free account editing helpers.
/// @throws None.
void test_user_settings()
{
    using namespace alfs::tui;
    const UserAccount account{.name = "pkr",
                              .groups = {"wheel", "audio"},
                              .password_hash = kHashA,
                              .sudo = SudoAccess::Password,
                              .expire_password = true};
    const UserEdit edit = user_edit_from(account);
    assert(edit.groups == "wheel, audio" && edit.sudo == "password" &&
           edit.expire_password == "yes");
    assert(user_account_from(edit) == account);
    UserEdit spaced = edit;
    spaced.groups = " wheel ,audio  ";
    assert(user_account_from(spaced).groups == account.groups);

    std::string error;
    const AccountSettings settings = edited_account_settings(kHashB, {edit}, error);
    assert(error.empty() && settings.root_password_hash == kHashB && settings.users.size() == 1);
    (void)edited_account_settings("", {edit, edit}, error);
    assert(error.find("twice") != std::string::npos);
    (void)edited_account_settings("plain", {}, error);
    assert(!error.empty());

    assert(unused_user_name({}) == "user");
    UserEdit taken;
    taken.name = "user";
    assert(unused_user_name({taken}) == "user2");
    assert(describe_password_hash(kHashA) == "set (SHA-512)");
    assert(describe_password_hash("").empty());
    assert(!account_name_validator()("root").empty());
    assert(account_name_validator()("pkr").empty());
    assert(!group_list_validator()("wheel, Bad").empty());
    assert(group_list_validator()("wheel, audio").empty());
    assert(!login_shell_validator()("bash").empty());
}
} // namespace

int main()
{
    test_config_parsing();
    test_validators();
    test_hash_password();
    test_username_default();
    test_plan_hash();
    test_missing_root_password();
    test_password_lines_and_hash();
    test_script_with_stubs();
    test_executor_step();
    test_user_settings();
    std::cout << "Account tests passed\n";
    return 0;
}
