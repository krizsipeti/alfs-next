#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/InstalledDatabase.hpp"
#include "alfs/runner/PackageRegistration.hpp"
#include "alfs/runner/PackageUpgrades.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"
#include "test_chroot_environment.hpp"

#ifndef ALFS_BUILDER_PATH
#define ALFS_BUILDER_PATH "alfs-builder"
#endif

#ifndef ALFS_SOURCE_DIR
#define ALFS_SOURCE_DIR "."
#endif

namespace
{
namespace fs = std::filesystem;

using alfs::test::require;

/// @brief Owns an isolated temporary directory for installed-database tests.
struct TemporaryDirectory
{
    fs::path path;

    /// @brief Creates a unique test directory beneath the system temporary root.
    ///
    /// @throws std::filesystem::filesystem_error If creation fails.
    TemporaryDirectory()
    {
        path = alfs::test::make_temp_dir("alfs-next-installed-db");
        fs::create_directories(path);
    }

    /// @brief Removes all test files without throwing during cleanup.
    ///
    /// @throws None.
    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    TemporaryDirectory(TemporaryDirectory &&) = delete;
    TemporaryDirectory &operator=(TemporaryDirectory &&) = delete;
    ~TemporaryDirectory()
    {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

/// @brief Captures stdout, stderr, and exit status from an external command.
struct CommandResult
{
    int exit_code = -1;
    std::string output;
};

/// @brief Runs a command with execvp while collecting its combined output.
///
/// @param arguments Program name followed by its argument vector.
/// @return Child exit code and combined stdout/stderr text.
/// @throws std::runtime_error If pipe, fork, or waitpid fails.
CommandResult run_command(const std::vector<std::string> &arguments)
{
    std::array<int, 2> output_pipe{-1, -1};
    if (pipe(output_pipe.data()) != 0)
        throw std::runtime_error("Unable to create the command output pipe.");

    const pid_t child = fork();
    if (child < 0)
    {
        close(output_pipe[0]);
        close(output_pipe[1]);
        throw std::runtime_error("Unable to start the command process.");
    }
    if (child == 0)
    {
        (void)dup2(output_pipe[1], STDOUT_FILENO);
        (void)dup2(output_pipe[1], STDERR_FILENO);
        close(output_pipe[0]);
        close(output_pipe[1]);
        std::vector<char *> argv;
        argv.reserve(arguments.size() + 1);
        for (const std::string &argument : arguments)
            argv.push_back(const_cast<char *>(argument.c_str()));
        argv.push_back(nullptr);
        execvp(argv.front(), argv.data());
        _exit(127);
    }

    close(output_pipe[1]);
    CommandResult result;
    std::array<char, 4096> buffer{};
    while (true)
    {
        const ssize_t count = read(output_pipe[0], buffer.data(), buffer.size());
        if (count == 0)
            break;
        if (count < 0)
        {
            close(output_pipe[0]);
            throw std::runtime_error("Unable to read command output.");
        }
        result.output.append(buffer.data(), static_cast<std::size_t>(count));
    }
    close(output_pipe[0]);

    int status = 0;
    if (waitpid(child, &status, 0) != child)
        throw std::runtime_error("Unable to wait for the command process.");
    result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
    return result;
}

/// @brief Writes fixture text to disk and creates its parent directory.
///
/// @param path Destination file.
/// @param contents Text to write.
/// @return None.
/// @throws std::runtime_error If the file cannot be created or written.
void write_file(const fs::path &path, const std::string &contents)
{
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
        throw std::runtime_error("Unable to create test fixture: " + path.string());
    output << contents;
    if (!output)
        throw std::runtime_error("Unable to write test fixture: " + path.string());
}

/// @brief Verifies installed-database defaults, JSON round-trip, and version inference.
///
/// @param test_root Temporary directory reserved for database files.
/// @return None.
/// @throws std::runtime_error If a database operation fails.
void test_database_round_trip_and_version_inference(const fs::path &test_root)
{
    using namespace alfs::runner;
    const fs::path rootfs = test_root / "database-round-trip" / "rootfs";
    const InstalledDatabase empty = load_installed_database(rootfs);
    require(empty.schema_version == 1 && empty.packages.empty(),
            "A missing database should load as an empty schema-v1 database.");

    InstalledDatabase database;
    database.distro_name = "database-test";
    database.profile = "blfs-lfs";
    database.target_arch = "x86_64";
    database.init_system = "systemd";
    InstalledPackageRecord package;
    package.node_id = "blfs:demo";
    package.name = "Demo Package";
    package.version = "1.2.3";
    package.book = "blfs";
    package.node_hash = "abc123";
    package.installed_at = "2026-12-09T20:30:00Z";
    package.explicit_install = true;
    database.packages.emplace(package.node_id, package);
    save_installed_database(rootfs, database);

    require(fs::is_regular_file(installed_db_path(rootfs)),
            "Saving should create the database under the target rootfs.");
    const InstalledDatabase loaded = load_installed_database(rootfs);
    require(loaded.schema_version == 1 && loaded.distro_name == database.distro_name &&
                loaded.profile == database.profile && loaded.target_arch == database.target_arch &&
                loaded.init_system == database.init_system && loaded.packages.size() == 1,
            "Database metadata should survive JSON round-trip serialization.");
    const InstalledPackageRecord &loaded_package = loaded.packages.at("blfs:demo");
    require(
        loaded_package.name == package.name && loaded_package.version == package.version &&
            loaded_package.book == package.book && loaded_package.node_hash == package.node_hash &&
            loaded_package.installed_at == package.installed_at && loaded_package.explicit_install,
        "Package fields should survive JSON round-trip serialization.");

    alfs::core::PackageNode node;
    node.name = "Demo Application 4.5.6";
    require(infer_node_version(node) == "4.5.6",
            "An empty explicit version should fall back to a version in the name.");
    node.name = "Demo Application";
    node.artifacts.push_back({"", "demo-7.8.9.tar.xz", "", "", false});
    require(infer_node_version(node) == "7.8.9",
            "An empty name version should fall back to the primary archive filename.");
    node.version = "9.10.11";
    require(infer_node_version(node) == "9.10.11",
            "Explicit package version metadata should have highest priority.");
}

/// @brief Checks that successful executor nodes are recorded in the rootfs database.
///
/// @param test_root Temporary directory reserved for executor output.
/// @return None.
/// @throws std::runtime_error If the plan fails or its database record is incorrect.
void test_executor_records_completed_packages(const fs::path &test_root)
{
    alfs::core::BuildPlan plan;
    plan.distro_name = "executor-database-test";
    plan.profile = "lfs";
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";

    alfs::core::PackageNode package;
    package.node_id = "blfs:executor-demo";
    package.xml_id = "executor-demo";
    package.name = "Executor Demo 2.4.6";
    package.book = alfs::core::BookSource::BLFS;
    package.context = alfs::core::ExecContext::HostCrossUser;
    package.steps.push_back({alfs::core::CommandRole::Build,
                             {R"(printf 'executor-demo\n' > "$LFS/executor-demo-installed")"},
                             false});
    plan.execution_order.push_back(package.node_id);
    plan.nodes.emplace(package.node_id, package);

    alfs::runner::BuildOptions options;
    options.rootfs_dir = test_root / "executor-record" / "rootfs";
    options.sources_dir = options.rootfs_dir / "sources";
    options.log_dir = test_root / "executor-record" / "logs";
    options.output_file = test_root / "executor-record" / "rootfs.tar.zst";
    options.skip_setup = true;
    options.no_export = true;
    options.explicit_install_packages = {package.node_id};
    alfs::runner::Executor executor(options);
    require(executor.execute_plan(plan), "The executor should complete the test package plan.");

    const auto database = alfs::runner::load_installed_database(options.rootfs_dir);
    const auto record = database.packages.find(package.node_id);
    require(record != database.packages.end(),
            "Completed packages should be recorded in installed.json.");
    require(record->second.version == "2.4.6" && record->second.book == "blfs" &&
                record->second.node_hash == package.compute_node_hash() &&
                record->second.explicit_install,
            "Executor records should include inferred metadata and explicit status.");
    require(
        std::regex_match(record->second.installed_at,
                         std::regex(R"(^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z$)")),
        "Executor installation times should use ISO-8601 UTC format.");
}

/// @brief Checks that `--offline` refuses a real build's fetches and accepts a
///        complete local cache.
///
/// @details The plan runs the executor for real, not as a dry run: with a
/// missing artifact the run fails at the sources phase before any transfer
/// is attempted, and with the artifact prefetched into the local cache the
/// same plan finishes without the network.
///
/// @param test_root Temporary directory reserved for executor output.
/// @return None.
/// @throws std::runtime_error If a run or an assertion fails.
void test_offline_build_fetch_refusal(const fs::path &test_root)
{
    alfs::core::BuildPlan plan;
    plan.distro_name = "offline-sources-test";
    plan.profile = "lfs";
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";

    alfs::core::PackageNode package;
    package.node_id = "blfs:offline-demo";
    package.xml_id = "offline-demo";
    package.name = "Offline Demo 1.0.0";
    package.book = alfs::core::BookSource::BLFS;
    package.context = alfs::core::ExecContext::HostCrossUser;
    package.steps.push_back({alfs::core::CommandRole::Build,
                             {R"(printf 'offline-demo\n' > "$LFS/offline-demo-installed")"},
                             false});
    package.artifacts.push_back({.url = "https://offline.invalid/offline-demo-1.0.0.tar.xz",
                                 .filename = "offline-demo-1.0.0.tar.xz"});
    plan.execution_order.push_back(package.node_id);
    plan.nodes.emplace(package.node_id, package);

    // A missing artifact: the real run fails at the sources phase with the
    // offline refusal, before any fetch is attempted.
    const fs::path missing_root = test_root / "offline-missing";
    alfs::runner::BuildOptions missing_options;
    missing_options.rootfs_dir = missing_root / "rootfs";
    missing_options.sources_dir = missing_options.rootfs_dir / "sources";
    missing_options.source_cache_dir = missing_root / "cache";
    missing_options.log_dir = missing_root / "logs";
    missing_options.output_file = missing_root / "rootfs.tar.zst";
    missing_options.skip_setup = true;
    missing_options.no_export = true;
    missing_options.offline = true;
    missing_options.explicit_install_packages = {package.node_id};
    {
        alfs::runner::Executor executor(missing_options);
        require(!executor.execute_plan(plan),
                "A missing source must fail an offline build instead of downloading it.");
    }
    const fs::path package_log =
        alfs::runner::package_log_path(missing_options.log_dir, package.node_id);
    require(fs::is_regular_file(package_log),
            "The refused sources phase must write a package log.");
    std::ifstream log_input(package_log);
    const std::string log_text((std::istreambuf_iterator<char>(log_input)),
                               std::istreambuf_iterator<char>());
    require(log_text.find("--offline refuses this build") != std::string::npos &&
                log_text.find("offline-demo-1.0.0.tar.xz") != std::string::npos,
            "The package log must name the offline fetch refusal: " + log_text);
    require(log_text.find("[FETCH]") == std::string::npos &&
                log_text.find("No usable download") == std::string::npos,
            "The refusal must happen before any fetch is attempted: " + log_text);
    std::error_code sources_error;
    const bool sources_untouched =
        !fs::exists(missing_options.sources_dir) ||
        (fs::is_empty(missing_options.sources_dir, sources_error) && !sources_error);
    require(sources_untouched && !sources_error,
            "A refused fetch must leave no partial downloads behind.");

    // A complete local cache: the same plan finishes without a transfer.
    const fs::path cached_root = test_root / "offline-cached";
    fs::create_directories(cached_root / "cache");
    {
        // A real single-top-directory tarball: the executor extracts the
        // primary archive into a build tree before the steps run.
        alfs::runner::TarWriter writer(cached_root / "cache" / "offline-demo-1.0.0.tar.xz",
                                       alfs::runner::ArchiveCompression::Xz);
        writer.add_data("offline-demo-1.0.0/README", "offline demo payload\n");
        writer.close();
    }
    alfs::runner::BuildOptions cached_options;
    cached_options.rootfs_dir = cached_root / "rootfs";
    cached_options.sources_dir = cached_options.rootfs_dir / "sources";
    cached_options.source_cache_dir = cached_root / "cache";
    cached_options.log_dir = cached_root / "logs";
    cached_options.output_file = cached_root / "rootfs.tar.zst";
    cached_options.skip_setup = true;
    cached_options.no_export = true;
    cached_options.offline = true;
    cached_options.explicit_install_packages = {package.node_id};
    {
        alfs::runner::Executor executor(cached_options);
        require(executor.execute_plan(plan),
                "A complete local cache must let an offline build finish.");
    }
    const auto database = alfs::runner::load_installed_database(cached_options.rootfs_dir);
    require(database.packages.contains(package.node_id),
            "The offline build from a complete cache must record the package.");
}

/// @brief Checks installed/add CLI output and skips database-known dependencies.
///
/// @param test_root Temporary directory reserved for CLI fixtures and target rootfs.
/// @return None.
/// @throws std::runtime_error If CLI execution or package-state assertions fail.
/// @brief Writes the small LFS/BLFS book checkouts and the configuration the CLI tests use.
///
/// @param test_root Temporary directory receiving `books/` and `distro.toml`.
/// @return Path of the written configuration.
/// @throws std::runtime_error If a fixture file cannot be written.
fs::path write_cli_fixture(const fs::path &test_root)
{
    const fs::path lfs_book = test_root / "books" / "lfs";
    const fs::path mlfs_book = test_root / "books" / "mlfs";
    const fs::path blfs_book = test_root / "books" / "blfs";
    const fs::path glfs_book = test_root / "books" / "glfs";
    const fs::path slfs_book = test_root / "books" / "slfs";
    for (const fs::path &book : {lfs_book, mlfs_book, blfs_book, glfs_book, slfs_book})
        fs::create_directories(book);

    write_file(lfs_book / "index.xml", "<book xmlns:xi=\"http://www.w3.org/2001/XInclude\">"
                                       "<xi:include href=\"chapter06/base-system.xml\"/>"
                                       "</book>");
    write_file(lfs_book / "chapter06" / "base-system.xml",
               "<sect1 id=\"base-system\"><title>Base System</title>"
               "<sect2 role=\"package\"><title>Base System 1.0</title></sect2>"
               "<sect2 role=\"installation\"><screen><userinput>"
               "printf 'base\\n'"
               "</userinput></screen></sect2></sect1>");
    write_file(lfs_book / "chapter02" / "hostreqs.xml",
               "<page><screen role=\"nodump\"><userinput><literal><![CDATA["
               "#!/bin/bash\nver_check() { :; }\ntrue"
               "]]></literal></userinput></screen></page>");

    write_file(blfs_book / "index.xml", "<book xmlns:xi=\"http://www.w3.org/2001/XInclude\">"
                                        "<xi:include href=\"installed-dep.xml\"/>"
                                        "<xi:include href=\"missing-dep.xml\"/>"
                                        "<xi:include href=\"addon.xml\"/>"
                                        "</book>");
    write_file(blfs_book / "installed-dep.xml",
               "<sect1 id=\"installed-dep\"><title>Installed Dependency 1.0.0</title>"
               "<sect2 role=\"package\"><title>installed-dep-1.0.0</title></sect2>"
               "<sect2 role=\"installation\"><screen><userinput>"
               "printf 'installed-dep\\n' >> /install-log"
               "</userinput></screen></sect2></sect1>");
    write_file(blfs_book / "missing-dep.xml",
               "<sect1 id=\"missing-dep\"><title>Missing Dependency 2.0.0</title>"
               "<sect2 role=\"package\"><title>missing-dep-2.0.0</title></sect2>"
               "<sect2 role=\"installation\"><screen><userinput>"
               "printf 'missing-dep\\n' >> /install-log"
               "</userinput></screen></sect2></sect1>");
    // The build-Internet note makes blfs:addon a needs_network package, so the
    // CLI tests cover [NET] grants and `add --offline` refusals.
    write_file(blfs_book / "addon.xml", "<sect1 id=\"addon\"><title>Add-on 3.0.0</title>"
                                        "<sect2 role=\"package\"><title>addon-3.0.0</title>"
                                        "<note><para>An Internet connection is needed for "
                                        "building this package.</para></note>"
                                        "<para role=\"required\"><xref linkend=\"installed-dep\"/>"
                                        "<xref linkend=\"missing-dep\"/></para></sect2>"
                                        "<sect2 role=\"installation\"><screen><userinput>"
                                        "printf 'addon\\n' >> /install-log"
                                        "</userinput></screen></sect2></sect1>");

    const fs::path config_path = test_root / "distro.toml";
    std::ostringstream config_text;
    config_text << "[distro]\n"
                << "name = \"cli-install-test\"\n"
                << "profile = \"lfs\"\n"
                << "target_arch = \"x86_64\"\n"
                << "init_system = \"systemd\"\n"
                << "jobs = 1\n"
                << "[books]\n"
                << "lfs_dir = \"" << lfs_book.string() << "\"\n"
                << "mlfs_dir = \"" << mlfs_book.string() << "\"\n"
                << "blfs_dir = \"" << blfs_book.string() << "\"\n"
                << "glfs_dir = \"" << glfs_book.string() << "\"\n"
                << "slfs_dir = \"" << slfs_book.string() << "\"\n"
                << "[dependencies]\n"
                << "include_recommended = false\n"
                << "include_optional = false\n"
                << "mta = \"\"\n"
                << "[build]\n"
                << "track_files = false\n"
                << "package_format = \"none\"\n";
    write_file(config_path, config_text.str());
    return config_path;
}

/// @brief Runs `add`, `installed`, and `installed --upgradable` against a staged target.
///
/// @param test_root Temporary directory holding the fixture.
/// @param config_path Configuration written by `write_cli_fixture`.
/// @throws std::runtime_error If a command fails or reports the wrong packages.
void test_installed_and_add_cli(const fs::path &test_root, const fs::path &config_path)
{
    const fs::path rootfs = test_root / "target-rootfs";
    const fs::path logs = test_root / "target-logs";
    test_helpers::prepare_chroot_bash(rootfs);
    write_file(rootfs / "etc" / "passwd", "root:x:0:0:root:/root:/bin/bash\n");
    write_file(rootfs / "install-log", "installed-dep\n");

    alfs::runner::InstalledDatabase database;
    database.distro_name = "cli-install-test";
    database.profile = "lfs";
    database.target_arch = "x86_64";
    database.init_system = "systemd";
    alfs::runner::InstalledPackageRecord installed_dependency;
    installed_dependency.node_id = "blfs:installed-dep";
    installed_dependency.name = "Installed Dependency 1.0.0";
    installed_dependency.version = "1.0.0";
    installed_dependency.book = "blfs";
    installed_dependency.node_hash = "already-present";
    installed_dependency.installed_at = "2026-12-09T20:30:00Z";
    database.packages.emplace(installed_dependency.node_id, installed_dependency);
    alfs::runner::save_installed_database(rootfs, database);

    const std::vector<std::string> common_arguments = {"--config", config_path.string(), "--rootfs",
                                                       rootfs.string()};
    std::vector<std::string> add_arguments = {ALFS_BUILDER_PATH, "add", "blfs:addon"};
    add_arguments.insert(add_arguments.end(), common_arguments.begin(), common_arguments.end());
    add_arguments.insert(
        add_arguments.end(),
        {"--rules", (fs::path(ALFS_SOURCE_DIR) / "rules" / "cycle_breakers.toml").string(),
         "--opt-blacklist", (fs::path(ALFS_SOURCE_DIR) / "rules" / "opt_blacklist.toml").string(),
         "--logs", logs.string(), "--jobs", "1", "--no-track-files", "--no-export"});
    // blfs:addon needs the network while building; --offline refuses it up front.
    {
        std::vector<std::string> offline_arguments = add_arguments;
        offline_arguments.emplace_back("--offline");
        offline_arguments.emplace_back("--dry-run");
        const CommandResult offline = run_command(offline_arguments);
        require(offline.exit_code != 0 &&
                    offline.output.find("--offline refuses this plan") != std::string::npos &&
                    offline.output.find("blfs:addon") != std::string::npos,
                "add --offline should refuse a package that needs the network: " + offline.output);
    }

    const CommandResult add_result = run_command(add_arguments);
    require(add_result.exit_code == 0, "The add CLI should succeed: " + add_result.output);
    require(add_result.output.find("[ADD] blfs:missing-dep") != std::string::npos &&
                add_result.output.find("[ADD] blfs:addon") != std::string::npos,
            "Add should announce the missing dependency and requested package.");
    require(add_result.output.find("[ADD] blfs:installed-dep") == std::string::npos,
            "Add should omit a dependency already present in installed.json.");

    std::ifstream install_log_file(rootfs / "install-log");
    const std::string install_log((std::istreambuf_iterator<char>(install_log_file)),
                                  std::istreambuf_iterator<char>());
    require(install_log == "installed-dep\nmissing-dep\naddon\n",
            "Only missing dependencies and the add-on should execute.");

    const auto installed_after_add = alfs::runner::load_installed_database(rootfs);
    require(installed_after_add.packages.at("blfs:installed-dep").installed_at ==
                    installed_dependency.installed_at &&
                !installed_after_add.packages.at("blfs:installed-dep").explicit_install,
            "An installed dependency should retain its record without becoming explicit.");
    require(installed_after_add.packages.at("blfs:missing-dep").version == "2.0.0" &&
                !installed_after_add.packages.at("blfs:missing-dep").explicit_install &&
                installed_after_add.packages.at("blfs:addon").version == "3.0.0" &&
                installed_after_add.packages.at("blfs:addon").explicit_install,
            "New dependency and requested package records should retain versions and intent.");

    // --reinstall rebuilds only the named package, not its installed dependencies.
    const auto read_install_log = [&rootfs]
    {
        std::ifstream input(rootfs / "install-log");
        return std::string((std::istreambuf_iterator<char>(input)),
                           std::istreambuf_iterator<char>());
    };
    const auto run_add_with = [&](const std::vector<std::string> &extra)
    {
        std::vector<std::string> arguments = add_arguments;
        arguments.erase(arguments.begin() + 2); // the package named above
        arguments.insert(arguments.begin() + 2, extra.begin(), extra.end());
        return run_command(arguments);
    };
    const CommandResult reinstall = run_add_with({"blfs:addon", "--reinstall"});
    require(reinstall.exit_code == 0, "add --reinstall should succeed: " + reinstall.output);
    require(read_install_log() == "installed-dep\nmissing-dep\naddon\naddon\n",
            "--reinstall should rebuild only the named package: " + read_install_log());
    require(reinstall.output.find("[ADD] blfs:missing-dep") == std::string::npos,
            "--reinstall should leave the installed dependencies alone.");
    const CommandResult unnamed = run_add_with({"--reinstall"});
    require(unnamed.exit_code != 0 && unnamed.output.find("--reinstall-all") != std::string::npos,
            "--reinstall without a package should point to --reinstall-all: " + unnamed.output);
    // --reinstall-all rebuilds every installed add-on of the plan.
    const CommandResult reinstall_all = run_add_with({"blfs:addon", "--reinstall-all"});
    require(reinstall_all.exit_code == 0,
            "add --reinstall-all should succeed: " + reinstall_all.output);
    require(read_install_log() ==
                "installed-dep\nmissing-dep\naddon\naddon\ninstalled-dep\nmissing-dep\naddon\n",
            "--reinstall-all should rebuild every add-on of the plan: " + read_install_log());
    const CommandResult both = run_add_with({"blfs:addon", "--reinstall", "--reinstall-all"});
    require(both.exit_code != 0, "--reinstall and --reinstall-all exclude each other.");

    const CommandResult installed_json =
        run_command({ALFS_BUILDER_PATH, "installed", "--rootfs", rootfs.string(), "--json"});
    require(installed_json.exit_code == 0 &&
                installed_json.output.find("blfs:addon") != std::string::npos &&
                installed_json.output.find("blfs:missing-dep") != std::string::npos,
            "The installed --json CLI should list newly recorded packages.");
    const CommandResult explicit_table = run_command(
        {ALFS_BUILDER_PATH, "installed", "--rootfs", rootfs.string(), "--explicit-only"});
    require(explicit_table.exit_code == 0 &&
                explicit_table.output.find("blfs:addon") != std::string::npos &&
                explicit_table.output.find("blfs:missing-dep") == std::string::npos,
            "The installed --explicit-only table should filter dependencies.");

    auto outdated = alfs::runner::load_installed_database(rootfs);
    outdated.packages.at("blfs:addon").version = "2.9";
    alfs::runner::save_installed_database(rootfs, outdated);
    std::vector<std::string> upgradable_arguments = {ALFS_BUILDER_PATH, "installed", "--upgradable",
                                                     "--json"};
    upgradable_arguments.insert(upgradable_arguments.end(), common_arguments.begin(),
                                common_arguments.end());
    const CommandResult upgradable = run_command(upgradable_arguments);
    require(upgradable.exit_code == 0,
            "installed --upgradable should succeed: " + upgradable.output);
    const auto upgrades = nlohmann::json::parse(upgradable.output);
    require(upgrades.size() == 1 && upgrades[0]["node_id"] == "blfs:addon" &&
                upgrades[0]["installed_version"] == "2.9" && upgrades[0]["book_version"] == "3.0.0",
            "installed --upgradable should list only the package the book has a newer version of.");
}

/// @brief Records the packages of a hand-built target with `add --register`.
///
/// @param test_root Temporary directory holding the fixture.
/// @param config_path Configuration written by `write_cli_fixture`.
/// @throws std::runtime_error If the wrong packages or versions are recorded.
void test_register_cli(const fs::path &test_root, const fs::path &config_path)
{
    const fs::path rootfs = test_root / "hand-built-rootfs";
    write_file(rootfs / "etc" / "passwd", "root:x:0:0:root:/root:/bin/bash\n");
    const std::vector<std::string> common = {
        ALFS_BUILDER_PATH,
        "add",
        "--register",
        "--config",
        config_path.string(),
        "--rootfs",
        rootfs.string(),
        "--rules",
        (fs::path(ALFS_SOURCE_DIR) / "rules" / "cycle_breakers.toml").string()};
    const auto run_add = [&](const std::vector<std::string> &extra)
    {
        std::vector<std::string> arguments = common;
        arguments.insert(arguments.end(), extra.begin(), extra.end());
        return run_command(arguments);
    };

    const CommandResult dry_run = run_add({"blfs:addon", "--dry-run"});
    require(dry_run.exit_code == 0 &&
                dry_run.output.find("[REGISTER] blfs:missing-dep 2.0.0") != std::string::npos &&
                !fs::exists(alfs::runner::installed_db_path(rootfs)),
            "A register dry run should list the packages without recording them: " +
                dry_run.output);

    const CommandResult registered = run_add({"blfs:addon", "--yes"});
    require(registered.exit_code == 0, "add --register should succeed: " + registered.output);
    auto database = alfs::runner::load_installed_database(rootfs);
    require(database.packages.size() == 3 && database.packages.at("blfs:addon").explicit_install &&
                !database.packages.at("blfs:installed-dep").explicit_install &&
                database.packages.at("blfs:missing-dep").version == "2.0.0" &&
                database.packages.at("blfs:addon").dependencies_recorded,
            "add --register should record the package and its dependencies.");

    const CommandResult base = run_add({"--base", "--no-deps", "--yes"});
    database = alfs::runner::load_installed_database(rootfs);
    require(base.exit_code == 0 && database.packages.contains("lfs:base-system") &&
                database.packages.size() == 4 && database.profile == "lfs",
            "add --register --base should record only the base system: " + base.output);
    require(run_command({ALFS_BUILDER_PATH, "add", "--config", config_path.string(), "--rootfs",
                         rootfs.string()})
                    .exit_code != 0,
            "add without package IDs should fail outside --register --base.");
}

/// @brief Finds versions in versioned documentation directories of the target.
///
/// @param test_root Temporary directory for the fake target.
/// @throws std::runtime_error If the wrong version is found.
void test_documented_version(const fs::path &test_root)
{
    const fs::path rootfs = test_root / "doc-rootfs";
    for (const char *directory : {"foo-1.2", "foo-1.10", "foobar-9.0", "foo-doc"})
        fs::create_directories(rootfs / "usr" / "share" / "doc" / directory);
    alfs::core::PackageNode node;
    node.node_id = "blfs:foo";
    node.version = "1.0";
    alfs::core::SourceArtifact archive;
    archive.filename = "foo-1.0.tar.xz";
    node.artifacts.push_back(archive);
    const auto documented = alfs::runner::find_documented_version(rootfs, node);
    require(documented && documented->version == "1.10" &&
                documented->directory.filename() == "foo-1.10",
            "The newest foo-<version> documentation directory should give the version.");
    const auto entries =
        alfs::runner::plan_package_registration(rootfs,
                                                [&]
                                                {
                                                    alfs::core::BuildPlan plan;
                                                    plan.nodes.emplace(node.node_id, node);
                                                    return plan;
                                                }(),
                                                {"blfs:foo"}, {"blfs:foo"});
    require(entries.size() == 1 && entries[0].version == "1.10" && entries[0].explicit_install,
            "Registration should prefer the documented version and mark named packages.");
    node.artifacts.front().filename = "bar-2.0.tar.xz";
    require(!alfs::runner::find_documented_version(rootfs, node),
            "A package without a documentation directory should have no documented version.");
}

/// @brief Checks version ordering and the upgradable-package selection.
///
/// @throws std::runtime_error If a comparison or the selected upgrades are wrong.
void test_package_upgrades()
{
    using alfs::runner::compare_package_versions;
    require(compare_package_versions("1.2.10", "1.2.9") > 0 &&
                compare_package_versions("1.2", "1.2.0.1") < 0 &&
                compare_package_versions("1.2", "1.2.0") == 0,
            "Numeric components should compare numerically.");
    require(compare_package_versions("1.0rc1", "1.0") < 0 &&
                compare_package_versions("1.2.3a", "1.2.3") > 0 &&
                compare_package_versions("1.2.3a", "1.2.4") < 0,
            "Pre-release words sort before the release, other letters after it.");
    require(compare_package_versions("2.40", "2.040") == 0 &&
                compare_package_versions("6.5-20240", "6.5") > 0,
            "Leading zeros and separators should not change the order.");

    alfs::runner::InstalledDatabase database;
    const auto record = [&](const std::string &node_id, const std::string &version)
    {
        alfs::runner::InstalledPackageRecord package;
        package.node_id = node_id;
        package.version = version;
        database.packages.emplace(node_id, package);
    };
    record("blfs:old", "1.0");
    record("blfs:same", "2.0");
    record("blfs:gone", "1.0");
    record("blfs:unknown", "");
    record("blfs:other", "1.0");
    std::vector<alfs::core::PackageNode> nodes(4);
    for (std::size_t index = 0;
         const auto &[id, version] :
         std::vector<std::pair<std::string, std::string>>{{"blfs:old", "1.1"},
                                                          {"blfs:same", "2.0"},
                                                          {"blfs:unknown", "3.0"},
                                                          {"blfs:other", "1.5"}})
    {
        nodes[index].node_id = id;
        nodes[index].name = id.substr(5);
        nodes[index].version = version;
        ++index;
    }
    const auto all = alfs::runner::find_package_upgrades(database, nodes);
    require(all.size() == 2 && all[0].node_id == "blfs:old" && all[0].book_version == "1.1" &&
                all[1].node_id == "blfs:other",
            "Only packages with a known, newer book version should be upgradable.");
    const auto limited = alfs::runner::find_package_upgrades(database, nodes, {"blfs:other"});
    require(limited.size() == 1 && limited[0].node_id == "blfs:other",
            "A limit should restrict the compared packages.");
}
} // namespace

/// @brief Runs installed-database serialization, executor, and CLI integration tests.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws std::runtime_error If any database, executor, or CLI assertion fails.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const TemporaryDirectory temporary;
    cases.run("database_round_trip_and_version_inference",
              [&] { test_database_round_trip_and_version_inference(temporary.path); });
    cases.run("executor_records_completed_packages",
              [&] { test_executor_records_completed_packages(temporary.path); });
    cases.run("offline_build_fetch_refusal",
              [&] { test_offline_build_fetch_refusal(temporary.path); });
    const fs::path config_path = write_cli_fixture(temporary.path);
    cases.run("installed_and_add_cli",
              [&] { test_installed_and_add_cli(temporary.path, config_path); });
    cases.run("register_cli", [&] { test_register_cli(temporary.path, config_path); });
    cases.run("documented_version", [&] { test_documented_version(temporary.path); });
    cases.run("package_upgrades", test_package_upgrades);
    return cases.finish();
}
