#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/BuildTreeKeeper.hpp"
#include "alfs/runner/BuildTreePlacement.hpp"
#include "alfs/runner/DownloadContent.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/PackageManifest.hpp"
#include "alfs/runner/SourceFiles.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"
#include "test_chroot_environment.hpp"

namespace
{
namespace fs = std::filesystem;

using alfs::test::require;

/// @brief One response of a ScriptedHttpServer.
struct ScriptedResponse
{
    /// @brief Status code and reason, such as "302 Found".
    std::string status = "200 OK";
    /// @brief Extra header lines, each ending in CRLF.
    std::string headers;
    std::string body;
};

/// @brief Answers loopback HTTP requests with a fixed list of responses, in order.
class ScriptedHttpServer
{
public:
    /// @brief Opens an ephemeral loopback port and starts serving the responses.
    ///
    /// @param responses One response per expected request, in request order.
    /// @throws std::runtime_error If the listener cannot be created or bound.
    explicit ScriptedHttpServer(std::vector<ScriptedResponse> responses)
        : listener_(socket(AF_INET, SOCK_STREAM, 0))
        , responses_(std::move(responses))
    {

        if (listener_ < 0)
        {
            throw std::runtime_error("Unable to create the test HTTP listener.");
        }

        try
        {
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            address.sin_port = 0;
            if (bind(listener_, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) < 0)
            {
                throw std::runtime_error("Unable to bind the test HTTP listener.");
            }
            if (listen(listener_, 2) < 0)
            {
                throw std::runtime_error("Unable to listen on the test HTTP port.");
            }

            socklen_t address_length = sizeof(address);
            if (getsockname(listener_, reinterpret_cast<sockaddr *>(&address), &address_length) < 0)
            {
                throw std::runtime_error("Unable to inspect the test HTTP port.");
            }
            port_ = ntohs(address.sin_port);
            worker_ = std::thread([this] { serve(); });
        }
        catch (...)
        {
            close(listener_);
            listener_ = -1;
            throw;
        }
    }

    ScriptedHttpServer(const ScriptedHttpServer &) = delete;
    ScriptedHttpServer &operator=(const ScriptedHttpServer &) = delete;
    ScriptedHttpServer(ScriptedHttpServer &&) = delete;
    ScriptedHttpServer &operator=(ScriptedHttpServer &&) = delete;

    /// @brief Stops the listener and joins its worker thread.
    ///
    /// @throws None.
    ~ScriptedHttpServer()
    {
        if (worker_.joinable())
        {
            shutdown(listener_, SHUT_RDWR);
            worker_.join();
        }
        if (listener_ >= 0)
        {
            close(listener_);
        }
    }

    /// @brief Returns a loopback URL served by this test fixture.
    ///
    /// @param path Absolute URL path, such as "/source.tar.gz".
    /// @return HTTP URL for the fixture's ephemeral port.
    /// @throws None.
    [[nodiscard]] std::string url(std::string_view path) const
    {
        return "http://127.0.0.1:" + std::to_string(port_) + std::string(path);
    }

    /// @brief Returns the request paths observed by the server.
    ///
    /// @return Paths in request order; valid to inspect after joining the worker.
    /// @throws None.
    [[nodiscard]] const std::vector<std::string> &paths() const { return paths_; }

    /// @brief Returns the User-Agent headers observed by the server.
    ///
    /// @return Headers in request order; valid to inspect after joining the worker.
    /// @throws None.
    [[nodiscard]] const std::vector<std::string> &user_agents() const { return user_agents_; }

    /// @brief Waits for every scripted request and rethrows any server-side failure.
    ///
    /// @throws std::runtime_error If an expected request or response fails.
    void join_and_rethrow()
    {
        if (worker_.joinable())
        {
            worker_.join();
        }
        if (server_error_)
        {
            std::rethrow_exception(server_error_);
        }
    }

private:
    /// @brief Answers one request per scripted response.
    ///
    /// @return None.
    /// @throws std::runtime_error If request handling or response transmission fails.
    void serve()
    {
        try
        {
            for (const ScriptedResponse &response : responses_)
            {
                pollfd listener_poll{.fd = listener_, .events = POLLIN, .revents = 0};
                const int ready = poll(&listener_poll, 1, 10000);
                if (ready <= 0 || (listener_poll.revents & POLLIN) == 0)
                {
                    throw std::runtime_error("Timed out waiting for a test HTTP request.");
                }

                const int client = accept(listener_, nullptr, nullptr);
                if (client < 0)
                {
                    throw std::runtime_error("Unable to accept a test HTTP request.");
                }
                try
                {
                    std::string request;
                    std::array<char, 4096> buffer{};
                    while (request.find("\r\n\r\n") == std::string::npos)
                    {
                        if (request.size() >= 16384)
                        {
                            throw std::runtime_error("Test HTTP request headers are too large.");
                        }
                        const ssize_t received = recv(client, buffer.data(), buffer.size(), 0);
                        if (received <= 0)
                        {
                            throw std::runtime_error("Unable to read a test HTTP request.");
                        }
                        request.append(buffer.data(), static_cast<std::size_t>(received));
                    }

                    const std::size_t path_start = request.find(' ') + 1;
                    paths_.push_back(
                        request.substr(path_start, request.find(' ', path_start) - path_start));
                    constexpr std::string_view kUserAgentHeader = "User-Agent: ";
                    const std::size_t user_agent_start = request.find(kUserAgentHeader);
                    if (user_agent_start == std::string::npos)
                    {
                        throw std::runtime_error("Test HTTP request omitted its User-Agent.");
                    }
                    const std::size_t value_start = user_agent_start + kUserAgentHeader.size();
                    const std::size_t value_end = request.find("\r\n", value_start);
                    user_agents_.push_back(request.substr(value_start, value_end - value_start));

                    const std::string_view body = response.body;
                    const std::string headers =
                        "HTTP/1.1 " + response.status + "\r\n" + response.headers +
                        "Content-Type: application/octet-stream\r\n"
                        "Content-Length: " +
                        std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
                    const auto send_all = [client](std::string_view data)
                    {
                        std::size_t sent = 0;
                        while (sent < data.size())
                        {
                            const ssize_t count =
                                send(client, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
                            if (count <= 0)
                            {
                                throw std::runtime_error("Unable to send a test HTTP response.");
                            }
                            sent += static_cast<std::size_t>(count);
                        }
                    };
                    send_all(headers);
                    send_all(body);
                }
                catch (...)
                {
                    close(client);
                    throw;
                }
                close(client);
            }
        }
        catch (...)
        {
            server_error_ = std::current_exception();
        }
    }

    int listener_ = -1;
    std::uint16_t port_ = 0;
    std::vector<ScriptedResponse> responses_;
    std::thread worker_;
    std::vector<std::string> user_agents_;
    std::vector<std::string> paths_;
    std::exception_ptr server_error_;
};

/// @brief Creates a test source archive with an optional executable configure script.
///
/// @param sources Directory receiving the archive.
/// @param directory_name Top-level source directory stored in the archive.
/// @param archive_name Archive filename created under sources.
/// @param compression_flag Tar creation mode such as -czf or -cJf.
/// @param configure_script Optional configure script content stored in the source tree.
/// @return None.
/// @throws std::runtime_error If tar cannot be started or the archive cannot be created.
void create_source_archive(const fs::path &sources, const std::string &directory_name,
                           const std::string &archive_name, const std::string &compression_flag,
                           std::string_view configure_script = {})
{
    const fs::path source_dir = sources / directory_name;
    fs::create_directories(source_dir);
    {
        std::ofstream source(source_dir / "README");
        source << "source archive test\n";
    }
    if (!configure_script.empty())
    {
        std::ofstream configure(source_dir / "configure");
        configure << configure_script;
        configure.close();
        if (!configure)
            throw std::runtime_error("Unable to create the test configure script.");
        fs::permissions(source_dir / "configure",
                        fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                            fs::perms::others_read | fs::perms::others_exec);
    }

    const fs::path archive_path = sources / archive_name;
    const pid_t pid = fork();
    if (pid < 0)
        throw std::runtime_error("Unable to start tar for test archive.");
    if (pid == 0)
    {
        const std::vector<std::string> arguments = {"tar", compression_flag, archive_path.string(),
                                                    "-C",  sources.string(), directory_name};
        std::vector<char *> argv;
        argv.reserve(arguments.size() + 1);
        for (const std::string &argument : arguments)
            argv.push_back(const_cast<char *>(argument.c_str()));
        argv.push_back(nullptr);
        execvp(argv.front(), argv.data());
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error("Unable to create test source archive.");
    fs::remove_all(source_dir);
}

void create_mock_make(const fs::path &rootfs)
{
    const fs::path make_path = rootfs / "usr" / "bin" / "make";
    fs::create_directories(make_path.parent_path());
    std::ofstream make(make_path);
    make << "#!/bin/bash\n"
         << "case \"$1\" in\n"
         << "  mrproper)\n"
         << "    if [[ -f /etc/hostname && -f /etc/locale.conf && "
            "-f /etc/vconsole.conf && -f /etc/fstab ]]; then\n"
         << "      printf 'mrproper:system-config-ready\\n' >> /kernel-events\n"
         << "    else\n"
         << "      printf 'mrproper:system-config-missing\\n' >> /kernel-events\n"
         << "      exit 20\n"
         << "    fi\n"
         << "    ;;\n"
         << "  olddefconfig)\n"
         << "    [[ -f .config ]] || exit 21\n"
         << "    IFS= read -r config_line < .config\n"
         << "    printf 'olddefconfig:%s\\n' \"$config_line\" >> /kernel-events\n"
         << "    ;;\n"
         << "  defconfig)\n"
         << "    printf 'CONFIG_DEFAULT=y\\n' > .config\n"
         << "    printf 'defconfig\\n' >> /kernel-events\n"
         << "    ;;\n"
         << "  *) printf 'build:%s\\n' \"$*\" >> /kernel-events ;;\n"
         << "esac\n";
    make.close();
    if (!make)
        throw std::runtime_error("Unable to create the mock make executable.");
    fs::permissions(make_path, fs::perms::owner_all | fs::perms::group_read |
                                   fs::perms::group_exec | fs::perms::others_read |
                                   fs::perms::others_exec);
}

alfs::core::BuildPlan make_plan(const alfs::core::PackageNode &node)
{
    alfs::core::BuildPlan plan;
    plan.profile = "lfs";
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    plan.execution_order.push_back(node.node_id);
    plan.nodes.emplace(node.node_id, node);
    return plan;
}

/// @brief Executes a plan using isolated paths and an optional persistent source cache.
///
/// @param temp_root Directory reserved for the build's rootfs and logs.
/// @param plan Build plan to execute.
/// @param resume Whether to resume from a prior checkpoint.
/// @param cache_dir Optional persistent cache for downloaded artifacts.
/// @return True when the build plan succeeds.
/// @throws std::runtime_error If the executor encounters an invalid plan or artifact.
bool run_plan(const fs::path &temp_root, const alfs::core::BuildPlan &plan, bool resume = false,
              const fs::path &cache_dir = {})
{
    const fs::path rootfs = temp_root / "rootfs";
    fs::create_directories(rootfs / "sources");
    alfs::runner::BuildOptions options;
    options.allow_file_urls = true; // local fixtures
    options.rootfs_dir = rootfs;
    options.sources_dir = rootfs / "sources";
    options.log_dir = temp_root / "logs";
    options.output_file = temp_root / "rootfs.tar.zst";
    options.resume = resume;
    options.cache_dir = cache_dir;
    alfs::runner::Executor executor(options);
    return executor.execute_plan(plan);
}

bool run_plan(const fs::path &temp_root, const alfs::core::PackageNode &node)
{
    return run_plan(temp_root, make_plan(node));
}

/// @brief Executes a plan using caller-supplied sandbox and optimization options.
///
/// @param temp_root Directory reserved for the build's rootfs and logs.
/// @param plan Build plan to execute.
/// @param options Options whose test-specific values are retained.
/// @return True when the build plan succeeds.
/// @throws std::runtime_error If the executor encounters an invalid plan or filesystem error.
bool run_plan_with_options(const fs::path &temp_root, const alfs::core::BuildPlan &plan,
                           alfs::runner::BuildOptions options)
{
    const fs::path rootfs = temp_root / "rootfs";
    fs::create_directories(rootfs / "sources");
    options.rootfs_dir = rootfs;
    options.sources_dir = rootfs / "sources";
    options.log_dir = temp_root / "logs";
    options.output_file = temp_root / "rootfs.tar.zst";
    alfs::runner::Executor executor(options);
    return executor.execute_plan(plan);
}

alfs::core::PackageNode make_host_package(const std::string &id)
{
    alfs::core::PackageNode node;
    node.node_id = id;
    node.name = id;
    node.context = alfs::core::ExecContext::HostCrossUser;
    return node;
}

/// @brief Checks dry-run stripping output and successful chroot handling without strip.
///
/// @param test_root Temporary directory reserved for the stripping checks.
/// @return None.
/// @throws std::runtime_error If dry-run output or clean chroot completion is incorrect.
void test_optional_debug_symbol_stripping(const fs::path &test_root)
{
    alfs::core::BuildPlan plan;
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";

    const fs::path dry_run_directory = test_root / "strip-dry-run";
    alfs::runner::BuildOptions dry_run_options;
    dry_run_options.allow_file_urls = true; // local fixtures
    dry_run_options.rootfs_dir = dry_run_directory / "rootfs";
    dry_run_options.sources_dir = dry_run_options.rootfs_dir / "sources";
    dry_run_options.log_dir = dry_run_directory / "logs";
    dry_run_options.output_file = dry_run_directory / "rootfs.tar.zst";
    dry_run_options.strip_binaries = true;
    dry_run_options.dry_run = true;

    const std::ostringstream dry_run_output;
    std::streambuf *original_output = std::cout.rdbuf(dry_run_output.rdbuf());
    bool dry_run_succeeded = false;
    try
    {
        alfs::runner::Executor executor(dry_run_options);
        dry_run_succeeded = executor.execute_plan(plan);
    }
    catch (...)
    {
        std::cout.rdbuf(original_output);
        throw;
    }
    std::cout.rdbuf(original_output);
    require(dry_run_succeeded, "Strip dry-run should complete successfully");
    require(dry_run_output.str().find("[DRY-RUN STRIP] Stripping debug symbols in ChrootRoot\n") !=
                std::string::npos,
            "Strip dry-run should announce the planned ChrootRoot operation");
    require(!fs::exists(dry_run_options.output_file),
            "Strip dry-run must not export a rootfs archive");

    const fs::path chroot_directory = test_root / "strip-unavailable";
    alfs::runner::BuildOptions chroot_options;
    chroot_options.allow_file_urls = true; // local fixtures
    chroot_options.rootfs_dir = chroot_directory / "rootfs";
    chroot_options.sources_dir = chroot_options.rootfs_dir / "sources";
    chroot_options.log_dir = chroot_directory / "logs";
    chroot_options.output_file = chroot_directory / "rootfs.tar.zst";
    chroot_options.strip_binaries = true;
    test_helpers::prepare_chroot_bash(chroot_options.rootfs_dir);
    require(!fs::exists(chroot_options.rootfs_dir / "usr" / "bin" / "strip"),
            "The fixture should exercise the missing-strip warning path");

    const std::ostringstream chroot_output;
    original_output = std::cout.rdbuf(chroot_output.rdbuf());
    bool chroot_succeeded = false;
    try
    {
        alfs::runner::Executor executor(chroot_options);
        chroot_succeeded = executor.execute_plan(plan);
    }
    catch (...)
    {
        std::cout.rdbuf(original_output);
        throw;
    }
    std::cout.rdbuf(original_output);
    require(chroot_succeeded, "A missing chroot strip command should not fail the build");
    require(chroot_output.str().find(
                "[STRIP] Stripping debug symbols from libraries and binaries...\n") !=
                std::string::npos,
            "The non-dry-run build should invoke the final strip phase");
    require(fs::is_regular_file(chroot_options.output_file),
            "Build should export its rootfs after strip is unavailable");
}

/// @brief Checks the strip pass on linker scripts and the manifest digests it changes.
///
/// @details A fake `strip` rewrites fixture files and, like binutils, fails
/// on a GNU ld script such as glibc's libm.a. The build must not fail on the
/// script, the C runtime keeps its symbols, and the package manifest must
/// record the stripped digests so uninstall still removes the files.
///
/// @param test_root Temporary directory reserved for the strip checks.
/// @throws std::runtime_error If any check fails.
void test_strip_skips_linker_scripts_and_refreshes_manifests(const fs::path &test_root)
{
    alfs::core::BuildPlan plan;
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";

    const fs::path directory = test_root / "strip-manifests";
    alfs::runner::BuildOptions options;
    options.allow_file_urls = true; // local fixtures
    options.rootfs_dir = directory / "rootfs";
    options.sources_dir = options.rootfs_dir / "sources";
    options.log_dir = directory / "logs";
    options.output_file = directory / "rootfs.tar.zst";
    options.strip_binaries = true;
    const fs::path &rootfs = options.rootfs_dir;
    test_helpers::prepare_chroot_bash(rootfs);
    for (const char *program : {"cp", "mv", "rm", "find"})
        test_helpers::copy_host_program(rootfs, program);

    const auto write_file = [&](const std::string &path, const std::string &text,
                                fs::perms perms = fs::perms::owner_read | fs::perms::owner_write)
    {
        const fs::path host_path = rootfs / fs::path(path).relative_path();
        fs::create_directories(host_path.parent_path());
        std::ofstream(host_path, std::ios::binary | std::ios::trunc) << text;
        fs::permissions(host_path, perms);
    };
    const auto read_file = [&](const std::string &path)
    {
        std::ifstream input(rootfs / fs::path(path).relative_path(), std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    const fs::perms executable = fs::perms::owner_all | fs::perms::group_read |
                                 fs::perms::group_exec | fs::perms::others_read |
                                 fs::perms::others_exec;
    // Only FIXTURE files change, so the copied host tools keep working.
    write_file("/usr/bin/strip",
               "#!/bin/bash\n"
               "mode=\"$1\"; file=\"${@: -1}\"\n"
               "IFS= read -r first < \"$file\" || true\n"
               "case \"$first\" in\n"
               "  GROUP*|INPUT*|'/*'*) echo \"strip: $file: file format not recognized\" >&2;"
               " exit 1 ;;\n"
               "  FIXTURE*) printf 'stripped %s\\n' \"$mode\" > \"$file\" ;;\n"
               "esac\n",
               executable);
    const std::string linker_script =
        "/* GNU ld script */\nGROUP ( /usr/lib/libm-2.40.a /usr/lib/libmvec.a )\n";
    write_file("/usr/libx32/libm.a", linker_script);
    write_file("/usr/libx32/libfixture.a", "FIXTURE archive\n");
    write_file("/usr/libx32/libc.so.6", "FIXTURE libc\n", executable);
    write_file("/usr/libx32/libz.so.1", "FIXTURE libz\n", executable);
    write_file("/usr/bin/tool", "FIXTURE tool with debug info\n", executable);

    alfs::runner::PackageManifest manifest;
    manifest.node_id = "lfs:tool";
    manifest.node_hash = "hash";
    for (const std::string path : {"/usr/bin/tool", "/usr/libx32/libz.so.1", "/usr/libx32/libm.a"})
    {
        alfs::runner::TrackedFile entry;
        entry.path = path;
        entry.type = "file";
        entry.size = read_file(path).size();
        entry.mode = 0755;
        entry.sha256 = alfs::runner::compute_file_sha256(rootfs / fs::path(path).relative_path());
        manifest.files.push_back(entry);
    }
    const fs::path manifest_path = alfs::runner::package_manifest_path(rootfs, manifest.node_id);
    alfs::runner::save_package_manifest(manifest, manifest_path);

    const std::ostringstream output;
    std::streambuf *original_output = std::cout.rdbuf(output.rdbuf());
    bool succeeded = false;
    try
    {
        alfs::runner::Executor executor(options);
        succeeded = executor.execute_plan(plan);
    }
    catch (...)
    {
        std::cout.rdbuf(original_output);
        throw;
    }
    std::cout.rdbuf(original_output);
    require(succeeded, "A GNU ld script among the static libraries must not fail stripping");
    require(read_file("/usr/libx32/libm.a") == linker_script,
            "The ld script must be left untouched");
    require(read_file("/usr/libx32/libfixture.a") == "stripped --strip-debug\n",
            "Static archives keep their symbol tables");
    require(read_file("/usr/libx32/libc.so.6") == "stripped --strip-debug\n",
            "The C library keeps its symbols for debuggers");
    require(read_file("/usr/libx32/libz.so.1") == "stripped --strip-unneeded\n",
            "Ordinary shared libraries are fully stripped");
    require(read_file("/usr/bin/tool") == "stripped --strip-unneeded\n",
            "Executables are fully stripped");
    require(!fs::exists(rootfs / "var/lib/alfs/.alfs-stripped-files"),
            "The stripped-file list must be removed after use");

    const alfs::runner::PackageManifest refreshed =
        alfs::runner::load_package_manifest(manifest_path);
    for (const alfs::runner::TrackedFile &entry : refreshed.files)
    {
        const fs::path host_path = rootfs / fs::path(entry.path).relative_path();
        require(entry.sha256 == alfs::runner::compute_file_sha256(host_path),
                "Manifest digests must match the stripped files");
        require(entry.size == fs::file_size(host_path),
                "Manifest sizes must match the stripped files");
    }
    require(alfs::runner::uninstall_package_manifest(refreshed, rootfs) == 3,
            "Uninstall must remove the stripped files of the package");
    require(!fs::exists(rootfs / "usr/bin/tool"), "The stripped executable must be removed");
}

/// @brief Saves the Chapter 7 snapshot once and reuses it on resume.
///
/// @param test_root Temporary directory reserved for the snapshot test.
/// @return None.
/// @throws std::runtime_error If setup, package execution, checkpointing, or export fails.
void test_temp_system_snapshot_after_chroot_setup(const fs::path &test_root)
{
    const fs::path snapshot_directory = test_root / "temp-system-snapshot";
    alfs::core::BuildPlan plan;
    plan.host_requirements_book = "lfs";
    plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    plan.chroot_setup_commands = {"printf 'chapter7-ready\\n' > /chapter7-ready"};

    alfs::core::PackageNode package;
    package.node_id = "test:after-chapter-7";
    package.name = package.node_id;
    package.context = alfs::core::ExecContext::ChrootRoot;
    package.steps.push_back({alfs::core::CommandRole::Build,
                             {"test -f /chapter7-ready && printf 'package-ran\\n' > /package-ran"},
                             false});
    plan.execution_order.push_back(package.node_id);
    plan.nodes.emplace(package.node_id, package);

    alfs::runner::BuildOptions options;
    options.allow_file_urls = true; // local fixtures
    options.rootfs_dir = snapshot_directory / "rootfs";
    options.sources_dir = options.rootfs_dir / "sources";
    options.log_dir = snapshot_directory / "logs";
    options.output_file = snapshot_directory / "rootfs.tar.zst";
    options.save_temp_system = true;
    options.temp_system_output = snapshot_directory / "alfs-temp-system.tar.zst";
    test_helpers::prepare_chroot_bash(options.rootfs_dir);

    alfs::runner::Executor executor(options);
    require(executor.execute_plan(plan),
            "Build should complete after saving the temporary system snapshot");
    require(fs::is_regular_file(options.temp_system_output),
            "Chapter 7 setup should produce the temporary system archive");
    require(fs::is_regular_file(options.rootfs_dir / "chapter7-ready") &&
                fs::is_regular_file(options.rootfs_dir / "package-ran"),
            "Chroot setup must complete before the package executes");

    nlohmann::json checkpoint;
    {
        std::ifstream checkpoint_file(options.log_dir / "build-state.json");
        checkpoint_file >> checkpoint;
    }
    require(checkpoint["chroot_setup_completed"] == true && checkpoint["temp_system_saved"] == true,
            "Checkpoint should mark Chapter 7 setup and snapshot export complete");

    const auto old_timestamp = fs::file_time_type::clock::now() - std::chrono::hours(2);
    fs::last_write_time(options.temp_system_output, old_timestamp);
    const auto snapshot_timestamp = fs::last_write_time(options.temp_system_output);
    options.resume = true;
    alfs::runner::Executor resumed_executor(options);
    require(resumed_executor.execute_plan(plan),
            "Resuming should complete without regenerating the saved snapshot");
    require(fs::last_write_time(options.temp_system_output) == snapshot_timestamp,
            "Resume must not regenerate an already-saved temporary system archive");
}
/// @brief Reads a whole file into a string.
/// @param path File to read.
/// @return File contents, or empty when it cannot be read.
/// @throws None.
std::string read_text(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Runs a plan with source downloads that never retry, capturing stdout.
/// @param root Build root.
/// @param node Single package to build.
/// @param options Options with mirrors or a cache directory.
/// @param output Receives the captured standard output.
/// @return True when the build succeeds.
/// @throws std::runtime_error If the executor fails unexpectedly.
bool run_quiet(const fs::path &root, const alfs::core::PackageNode &node,
               alfs::runner::BuildOptions options, std::string &output)
{
    options.download_retries = 0;
    options.allow_file_urls = true; // local fixtures
    const std::ostringstream captured;
    std::streambuf *original = std::cout.rdbuf(captured.rdbuf());
    bool succeeded = false;
    try
    {
        succeeded = run_plan_with_options(root, make_plan(node), std::move(options));
    }
    catch (...)
    {
        std::cout.rdbuf(original);
        throw;
    }
    std::cout.rdbuf(original);
    output = captured.str();
    return succeeded;
}

/// @brief Downloads one text source through a scripted server and captures the output.
///
/// @param root Build directory of the case.
/// @param server Server answering the requests.
/// @param round_wait Seconds between rounds over every URL.
/// @param output Receives everything the build printed.
/// @return Whether the build succeeded.
/// @throws std::runtime_error If the server failed.
bool fetch_from_script(const fs::path &root, ScriptedHttpServer &server, long round_wait,
                       std::string &output)
{
    auto package = make_host_package("test:mirror-source");
    package.artifacts.push_back(
        {server.url("/redirect/mirror-source.txt"), "mirror-source.txt", "sha256",
         "e83770d0d7c85c3c5c01d49cb4dfe252d7abc2a3616867f388bbc87f978b52e3", false});
    package.steps.push_back(
        {alfs::core::CommandRole::Build, {"test -s \"$LFS/sources/mirror-source.txt\""}, false});
    alfs::runner::BuildOptions options;
    options.allow_file_urls = true; // local fixtures
    options.download_retries = 1;
    options.download_round_wait = round_wait;
    const std::ostringstream captured;
    std::streambuf *original = std::cout.rdbuf(captured.rdbuf());
    bool succeeded = false;
    try
    {
        succeeded = run_plan_with_options(root, make_plan(package), options);
    }
    catch (...)
    {
        std::cout.rdbuf(original);
        throw;
    }
    std::cout.rdbuf(original);
    output = captured.str();
    server.join_and_rethrow();
    return succeeded;
}

/// @brief Checks the retries that make a redirector's broken mirror survivable.
///
/// @details A redirector (ftpmirror.gnu.org, downloads.sourceforge.net) sends
/// each request to another mirror. A 404 or a file with the wrong checksum from
/// the mirror it picked must lead to asking the redirector again, and a URL that
/// failed must be tried again in a later round.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a broken mirror or a short outage fails the download.
void test_mirror_redirect_retries(const fs::path &test_root)
{
    const std::string good = "mirror source\n";
    const auto redirect = [](std::string_view mirror)
    {
        return ScriptedResponse{.status = "302 Found",
                                .headers =
                                    "Location: /" + std::string(mirror) + "/mirror-source.txt\r\n"};
    };
    std::string output;

    ScriptedHttpServer missing(
        {redirect("a"), {.status = "404 Not Found"}, redirect("b"), {.body = good}});
    require(fetch_from_script(test_root / "mirror-404", missing, 0, output),
            "A file missing on the redirected-to mirror should be asked for again");
    require(missing.paths() ==
                std::vector<std::string>{"/redirect/mirror-source.txt", "/a/mirror-source.txt",
                                         "/redirect/mirror-source.txt", "/b/mirror-source.txt"},
            "The second request should reach another mirror");
    require(output.find("after HTTP 404 from " + missing.url("/a/mirror-source.txt")) !=
                std::string::npos,
            "The retry message should name the mirror that lacked the file");

    ScriptedHttpServer corrupt({redirect("a"), {.body = "stale\n"}, redirect("b"), {.body = good}});
    require(fetch_from_script(test_root / "mirror-checksum", corrupt, 0, output),
            "A wrong file from the redirected-to mirror should be asked for again");
    require(output.find("from mirror " + corrupt.url("/a/mirror-source.txt") +
                        " is unusable (checksum mismatch") != std::string::npos,
            "The output should name the mirror that sent the wrong file");

    ScriptedHttpServer outage({{.status = "404 Not Found"}, {.body = good}});
    require(fetch_from_script(test_root / "round", outage, 0, output),
            "A URL that failed should be tried again in the next round");
    require(output.find("trying them all again in 0s (round 2/3)") != std::string::npos,
            "The output should announce the next round");
}

/// @brief Checks that the build downloads only http://, https://, and ftp:// sources.
///
/// @details A file:// source is refused before any transfer unless
/// `allow_file_urls` is set, and a redirect never leads to file://, not even then.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a local file is read through a source URL.
void test_download_schemes(const fs::path &test_root)
{
    const fs::path secret = test_root / "secret.txt";
    std::ofstream(secret) << "local file\n";

    auto local = make_host_package("test:file-scheme");
    local.artifacts.push_back({"file://" + secret.string(), "secret.txt", "", "", false});
    alfs::runner::BuildOptions strict;
    strict.download_retries = 0;
    const std::ostringstream captured;
    std::streambuf *original = std::cout.rdbuf(captured.rdbuf());
    bool succeeded = true;
    try
    {
        succeeded = run_plan_with_options(test_root / "file-scheme", make_plan(local), strict);
    }
    catch (...)
    {
        std::cout.rdbuf(original);
        throw;
    }
    std::cout.rdbuf(original);
    require(!succeeded, "A file:// source must not be downloaded by default");
    require(read_text(test_root / "file-scheme" / "logs" / "packages" / "test-file-scheme.log")
                    .find("not an http://, https://, or ftp:// URL") != std::string::npos,
            "The package log should say why the file:// source was refused");
    require(!fs::exists(test_root / "file-scheme" / "rootfs" / "sources" / "secret.txt"),
            "The refused file must not reach the sources directory");

    ScriptedHttpServer server(
        {{.status = "302 Found", .headers = "Location: file://" + secret.string() + "\r\n"}});
    auto redirected = make_host_package("test:file-redirect");
    redirected.artifacts.push_back(
        {server.url("/redirect/secret.txt"), "secret.txt", "", "", false});
    std::string output;
    require(!run_quiet(test_root / "file-redirect", redirected, {}, output),
            "A redirect to file:// must fail even when file:// sources are allowed");
    server.join_and_rethrow();
    require(!fs::exists(test_root / "file-redirect" / "rootfs" / "sources" / "secret.txt"),
            "A redirect must not copy a local file into the sources directory");
}

/// @brief Runs a plan like run_quiet(), capturing standard error instead.
/// @param root Build root.
/// @param node Single package to build.
/// @param errors Receives the captured standard error.
/// @return True when the build succeeds.
/// @throws std::runtime_error If the executor fails unexpectedly.
bool run_capturing_errors(const fs::path &root, const alfs::core::PackageNode &node,
                          std::string &errors)
{
    const std::ostringstream captured;
    std::streambuf *original = std::cerr.rdbuf(captured.rdbuf());
    std::string output;
    bool succeeded = false;
    try
    {
        succeeded = run_quiet(root, node, {}, output);
    }
    catch (...)
    {
        std::cerr.rdbuf(original);
        throw;
    }
    std::cerr.rdbuf(original);
    errors = captured.str();
    return succeeded;
}

/// @brief Checks the warning about a downloaded source no checksum verified.
///
/// @details The BLFS patches, Python modules, and `certdata.txt` record no
/// checksum and are accepted when not empty; the build must say so, and name
/// a plain-HTTP URL it came from, also after a redirect. A file with a
/// checksum gives no warning.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If the warning is missing or given for a verified file.
void test_unverified_source_warning(const fs::path &test_root)
{
    using alfs::runner::unverified_source_warning;
    const alfs::core::SourceArtifact checked{
        .url = "", .filename = "a", .hash_algo = "md5", .checksum = "00", .is_patch = false};
    const alfs::core::SourceArtifact unchecked{
        .url = "", .filename = "a", .hash_algo = "", .checksum = "", .is_patch = false};
    require(unverified_source_warning("a", {&unchecked, &checked}, "http://example.org/a").empty(),
            "A checksum of any artifact of the file verifies it, whatever the transport");
    const std::string secure =
        unverified_source_warning("a", {&unchecked}, "https://example.org/a");
    require(secure.find("No checksum is recorded for a") != std::string::npos &&
                secure.find("unencrypted") == std::string::npos,
            "A file without checksum is reported; HTTPS is not called unencrypted");
    require(unverified_source_warning("a", {&unchecked}, "ftp://example.org/a")
                    .find("it came unencrypted from ftp://example.org/a") != std::string::npos,
            "FTP is named as unencrypted");

    ScriptedHttpServer server({{.status = "302 Found", .headers = "Location: /plain/notes.txt\r\n"},
                               {.body = "notes\n"},
                               {.body = "verified\n"}});
    auto unverified = make_host_package("test:unverified");
    unverified.artifacts.push_back({server.url("/redirect/notes.txt"), "notes.txt", "", "", false});
    std::string errors;
    require(run_capturing_errors(test_root / "unverified", unverified, errors),
            "A non-empty source without checksum is still accepted");
    require(errors.find("[WARN] No checksum is recorded for notes.txt") != std::string::npos &&
                errors.find("it came unencrypted from " + server.url("/plain/notes.txt")) !=
                    std::string::npos,
            "The build should warn about the unverified file and the plain-HTTP URL it came from");

    auto verified = make_host_package("test:verified");
    verified.artifacts.push_back(
        {server.url("/verified.txt"), "verified.txt", "sha256",
         "672eb8316fec83f94119a4193f9fc552513d56a147502f8be4830e017d817831", false});
    require(run_capturing_errors(test_root / "verified", verified, errors),
            "A file matching its checksum is accepted");
    require(errors.find("No checksum") == std::string::npos,
            "A file with a checksum gives no warning");
    server.join_and_rethrow();
}

/// @brief Checks the job variables of a package and the memory-limited choice.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a variable is missing or the memory limit is ignored.
void test_package_job_environment(const fs::path &test_root)
{
    auto package = make_host_package("test:jobs");
    package.steps.push_back({alfs::core::CommandRole::Build,
                             {"printf '%s %s %s %s%s' \"$MAKEFLAGS\" \"$NINJAJOBS\" "
                              "\"$CMAKE_BUILD_PARALLEL_LEVEL\" \"$CARGO_BUILD_JOBS\" "
                              "\"${TESTSUITEFLAGS+ set}\" > \"$LFS/jobs\""},
                             false});
    const auto read_jobs = [](const fs::path &root)
    {
        std::ifstream input(root / "rootfs" / "jobs");
        std::string line;
        std::getline(input, line);
        return line;
    };

    alfs::runner::BuildOptions fixed;
    fixed.allow_file_urls = true; // local fixtures
    fixed.jobs = 3;
    require(run_plan_with_options(test_root / "jobs-fixed", make_plan(package), fixed),
            "The fixed-jobs package should build");
    require(read_jobs(test_root / "jobs-fixed") == "-j3 3 3 3",
            "make, ninja, CMake, and Cargo should all get the configured job count, and "
            "the lfs user's environment (section 4.4) no TESTSUITEFLAGS");

    alfs::runner::BuildOptions adaptive;
    adaptive.allow_file_urls = true; // local fixtures
    adaptive.jobs = 3;
    adaptive.adaptive_jobs = true;
    // More reserve than any host has: memory allows a single job.
    adaptive.memory_reserve_mb = std::int64_t{1} << 30;
    const std::ostringstream captured;
    std::streambuf *original = std::cout.rdbuf(captured.rdbuf());
    bool built = false;
    try
    {
        built = run_plan_with_options(test_root / "jobs-adaptive", make_plan(package), adaptive);
    }
    catch (...)
    {
        std::cout.rdbuf(original);
        throw;
    }
    std::cout.rdbuf(original);
    require(built, "The adaptive-jobs package should build");
    require(read_jobs(test_root / "jobs-adaptive") == "-j1 1 1 1",
            "Memory below the reserve should leave one job");
    require(captured.str().find("[JOBS] test:jobs: -j1, limited by memory") != std::string::npos,
            "The console should say memory limited the jobs");
    std::ifstream log(test_root / "jobs-adaptive" / "logs" / "packages" / "test-jobs.log");
    const std::string log_text((std::istreambuf_iterator<char>(log)),
                               std::istreambuf_iterator<char>());
    require(log_text.find("alfs-next: parallel jobs -j1, limited by memory") != std::string::npos,
            "The package log should record the choice");
}

/// @brief Builds an archive package with its tree in RAM and on a fast disk.
///
/// @details The build commands must see the usual `sources/<name>` path while
/// the files land in the chosen directory; afterwards the tree and its mount
/// point are gone and the tree size is recorded for the next decision.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If an assertion fails.
void test_build_tree_placement(const fs::path &test_root)
{
    for (const auto placement :
         {alfs::runner::BuildTreePlacement::Ram, alfs::runner::BuildTreePlacement::Disk})
    {
        const bool ram = placement == alfs::runner::BuildTreePlacement::Ram;
        const fs::path root = test_root / (ram ? "tree-ram" : "tree-disk");
        const fs::path sources = root / "rootfs" / "sources";
        const fs::path fast = root / "fast";
        fs::create_directories(sources);
        fs::create_directories(fast);
        create_source_archive(sources, "placed-1.0", "placed-1.0.tar.gz", "-czf");
        fs::remove_all(sources / "placed-1.0");

        auto package = make_host_package("test:placed");
        package.artifacts.push_back({"", "placed-1.0.tar.gz", "", "", false});
        package.estimated_disk_mb = 1.0;
        package.steps.push_back(
            {alfs::core::CommandRole::Build,
             {"test -f README && pwd > \"$LFS/placed-pwd\" && head -c 65536 /dev/zero > object "
              "&& grep -F \" $(pwd) \" /proc/self/mountinfo > \"$LFS/placed-where\""},
             false});
        alfs::runner::BuildOptions options;
        options.allow_file_urls = true; // local fixtures
        options.build_tree_placement = placement;
        // One job (~512 MiB) and no reserve: RAM fits on any test host.
        options.jobs = 1;
        options.memory_reserve_mb = 0;
        (ram ? options.ram_tree_dir : options.build_tree_dir) = fast;
        const fs::path tree_root =
            ram ? alfs::runner::ram_build_tree_directory(fast, root / "rootfs")
                : alfs::runner::disk_build_tree_directory(fast, root / "rootfs");
        // A tree another rootfs is still using (or will resume) stays.
        const fs::path foreign_tree =
            (ram ? alfs::runner::ram_build_tree_directory(fast, root / "other-rootfs")
                 : alfs::runner::disk_build_tree_directory(fast, root / "other-rootfs")) /
            "foreign-1.0";
        fs::create_directories(foreign_tree);
        std::ofstream(foreign_tree / "keep") << "another build";
        // A stale tree of this rootfs goes, read-only parts and mount point included.
        fs::create_directories(tree_root / "stale-1.0" / "readonly");
        std::ofstream(tree_root / "stale-1.0" / "readonly" / "file") << "stale";
        fs::permissions(tree_root / "stale-1.0" / "readonly",
                        fs::perms::owner_read | fs::perms::owner_exec);
        fs::create_directories(sources / "stale-1.0");
        // An older alfs-next left the shared directory readable by others.
        fs::permissions(tree_root.parent_path(),
                        fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                            fs::perms::others_read | fs::perms::others_exec);
        std::string output;
        require(run_quiet(root, package, options, output), "A placed tree should build");
        require(fs::exists(foreign_tree / "keep"), "Another rootfs's tree should be kept");
        require(!fs::exists(tree_root / "stale-1.0") && !fs::exists(sources / "stale-1.0"),
                "A stale tree and its empty mount point should be removed");
        require((fs::status(tree_root.parent_path()).permissions() & fs::perms::all) ==
                    fs::perms::owner_all,
                "The shared tree directory should be private");
        fs::remove_all(foreign_tree.parent_path());
        require(output.find(std::string("[TREE] test:placed: ") + (ram ? "RAM" : "fast disk")) !=
                    std::string::npos,
                "The console should say where the tree is built");
        require(read_text(root / "rootfs" / "placed-pwd") ==
                    (sources / "placed-1.0").string() + "\n",
                "The commands should run at the usual sources path");
        require(read_text(root / "rootfs" / "placed-where")
                        .find(tree_root.parent_path().filename().string() + "/" +
                              tree_root.filename().string() + "/placed-1.0 ") != std::string::npos,
                "The sources path should be a bind of the tree in the chosen directory");
        require(!fs::exists(sources / "placed-1.0"), "The mount point should be removed");
        require(fs::is_directory(tree_root) && fs::is_empty(tree_root),
                "The tree should be removed after the build");
        const std::string checkpoint = read_text(root / "logs" / "build-state.json");
        require(checkpoint.find("\"build_tree_kb\"") != std::string::npos,
                "The tree size should be recorded for the next decision");
    }

    // Another user's link in the shared RAM directory is refused, not followed.
    {
        const fs::path root = test_root / "tree-hijacked";
        const fs::path sources = root / "rootfs" / "sources";
        const fs::path fast = root / "fast";
        fs::create_directories(sources);
        fs::create_directories(root / "elsewhere");
        create_source_archive(sources, "placed-1.0", "placed-1.0.tar.gz", "-czf");
        fs::remove_all(sources / "placed-1.0");
        const fs::path shared =
            alfs::runner::ram_build_tree_directory(fast, root / "rootfs").parent_path();
        fs::create_directories(fast);
        fs::create_directory_symlink(root / "elsewhere", shared);
        auto package = make_host_package("test:hijacked");
        package.artifacts.push_back({"", "placed-1.0.tar.gz", "", "", false});
        package.estimated_disk_mb = 1.0;
        package.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
        alfs::runner::BuildOptions options;
        options.allow_file_urls = true; // local fixtures
        options.build_tree_placement = alfs::runner::BuildTreePlacement::Ram;
        options.jobs = 1;
        options.memory_reserve_mb = 0;
        options.ram_tree_dir = fast;
        std::string output;
        bool built = true;
        try
        {
            built = run_quiet(root, package, options, output);
        }
        catch (const std::exception &)
        {
            built = false;
        }
        require(!built, "A symbolic link as the shared tree directory should stop the build");
        require(fs::is_empty(root / "elsewhere"), "Nothing should be written through the link");
    }

    // An explicit fast disk that is missing (not mounted) is an error.
    {
        const fs::path root = test_root / "tree-missing-disk";
        const fs::path sources = root / "rootfs" / "sources";
        fs::create_directories(sources);
        create_source_archive(sources, "placed-1.0", "placed-1.0.tar.gz", "-czf");
        fs::remove_all(sources / "placed-1.0");
        auto package = make_host_package("test:missing-disk");
        package.artifacts.push_back({"", "placed-1.0.tar.gz", "", "", false});
        package.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
        alfs::runner::BuildOptions options;
        options.allow_file_urls = true; // local fixtures
        options.build_tree_placement = alfs::runner::BuildTreePlacement::Disk;
        options.build_tree_dir = root / "not-mounted";
        std::string output;
        bool built = true;
        try
        {
            built = run_quiet(root, package, options, output);
        }
        catch (const std::exception &error)
        {
            built = false;
            output += error.what();
        }
        // The node fails like a failed command; the reason is in its package log.
        std::ifstream package_log(root / "logs" / "packages" / "test-missing-disk.log");
        output += std::string(std::istreambuf_iterator<char>(package_log),
                              std::istreambuf_iterator<char>());
        require(!built && output.find("does not exist") != std::string::npos,
                "A missing fast disk directory should be reported");
        require(!fs::exists(root / "not-mounted"), "The missing directory should not be created");
    }
}

/// @brief Checks that a zip without a single top directory is extracted into a directory of its
/// own.
///
/// @details Like `docbook-xml-4.5.zip`: files at the top next to one `ent/`
/// directory. The commands must run in `sources/<archive stem>`, not in `ent/`
/// and not in `sources/`.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If the archive is not extracted where the book expects it.
void test_flat_zip_source(const fs::path &test_root)
{
    const fs::path root = test_root / "flat-zip";
    const fs::path sources = root / "rootfs" / "sources";
    const fs::path content = root / "content";
    fs::create_directories(content / "ent");
    fs::create_directories(sources);
    std::ofstream(content / "catalog.xml") << "<catalog/>\n";
    std::ofstream(content / "ent" / "README") << "entities\n";
    const std::string zip_command = "cd '" + content.string() + "' && python3 -m zipfile -c '" +
                                    (sources / "flat-1.0.zip").string() + "' catalog.xml ent";
    // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
    require(std::system(zip_command.c_str()) == 0, "The test zip should be created");

    auto package = make_host_package("test:flat");
    package.artifacts.push_back({"", "flat-1.0.zip", "", "", false});
    package.steps.push_back({alfs::core::CommandRole::Build,
                             {"test -f catalog.xml && test -f ent/README && "
                              "pwd > \"$LFS/flat-pwd\""},
                             false});
    require(run_plan(root, package), "A zip without a top directory should build");
    std::ifstream pwd_file(root / "rootfs" / "flat-pwd");
    std::string build_pwd;
    std::getline(pwd_file, build_pwd);
    require(build_pwd == (sources / "flat-1.0").string(),
            "The commands should run in a directory named after the archive");
}

/// @brief Checks that empty source, cache, and download files never reach the checksum.
///
/// @details An empty file in the sources directory and in the download cache is
/// deleted and fetched again; an empty mirror download falls back to upstream;
/// and when every URL gives an empty body the package fails with that reason.
///
/// @param test_root Scratch directory.
/// @throws std::runtime_error If an assertion fails.
void test_zero_byte_sources(const fs::path &test_root)
{
    const fs::path fixtures = test_root / "zero-byte-fixtures";
    fs::create_directories(fixtures / "mirror");
    fs::create_directories(fixtures / "upstream");
    std::ofstream(fixtures / "mirror" / "zero.txt").close();
    std::ofstream(fixtures / "upstream" / "zero.txt") << "downloaded\n";
    std::ofstream(fixtures / "empty.txt").close();
    const std::string good_sha = "30031a9831674dd684c3817399acebc88a116ce5a7a3fbc0cf34d92521a534e6";

    auto package = make_host_package("test:zero-byte");
    package.artifacts.push_back({"file://" + (fixtures / "upstream" / "zero.txt").string(),
                                 "zero.txt", "sha256", good_sha, false});
    package.steps.push_back(
        {alfs::core::CommandRole::Build, {"test -s \"$LFS/sources/zero.txt\""}, false});

    const fs::path stale_root = test_root / "zero-byte-stale";
    fs::create_directories(stale_root / "rootfs" / "sources");
    fs::create_directories(stale_root / "cache");
    std::ofstream(stale_root / "rootfs" / "sources" / "zero.txt").close();
    std::ofstream(stale_root / "cache" / "zero.txt").close();
    alfs::runner::BuildOptions cached;
    cached.allow_file_urls = true; // local fixtures
    cached.cache_dir = stale_root / "cache";
    std::string output;
    require(run_quiet(stale_root, package, cached, output),
            "Empty files in sources and in the cache should be fetched again");
    require(output.find("[SOURCE] Removed unusable zero.txt (the file is empty (0 bytes))") !=
                    std::string::npos &&
                output.find("[CACHE] Invalid cached zero.txt (the file is empty") !=
                    std::string::npos,
            "Dropping an empty source or cache file should say why");
    require(read_text(stale_root / "cache" / "zero.txt") == "downloaded\n",
            "The fresh download should replace the empty cache entry");

    alfs::runner::BuildOptions mirrored;
    mirrored.allow_file_urls = true; // local fixtures
    mirrored.mirrors.emplace("file://" + (fixtures / "upstream").string() + "/",
                             "file://" + (fixtures / "mirror").string() + "/");
    require(run_quiet(test_root / "zero-byte-mirror", package, mirrored, output),
            "An empty mirror download should fall back to upstream");
    require(output.find("is unusable (Unable to download zero.txt: the download was empty "
                        "(0 bytes).); trying the next URL") != std::string::npos,
            "An empty mirror download should be reported before the fallback");

    auto empty_package = make_host_package("test:zero-byte-only");
    empty_package.artifacts.push_back(
        {"file://" + (fixtures / "empty.txt").string(), "empty.txt", "", "", false});
    const fs::path empty_root = test_root / "zero-byte-only";
    require(!run_quiet(empty_root, empty_package, {}, output),
            "A source that only ever downloads empty must fail its package");
    const std::string log = read_text(empty_root / "logs" / "packages" / "test-zero-byte-only.log");
    require(log.find("Failed preparing sources for test:zero-byte-only") != std::string::npos &&
                log.find("the download was empty (0 bytes)") != std::string::npos,
            "The package log should give the real cause of an empty download");
    require(!fs::exists(empty_root / "rootfs" / "sources" / "empty.txt"),
            "An empty download must not be left in the sources directory");
}

/// @brief Checks the archive signatures and HTML detection of downloaded files.
///
/// @param directory Scratch directory for the fixture files.
/// @throws std::runtime_error If an assertion fails.
void test_download_content_rules(const fs::path &directory)
{
    using alfs::runner::DownloadContentVerdict;
    using namespace std::string_literals;
    fs::create_directories(directory);
    const auto verdict =
        [&](const std::string &bytes, const std::string &name, std::string_view content_type = {})
    {
        std::ofstream(directory / "body", std::ios::binary) << bytes;
        return alfs::runner::check_downloaded_content(directory / "body", name, content_type)
            .verdict;
    };
    std::string tar_header(512, '\0');
    tar_header.replace(257, 6, "ustar\0"s);
    require(verdict("\xFD\x37\x7A\x58\x5A\x00rest"s, "a.tar.xz") == DownloadContentVerdict::Ok &&
                verdict("\x1F\x8B\x08rest", "a.tgz") == DownloadContentVerdict::Ok &&
                verdict("BZh91AY", "a.tar.bz2") == DownloadContentVerdict::Ok &&
                verdict("\x28\xB5\x2F\xFDrest", "a.tar.zst") == DownloadContentVerdict::Ok &&
                verdict("PK\x03\x04rest", "a.ZIP") == DownloadContentVerdict::Ok &&
                verdict(tar_header, "a.tar") == DownloadContentVerdict::Ok,
            "Every known archive signature should be accepted for an archive name");
    require(verdict("Not Found\n", "a.tar.xz") == DownloadContentVerdict::NotArchive &&
                verdict("\x1F", "a.tar.gz") == DownloadContentVerdict::NotArchive,
            "An archive name without an archive signature should be rejected");
    require(verdict("\xEF\xBB\xBF <?xml version=\"1.0\"?>\n<!-- x -->\n<HTML>", "a.tar.gz") ==
                DownloadContentVerdict::Html,
            "An HTML page behind a BOM, XML declaration, and comment should be named as such");
    require(verdict("diff -Naur a b\n", "fix.patch", "text/plain") == DownloadContentVerdict::Ok &&
                verdict("diff -Naur a b\n", "fix.patch", "Text/HTML; charset=utf-8") ==
                    DownloadContentVerdict::Html &&
                verdict("<?xml version=\"1.0\"?><!DOCTYPE html>", "fix.patch") ==
                    DownloadContentVerdict::Html &&
                verdict("<html></html>", "manual.html", "text/html") ==
                    DownloadContentVerdict::Ok &&
                verdict("<htmlish", "notes.txt", "text/htmlx") == DownloadContentVerdict::Ok,
            "A non-archive should be rejected only for an HTML type or an HTML start");
}

/// @brief Checks that a mirror's non-archive or HTML body falls back to upstream.
///
/// @param test_root Scratch directory.
/// @throws std::runtime_error If an assertion fails.
void test_rejected_download_content(const fs::path &test_root)
{
    test_download_content_rules(test_root / "content-rules");
    const fs::path fixtures = test_root / "content-fixtures";
    fs::create_directories(fixtures / "mirror");
    fs::create_directories(fixtures / "upstream");
    create_source_archive(fixtures / "upstream", "content-source", "content-source.tar.gz", "-czf");
    std::ofstream(fixtures / "mirror" / "content-source.tar.gz") << "Not Found\n";
    std::ofstream(fixtures / "upstream" / "fix.patch") << "--- a\n+++ b\n";
    std::ofstream(fixtures / "mirror" / "fix.patch")
        << "<?xml version=\"1.0\"?>\n<!-- mirror -->\n<html><body>moved</body></html>\n";

    auto package = make_host_package("test:content-check");
    const std::string upstream = "file://" + (fixtures / "upstream").string() + "/";
    package.artifacts.push_back(
        {upstream + "content-source.tar.gz", "content-source.tar.gz", "", "", false});
    package.artifacts.push_back({upstream + "fix.patch", "fix.patch", "", "", false});
    package.steps.push_back({alfs::core::CommandRole::Build,
                             {"test -f README && grep -q '+++ b' \"$LFS/sources/fix.patch\""},
                             false});
    alfs::runner::BuildOptions mirrored;
    mirrored.allow_file_urls = true; // local fixtures
    mirrored.mirrors.emplace(upstream, "file://" + (fixtures / "mirror").string() + "/");
    std::string output;
    require(run_quiet(test_root / "content-mirror", package, mirrored, output),
            "A mirror body that fails the content check should fall back to upstream");
    require(output.find("Unable to download content-source.tar.gz: the download is not an "
                        "archive") != std::string::npos &&
                output.find("Unable to download fix.patch: server sent an HTML page") !=
                    std::string::npos,
            "The rejected mirror bodies should be reported before the fallback");
}
} // namespace

/// @brief Verifies source downloads, persistent caching, extraction, cleanup, and checkpoints.
///
/// @return Zero when all lifecycle checks pass.
/// @throws std::runtime_error If a source lifecycle assertion fails.
int main()
{
    const fs::path temp_root = alfs::test::make_temp_dir("alfs-next-source-lifecycle");
    const fs::path checksum_root = temp_root / "checksums";
    const fs::path sources = checksum_root / "rootfs" / "sources";
    fs::create_directories(sources);

    {
        std::ofstream sha_file(sources / "sha256.txt");
        sha_file << "hello\n";
        std::ofstream md5_file(sources / "md5.txt");
        md5_file << "hello\n";
        std::ofstream download_source(temp_root / "download-source.txt");
        download_source << "downloaded\n";
    }

    auto checksum_node = make_host_package("test:checksums");
    checksum_node.artifacts = {
        {"", "sha256.txt", "sha256",
         "5891B5B522D5DF086D0FF0B110FBD9D21BB4FC7163AF34D08286A2E846F6BE03", false},
        {"", "md5.txt", "md5", "b1946ac92492d2347c6235b4d2611184", false},
        {"file://" + (temp_root / "download-source.txt").string(), "downloaded.txt", "sha256",
         "30031a9831674dd684c3817399acebc88a116ce5a7a3fbc0cf34d92521a534e6", false}};
    checksum_node.steps.push_back(
        {alfs::core::CommandRole::Build, {"printf 'logged build output\\n'"}, false});
    const std::ostringstream download_output;
    std::streambuf *original_checksum_output = std::cout.rdbuf(download_output.rdbuf());
    bool checksums_succeeded = false;
    try
    {
        checksums_succeeded = run_plan(checksum_root, checksum_node);
    }
    catch (...)
    {
        std::cout.rdbuf(original_checksum_output);
        throw;
    }
    std::cout.rdbuf(original_checksum_output);
    require(checksums_succeeded, "Valid sha256/md5 artifacts should build");
    require(fs::is_regular_file(sources / "downloaded.txt"),
            "Missing artifacts should be downloaded into sources");
    require(download_output.str().find(
                "[FETCH] (1/1) downloaded.txt (test:checksums): 100% (11 B)") != std::string::npos,
            "Download output should identify the artifact, package, percentage, and full size");
    require(download_output.str().find("% Total") == std::string::npos &&
                download_output.str().find("Dload") == std::string::npos,
            "Download output should not emit raw curl progress table headers");
    const fs::path checksum_log = checksum_root / "logs" / "packages" / "test-checksums.log";
    require(fs::is_regular_file(checksum_log), "Build commands should write per-package logs");
    {
        std::ifstream package_log(checksum_log);
        const std::string contents((std::istreambuf_iterator<char>(package_log)),
                                   std::istreambuf_iterator<char>());
        require(contents.find("logged build output") != std::string::npos,
                "Per-package logs should contain build stdout");
        require(download_output.str().find("logged build output") == std::string::npos,
                "Quiet builds should not stream full command output to the terminal");
    }

    const fs::path html_retry_root = temp_root / "html-retry";
    const fs::path archive_fixtures = html_retry_root / "archive-fixtures";
    fs::create_directories(archive_fixtures);
    create_source_archive(archive_fixtures, "valid-source", "valid-source.tar.gz", "-czf");
    std::ifstream valid_archive_file(archive_fixtures / "valid-source.tar.gz", std::ios::binary);
    const std::string valid_archive((std::istreambuf_iterator<char>(valid_archive_file)),
                                    std::istreambuf_iterator<char>());
    require(!valid_archive.empty(), "The HTTP retry fixture archive should not be empty");

    auto html_retry_package = make_host_package("test:html-challenge-retry");
    ScriptedHttpServer html_server(
        {{.body = "<!DOCTYPE html><html><body>Challenge</body></html>"}, {.body = valid_archive}});
    html_retry_package.artifacts.push_back(
        {html_server.url("/challenge.tar.gz"), "challenge.tar.gz", "", "", false});
    html_retry_package.steps.push_back({alfs::core::CommandRole::Build,
                                        {"test -f README && touch \"$LFS/html-retry-succeeded\""},
                                        false});
    const std::ostringstream html_retry_output;
    std::vector<std::string> observed_user_agents;
    bool html_retry_succeeded = false;
    {
        std::streambuf *original_output = std::cout.rdbuf(html_retry_output.rdbuf());
        try
        {
            html_retry_succeeded = run_plan(html_retry_root / "build", html_retry_package);
            if (html_retry_succeeded)
            {
                html_server.join_and_rethrow();
                observed_user_agents = html_server.user_agents();
            }
        }
        catch (...)
        {
            std::cout.rdbuf(original_output);
            throw;
        }
        std::cout.rdbuf(original_output);
    }
    require(html_retry_succeeded,
            "An HTML challenge payload should be rejected and retried as an archive");
    require(observed_user_agents.size() == 2 && observed_user_agents[0] == "Wget/1.21.4" &&
                observed_user_agents[1] == "Mozilla/5.0 (X11; Linux x86_64; rv:136.0) "
                                           "Gecko/20100101 Firefox/136.0",
            "The HTML challenge retry should rotate from Wget to Firefox User-Agent");
    require(html_retry_output.str().find("[FETCH] Retrying challenge.tar.gz after HTTP 403") !=
                    std::string::npos &&
                html_retry_output.str().find("using browser User-Agent") != std::string::npos,
            "HTML challenge retries should report a 403-style error and browser User-Agent");
    require(fs::is_regular_file(html_retry_root / "build" / "rootfs" / "html-retry-succeeded"),
            "The retried valid archive should be extracted and built");

    const fs::path parallel_root = temp_root / "parallel-downloads";
    const fs::path parallel_sources = temp_root / "parallel-fixtures";
    fs::create_directories(parallel_sources);
    {
        std::ofstream first(parallel_sources / "parallel-one.txt");
        first << "parallel one\n";
        std::ofstream second(parallel_sources / "parallel-two.txt");
        second << "parallel two\n";
        std::ofstream shared(parallel_sources / "shared-source.txt");
        shared << "shared source\n";
    }
    const auto file_url = [&](const std::string &filename)
    {
        return "file://" + (parallel_sources / filename).string();
    };
    auto parallel_first = make_host_package("test:parallel-first");
    parallel_first.artifacts = {
        {file_url("parallel-one.txt"), "parallel-one.txt", "sha256",
         "0375b65eb10da5a0cf43fcfeeb8f029a7490055a7e1a147355783e73671ebfdc", false},
        {file_url("shared-source.txt"), "shared-source.txt", "sha256",
         "8b7d1245751dfd361b7179995287595dde8973a3c5d48fed5db92e2514445fef", false}};
    auto parallel_second = make_host_package("test:parallel-second");
    parallel_second.artifacts = {
        {file_url("parallel-two.txt"), "parallel-two.txt", "sha256",
         "0bc42832c39693eb17100f63c890d42209fcaa98c13fa4e834fa5c04fe4557fa", false},
        {file_url("shared-source.txt"), "shared-source.txt", "sha256",
         "8b7d1245751dfd361b7179995287595dde8973a3c5d48fed5db92e2514445fef", false}};
    auto parallel_plan = make_plan(parallel_first);
    parallel_plan.execution_order.push_back(parallel_second.node_id);
    parallel_plan.nodes.emplace(parallel_second.node_id, parallel_second);
    require(run_plan(parallel_root, parallel_plan),
            "Multiple missing source artifacts should download and verify");
    const fs::path parallel_downloaded = parallel_root / "rootfs" / "sources";
    require(fs::is_regular_file(parallel_downloaded / "parallel-one.txt") &&
                fs::is_regular_file(parallel_downloaded / "parallel-two.txt") &&
                fs::is_regular_file(parallel_downloaded / "shared-source.txt"),
            "Parallel downloads should deduplicate shared filenames and save each artifact");

    const fs::path just_in_time_root = temp_root / "just-in-time-order";
    auto first_package = make_host_package("test:first-before-fetch");
    first_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"touch \"$LFS/first-package-completed\""}, false});
    auto second_package = make_host_package("test:unreachable-source");
    second_package.artifacts.push_back({"file://" + (temp_root / "unreachable-source.txt").string(),
                                        "unreachable-source.txt", "", "", false});
    second_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"touch \"$LFS/second-package-ran\""}, false});
    auto just_in_time_plan = make_plan(first_package);
    just_in_time_plan.execution_order.push_back(second_package.node_id);
    just_in_time_plan.nodes.emplace(second_package.node_id, second_package);
    const std::ostringstream just_in_time_output;
    std::streambuf *original_jit_output = std::cout.rdbuf(just_in_time_output.rdbuf());
    bool missing_second_source_rejected = false;
    try
    {
        missing_second_source_rejected = !run_plan(just_in_time_root, just_in_time_plan);
    }
    catch (...)
    {
        std::cout.rdbuf(original_jit_output);
        throw;
    }
    std::cout.rdbuf(original_jit_output);
    require(missing_second_source_rejected,
            "The second package should fail when its source cannot be downloaded");
    {
        std::ifstream log(just_in_time_root / "logs" / "packages" / "test-unreachable-source.log");
        const std::string contents((std::istreambuf_iterator<char>(log)),
                                   std::istreambuf_iterator<char>());
        require(contents.find("Failed preparing sources for test:unreachable-source") !=
                    std::string::npos,
                "A source failure should be written to the package log");
    }
    require(fs::is_regular_file(just_in_time_root / "rootfs" / "first-package-completed"),
            "The first package should complete before the second package fetches sources");
    require(just_in_time_output.str().find("[OK]    test:first-before-fetch finished") <
                just_in_time_output.str().find("[FETCH] (0/1) Downloading"),
            "The first package completion should precede the second package fetch");
    {
        std::ifstream checkpoint_file(just_in_time_root / "logs" / "build-state.json");
        nlohmann::json checkpoint;
        checkpoint_file >> checkpoint;
        require(checkpoint["packages"]["test:first-before-fetch"]["status"] == "completed",
                "The first package should be checkpointed before the second fetch fails");
        require(checkpoint["packages"]["test:unreachable-source"]["status"] == "failed",
                "A package whose sources fail should be checkpointed as failed");
    }

    const fs::path cache_root = temp_root / "persistent-cache";
    const fs::path source_cache = cache_root / "cache";
    const fs::path cache_source = cache_root / "cache-source.txt";
    fs::create_directories(cache_root);
    {
        std::ofstream source(cache_source);
        source << "downloaded\n";
    }
    auto cache_package = make_host_package("test:persistent-cache");
    cache_package.artifacts.push_back(
        {"file://" + cache_source.string(), "cached-source.txt", "sha256",
         "30031a9831674dd684c3817399acebc88a116ce5a7a3fbc0cf34d92521a534e6", false});
    cache_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"test -f \"$LFS/sources/cached-source.txt\""}, false});
    const auto cache_plan = make_plan(cache_package);
    require(run_plan(cache_root / "first-build", cache_plan, false, source_cache),
            "The first cached-source build should download and complete");
    require(fs::is_regular_file(source_cache / "cached-source.txt"),
            "A verified download should populate the persistent source cache");
    {
        std::ifstream checkpoint_file(cache_root / "first-build" / "logs" / "build-state.json");
        nlohmann::json checkpoint;
        checkpoint_file >> checkpoint;
        require(!checkpoint.contains("cache_dir"),
                "The source cache path must not enter build environment checkpoints");
    }
    require(run_plan(cache_root / "first-build", cache_plan, true, cache_root / "different-cache"),
            "Changing cache_dir must not invalidate an existing resume checkpoint");
    fs::remove(cache_source);

    const std::ostringstream cache_hit_output;
    std::streambuf *original_cache_output = std::cout.rdbuf(cache_hit_output.rdbuf());
    bool cache_hit_succeeded = false;
    try
    {
        cache_hit_succeeded =
            run_plan(cache_root / "clean-rootfs", cache_plan, false, source_cache);
    }
    catch (...)
    {
        std::cout.rdbuf(original_cache_output);
        throw;
    }
    std::cout.rdbuf(original_cache_output);
    require(cache_hit_succeeded,
            "A clean rootfs should build from cache after its source URL becomes unavailable");
    require(cache_hit_output.str().find("[CACHE] Using cached cached-source.txt") !=
                std::string::npos,
            "A valid cached source should be logged as reused");
    {
        std::ifstream cached_source(source_cache / "cached-source.txt");
        std::string cached_contents;
        std::getline(cached_source, cached_contents);
        require(cached_contents == "downloaded",
                "The persistent cache should retain the verified source contents");
    }

    {
        std::ofstream corrupted_cache(source_cache / "cached-source.txt", std::ios::trunc);
        corrupted_cache << "corrupted cache\n";
    }
    const fs::path repaired_source = cache_root / "repair-source.txt";
    {
        std::ofstream source(repaired_source);
        source << "downloaded\n";
    }
    auto repair_package = cache_package;
    repair_package.node_id = "test:repair-cache";
    repair_package.artifacts.front().url = "file://" + repaired_source.string();
    const auto repair_plan = make_plan(repair_package);
    const std::ostringstream cache_repair_output;
    std::streambuf *original_repair_output = std::cout.rdbuf(cache_repair_output.rdbuf());
    bool cache_repair_succeeded = false;
    try
    {
        cache_repair_succeeded =
            run_plan(cache_root / "repair-build", repair_plan, false, source_cache);
    }
    catch (...)
    {
        std::cout.rdbuf(original_repair_output);
        throw;
    }
    std::cout.rdbuf(original_repair_output);
    require(cache_repair_succeeded,
            "A checksum-invalid cache entry should be downloaded again from its source");
    require(cache_repair_output.str().find("[CACHE] Invalid cached cached-source.txt") !=
                    std::string::npos &&
                cache_repair_output.str().find("[FETCH]") != std::string::npos,
            "A corrupt cache entry should be evicted and the fresh download logged");
    {
        std::ifstream repaired_cache(source_cache / "cached-source.txt");
        std::string repaired_contents;
        std::getline(repaired_cache, repaired_contents);
        require(repaired_contents == "downloaded",
                "A successful re-download should repair the persistent cache entry");
    }

    const fs::path completed_source =
        cache_root / "first-build" / "rootfs" / "sources" / "cached-source.txt";
    fs::remove(completed_source);
    fs::remove(source_cache / "cached-source.txt");
    const std::ostringstream skipped_source_output;
    std::streambuf *original_skipped_source_output = std::cout.rdbuf(skipped_source_output.rdbuf());
    bool skipped_source_resume_succeeded = false;
    try
    {
        skipped_source_resume_succeeded =
            run_plan(cache_root / "first-build", cache_plan, true, source_cache);
    }
    catch (...)
    {
        std::cout.rdbuf(original_skipped_source_output);
        throw;
    }
    std::cout.rdbuf(original_skipped_source_output);
    require(skipped_source_resume_succeeded,
            "A completed node should resume when its source and cache entries are absent");
    require(skipped_source_output.str().find("[SKIP]  test:persistent-cache") !=
                    std::string::npos &&
                skipped_source_output.str().find("[FETCH]") == std::string::npos &&
                skipped_source_output.str().find("[CACHE]") == std::string::npos,
            "A skipped node should not fetch or restore its source artifact");
    require(!fs::exists(completed_source) && !fs::exists(source_cache / "cached-source.txt"),
            "A skipped node should leave absent source and cache entries untouched");

    const fs::path missing_download_root = temp_root / "missing-download";
    auto missing_download_node = make_host_package("test:missing-download");
    missing_download_node.artifacts.push_back(
        {"file://" + (temp_root / "does-not-exist.tar.xz").string(), "does-not-exist.tar.xz", "",
         "", false});
    bool missing_download_rejected = false;
    {
        const std::ostringstream discarded_output;
        std::streambuf *saved_output = std::cout.rdbuf(discarded_output.rdbuf());
        try
        {
            missing_download_rejected = !run_plan(missing_download_root, missing_download_node);
        }
        catch (...)
        {
            std::cout.rdbuf(saved_output);
            throw;
        }
        std::cout.rdbuf(saved_output);
    }
    require(missing_download_rejected, "Missing download target must fail the package");
    require(
        !fs::exists(missing_download_root / "rootfs" / "sources" / "does-not-exist.tar.xz.part"),
        "Failed downloads must remove partial temporary files");

    const fs::path bootstrap_root = temp_root / "bootstrap";
    auto bootstrap_package = make_host_package("test:bootstrap");
    bootstrap_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"test -e \"$LFS/bootstrap-marker\""}, false});
    auto bootstrap_plan = make_plan(bootstrap_package);
    bootstrap_plan.bootstrap_layout_commands = {"touch \"$LFS/bootstrap-marker\""};
    bootstrap_plan.host_cross_env_script = "LFS=$LFS\n"
                                           "PATH=/usr/bin:/usr/sbin:/bin:/sbin\n"
                                           "export LFS PATH";
    const bool bootstrap_build_succeeded = run_plan(bootstrap_root, bootstrap_plan);
    require(bootstrap_build_succeeded, "Chapter 4 bootstrap command should execute");
    require(fs::is_regular_file(bootstrap_root / "rootfs" / "bootstrap-marker"),
            "Bootstrap command should create its marker");
    std::ifstream bootstrap_state_file(bootstrap_root / "logs" / "build-state.json");
    nlohmann::json bootstrap_state;
    bootstrap_state_file >> bootstrap_state;
    require(bootstrap_state["bootstrap_completed"] == true,
            "Checkpoint should persist completed bootstrap state");

    const fs::path trailing_lfs_root = temp_root / "trailing-lfs-root";
    const fs::path trailing_lfs_rootfs = trailing_lfs_root / "rootfs";
    fs::create_directories(trailing_lfs_rootfs / "sources");
    auto lfs_environment_package = make_host_package("test:lfs-environment");
    lfs_environment_package.steps.push_back(
        {alfs::core::CommandRole::Build, {R"(printf '%s\n' "$LFS" > "$LFS/lfs-value")"}, false});
    alfs::runner::BuildOptions trailing_lfs_options;
    trailing_lfs_options.allow_file_urls = true; // local fixtures
    trailing_lfs_options.rootfs_dir = fs::path(trailing_lfs_rootfs.string() + "/");
    trailing_lfs_options.sources_dir = trailing_lfs_rootfs / "sources";
    trailing_lfs_options.log_dir = trailing_lfs_root / "logs";
    trailing_lfs_options.output_file = trailing_lfs_root / "rootfs.tar.zst";
    alfs::runner::Executor trailing_lfs_executor(trailing_lfs_options);
    require(trailing_lfs_executor.execute_plan(make_plan(lfs_environment_package)),
            "Package should run with a trailing-slash rootfs path");
    std::ifstream lfs_environment_file(trailing_lfs_rootfs / "lfs-value");
    std::string lfs_environment_value;
    std::getline(lfs_environment_file, lfs_environment_value);
    require(lfs_environment_value == fs::absolute(trailing_lfs_rootfs).lexically_normal().string(),
            "The sandbox LFS environment must not have a trailing slash");

    const fs::path chroot_root = temp_root / "chroot-setup";
    const fs::path chroot_rootfs = chroot_root / "rootfs";
    test_helpers::prepare_chroot_bash(chroot_rootfs);
    auto chroot_package = make_host_package("test:chroot-package");
    chroot_package.context = alfs::core::ExecContext::ChrootRoot;
    chroot_package.steps.push_back(
        {alfs::core::CommandRole::Build,
         {"printf package >> /chroot-order && "
          "printf '%s %s' \"$MAKEFLAGS\" \"$TESTSUITEFLAGS\" > /testsuiteflags"},
         false});
    auto chroot_plan = make_plan(chroot_package);
    chroot_plan.chroot_setup_commands = {"printf setup >> /chroot-order"};
    alfs::runner::BuildOptions chroot_options;
    chroot_options.allow_file_urls = true; // local fixtures
    chroot_options.rootfs_dir = chroot_rootfs;
    chroot_options.sources_dir = chroot_rootfs / "sources";
    chroot_options.log_dir = chroot_root / "logs";
    chroot_options.output_file = chroot_root / "rootfs.tar.zst";
    alfs::runner::Executor chroot_executor(chroot_options);
    require(chroot_executor.execute_plan(chroot_plan),
            "Chapter 7 setup and a chroot-context package should execute");
    std::ifstream chroot_order_file(chroot_rootfs / "chroot-order");
    std::string chroot_order;
    chroot_order_file >> chroot_order;
    require(chroot_order == "setuppackage",
            "Chapter 7 setup should execute inside ChrootRoot before its first package");
    {
        std::ifstream flags_file(chroot_rootfs / "testsuiteflags");
        std::string makeflags;
        std::string testsuiteflags;
        flags_file >> makeflags >> testsuiteflags;
        require(makeflags.starts_with("-j") && testsuiteflags == makeflags,
                "Chroot steps should get TESTSUITEFLAGS with the job count (section 7.4)");
    }
    std::ifstream chroot_state_file(chroot_root / "logs" / "build-state.json");
    nlohmann::json chroot_state;
    chroot_state_file >> chroot_state;
    require(chroot_state["version"] == 8 && chroot_state["chroot_setup_completed"] == true,
            "Checkpoint v7 should persist completed Chapter 7 setup");

    const fs::path la_cleanup_root = temp_root / "la-cleanup";
    const fs::path la_cleanup_rootfs = la_cleanup_root / "rootfs";
    test_helpers::prepare_chroot_bash(la_cleanup_rootfs);
    fs::create_directories(la_cleanup_rootfs / "usr" / "lib");
    fs::create_directories(la_cleanup_rootfs / "usr" / "local" / "lib");
    fs::create_directories(la_cleanup_rootfs / "usr" / "lib" / "ImageMagick-7.1.1" /
                           "modules-Q16HDRI" / "coders");
    {
        std::ofstream obsolete_la(la_cleanup_rootfs / "usr" / "lib" / "libfoo.la");
        obsolete_la << "obsolete\n";
        std::ofstream local_obsolete_la(la_cleanup_rootfs / "usr" / "local" / "lib" /
                                        "liblocal.la");
        local_obsolete_la << "obsolete\n";
        std::ofstream imagemagick_la(la_cleanup_rootfs / "usr" / "lib" / "ImageMagick-7.1.1" /
                                     "modules-Q16HDRI" / "coders" / "png.la");
        imagemagick_la << "required module metadata\n";
    }
    auto la_cleanup_package = make_host_package("test:la-cleanup");
    la_cleanup_package.context = alfs::core::ExecContext::ChrootRoot;
    la_cleanup_package.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
    const auto la_cleanup_plan = make_plan(la_cleanup_package);
    alfs::runner::BuildOptions la_cleanup_options;
    la_cleanup_options.allow_file_urls = true; // local fixtures
    la_cleanup_options.rootfs_dir = la_cleanup_rootfs;
    la_cleanup_options.sources_dir = la_cleanup_rootfs / "sources";
    la_cleanup_options.log_dir = la_cleanup_root / "logs";
    la_cleanup_options.output_file = la_cleanup_root / "rootfs.tar.zst";
    la_cleanup_options.del_la_files = true;
    alfs::runner::Executor la_cleanup_executor(la_cleanup_options);
    require(la_cleanup_executor.execute_plan(la_cleanup_plan),
            "Chroot package should finish with Libtool archive cleanup enabled");
    require(!fs::exists(la_cleanup_rootfs / "usr" / "lib" / "libfoo.la") &&
                !fs::exists(la_cleanup_rootfs / "usr" / "local" / "lib" / "liblocal.la"),
            "Obsolete .la files should be removed from both library directories");
    require(fs::is_regular_file(la_cleanup_rootfs / "usr" / "lib" / "ImageMagick-7.1.1" /
                                "modules-Q16HDRI" / "coders" / "png.la"),
            "ImageMagick .la files should be preserved");

    {
        // A link a package planted on the way (usr/local -> <host path>) must
        // not lead the cleanup out of the rootfs, while the files inside it go.
        const fs::path linked_la_root = temp_root / "la-cleanup-link";
        const fs::path linked_la_rootfs = linked_la_root / "rootfs";
        const fs::path la_outside = linked_la_root / "outside";
        test_helpers::prepare_chroot_bash(linked_la_rootfs);
        fs::create_directories(linked_la_rootfs / "usr" / "lib");
        fs::create_directories(la_outside / "lib");
        std::ofstream(la_outside / "lib" / "host.la") << "host\n";
        std::ofstream(linked_la_rootfs / "usr" / "lib" / "libfoo.la") << "obsolete\n";
        fs::create_symlink(la_outside, linked_la_rootfs / "usr" / "local");
        auto linked_la_package = make_host_package("test:la-cleanup-link");
        linked_la_package.context = alfs::core::ExecContext::ChrootRoot;
        linked_la_package.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
        alfs::runner::BuildOptions linked_la_options;
        linked_la_options.allow_file_urls = true; // local fixtures
        linked_la_options.rootfs_dir = linked_la_rootfs;
        linked_la_options.sources_dir = linked_la_rootfs / "sources";
        linked_la_options.log_dir = linked_la_root / "logs";
        linked_la_options.output_file = linked_la_root / "rootfs.tar.zst";
        linked_la_options.del_la_files = true;
        alfs::runner::Executor linked_la_executor(linked_la_options);
        require(linked_la_executor.execute_plan(make_plan(linked_la_package)),
                "A rootfs whose usr/local links to the host should still build");
        require(fs::is_regular_file(la_outside / "lib" / "host.la"),
                "A host .la file must never be removed through a directory link");
        require(!fs::exists(linked_la_rootfs / "usr" / "lib" / "libfoo.la"),
                "The .la files inside the rootfs should still be removed");
    }

    const fs::path profile_root = temp_root / "profile-environment";
    const fs::path profile_rootfs = profile_root / "rootfs";
    test_helpers::prepare_chroot_bash(profile_rootfs);
    fs::create_directories(profile_rootfs / "etc" / "profile.d");
    alfs::core::PackageNode profile_kernel;
    profile_kernel.node_id = "lfs:ch-bootable-kernel";
    profile_kernel.xml_id = "ch-bootable-kernel";
    profile_kernel.name = "Kernel setup trigger";
    profile_kernel.context = alfs::core::ExecContext::ChrootRoot;
    alfs::core::PackageNode profile_writer;
    profile_writer.node_id = "glfs:xorg-env";
    profile_writer.name = "Xorg environment";
    profile_writer.context = alfs::core::ExecContext::ChrootRoot;
    profile_writer.steps.push_back({alfs::core::CommandRole::Build,
                                    {"printf '%s\\n' 'export XORG_CONFIG=\"--prefix=/usr\"' "
                                     "'pathprepend /opt/xorg/bin' 'export LANG=hu_HU.UTF-8' "
                                     "> /etc/profile.d/xorg.sh; source /etc/profile; "
                                     "test \"$XORG_CONFIG\" = \"--prefix=/usr\""},
                                    false});
    alfs::core::PackageNode host_cross_check;
    host_cross_check.node_id = "test:host-cross-profile-isolation";
    host_cross_check.name = host_cross_check.node_id;
    host_cross_check.context = alfs::core::ExecContext::HostCrossUser;
    host_cross_check.steps.push_back(
        {alfs::core::CommandRole::Build, {"test -z \"${XORG_CONFIG+x}\""}, false});
    alfs::core::PackageNode profile_consumer;
    profile_consumer.node_id = "glfs:xorg-consumer";
    profile_consumer.name = "Xorg environment consumer";
    profile_consumer.context = alfs::core::ExecContext::ChrootRoot;
    // BLFS profile.d scripts extend PATH with the book's pathprepend helper.
    profile_consumer.steps.push_back(
        {alfs::core::CommandRole::Build,
         {"test \"$XORG_CONFIG\" = \"--prefix=/usr\" && "
          "test \"${PATH%%:*}\" = /opt/xorg/bin && test -z \"${LANG+x}\""},
         false});
    alfs::core::PackageNode unprivileged_profile_consumer;
    unprivileged_profile_consumer.node_id = "glfs:xorg-unprivileged-consumer";
    unprivileged_profile_consumer.name = "Unprivileged Xorg environment consumer";
    unprivileged_profile_consumer.context = alfs::core::ExecContext::ChrootUnprivileged;
    unprivileged_profile_consumer.steps.push_back(
        {alfs::core::CommandRole::Build, {R"(test "$XORG_CONFIG" = "--prefix=/usr")"}, false});
    alfs::core::BuildPlan profile_plan;
    profile_plan.profile = "lfs";
    profile_plan.host_requirements_book = "lfs";
    profile_plan.host_requirements_script = "#!/bin/bash\nver_check() { :; }\ntrue\n";
    profile_plan.execution_order = {profile_kernel.node_id, profile_writer.node_id,
                                    host_cross_check.node_id, profile_consumer.node_id,
                                    unprivileged_profile_consumer.node_id};
    for (const auto &node : {profile_kernel, profile_writer, host_cross_check, profile_consumer,
                             unprivileged_profile_consumer})
        profile_plan.nodes.emplace(node.node_id, node);
    alfs::runner::BuildOptions profile_options;
    profile_options.allow_file_urls = true; // local fixtures
    profile_options.rootfs_dir = profile_rootfs;
    profile_options.sources_dir = profile_rootfs / "sources";
    profile_options.log_dir = profile_root / "logs";
    profile_options.output_file = profile_root / "rootfs.tar.zst";
    alfs::runner::Executor profile_executor(profile_options);
    require(profile_executor.execute_plan(profile_plan),
            "Chroot profile variables should persist without leaking into HostCrossUser");
    require(fs::is_regular_file(profile_rootfs / "etc" / "profile"),
            "System configuration should create a missing /etc/profile");
    {
        std::ifstream profile_file(profile_rootfs / "etc" / "profile");
        const std::string profile_contents((std::istreambuf_iterator<char>(profile_file)),
                                           std::istreambuf_iterator<char>());
        require(profile_contents.find("/etc/profile.d/*.sh") != std::string::npos,
                "Default /etc/profile should source profile.d scripts");
    }

    const fs::path dry_run_root = temp_root / "dry-run";
    auto dry_run_package = make_host_package("test:dry-run-archive");
    dry_run_package.context = alfs::core::ExecContext::ChrootRoot;
    dry_run_package.artifacts.push_back({"", "dry-run-package.tar.xz", "", "", false});
    dry_run_package.steps.push_back({alfs::core::CommandRole::Build, {"make"}, false});
    auto dry_run_plan = make_plan(dry_run_package);
    dry_run_plan.bootstrap_layout_commands = {"mkdir -pv $LFS/tools"};
    dry_run_plan.chroot_setup_commands = {"mkdir -pv /etc"};
    alfs::runner::BuildOptions dry_run_options;
    dry_run_options.allow_file_urls = true; // local fixtures
    dry_run_options.rootfs_dir = dry_run_root / "rootfs";
    dry_run_options.sources_dir = dry_run_options.rootfs_dir / "sources";
    dry_run_options.log_dir = dry_run_root / "logs";
    dry_run_options.output_file = dry_run_root / "rootfs.tar.zst";
    dry_run_options.dry_run = true;
    alfs::runner::Executor dry_run_executor(dry_run_options);
    const std::ostringstream dry_run_output;
    std::streambuf *original_output = std::cout.rdbuf(dry_run_output.rdbuf());
    const bool dry_run_succeeded = dry_run_executor.execute_plan(dry_run_plan);
    std::cout.rdbuf(original_output);
    require(dry_run_succeeded, "Dry-run should complete successfully");
    require(dry_run_output.str().find("[DRY-RUN BOOTSTRAP] mkdir -pv $LFS/tools") !=
                std::string::npos,
            "Dry-run should display Chapter 4 bootstrap commands");
    require(dry_run_output.str().find("[DRY-RUN CHROOT-SETUP] mkdir -pv /etc") != std::string::npos,
            "Dry-run should display Chapter 7 setup commands before chroot nodes");
    require(dry_run_output.str().find("[DRY-RUN EXTRACT] tar -xf ") != std::string::npos,
            "Dry-run should display primary archive extraction");
    require(dry_run_output.str().find("dry-run-package.tar.xz") != std::string::npos,
            "Dry-run extraction log should include the archive filename");

    const fs::path corrupt_root = temp_root / "corrupt";
    const fs::path corrupt_sources = corrupt_root / "rootfs" / "sources";
    fs::create_directories(corrupt_sources);
    {
        std::ofstream corrupt_file(corrupt_sources / "corrupt.txt");
        corrupt_file << "bad content\n";
    }
    auto corrupt_node = make_host_package("test:corrupt-checksum");
    corrupt_node.artifacts.push_back({"", "corrupt.txt", "sha256", std::string(64, '0'), false});
    const bool corrupted_checksum_rejected = !run_plan(corrupt_root, corrupt_node);
    require(corrupted_checksum_rejected, "Corrupted source checksums must be rejected");
    require(fs::is_regular_file(corrupt_sources / "corrupt.txt"),
            "A bad source without a download URL must be kept for the user to inspect");

    for (const auto &[suffix, compression] :
         {std::pair{".tar.gz", "-czf"}, std::pair{".tar.xz", "-cJf"}})
    {
        const std::string directory_name =
            suffix == std::string(".tar.gz") ? "gzip-source" : "xz-source";
        const fs::path case_root = temp_root / directory_name;
        const fs::path case_sources = case_root / "rootfs" / "sources";
        fs::create_directories(case_sources);
        const std::string archive_name = directory_name + suffix;
        create_source_archive(case_sources, directory_name, archive_name, compression);
        {
            std::ofstream configure(case_sources / "configure");
            configure << "#!/bin/bash\n"
                      << "printf 'configured\\n' > \"$LFS/configure-ran\"\n";
            std::ofstream secondary_archive(case_sources / "secondary.tar.xz");
            secondary_archive << "secondary source archive\n";
            fs::permissions(case_sources / "configure",
                            fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                                fs::perms::others_read | fs::perms::others_exec);
        }

        auto package = make_host_package("test:" + directory_name);
        package.artifacts.push_back({"", archive_name, "", "", false});
        package.steps.push_back({alfs::core::CommandRole::Build,
                                 {"../configure && test -f ../secondary.tar.xz && "
                                  "pwd > \"$LFS/build-pwd\""},
                                 false});
        const bool archive_build_succeeded = run_plan(case_root, package);
        require(archive_build_succeeded, "Local source archive should build");
        require(!fs::exists(case_sources / directory_name),
                "Successful package builds should remove extracted source trees");
        std::ifstream pwd_file(case_root / "rootfs" / "build-pwd");
        std::string build_pwd;
        std::getline(pwd_file, build_pwd);
        require(build_pwd == (case_sources / directory_name).string(),
                "Package commands should run from the extracted source directory");
        require(fs::is_regular_file(case_root / "rootfs" / "configure-ran"),
                "Package commands should resolve and run ../configure");
    }

    const fs::path chroot_archive_root = temp_root / "chroot-source-directory";
    const fs::path chroot_archive_rootfs = chroot_archive_root / "rootfs";
    const fs::path chroot_archive_sources = chroot_archive_rootfs / "sources";
    test_helpers::prepare_chroot_bash(chroot_archive_rootfs);
    fs::create_directories(chroot_archive_sources);
    create_source_archive(chroot_archive_sources, "chroot-source", "chroot-source.tar.gz", "-czf");
    {
        std::ofstream configure(chroot_archive_sources / "configure");
        configure << "#!/bin/bash\n"
                  << "printf 'configured\\n' > \"$LFS/configure-ran\"\n";
        std::ofstream secondary_archive(chroot_archive_sources / "secondary.tar.xz");
        secondary_archive << "secondary source archive\n";
        fs::permissions(chroot_archive_sources / "configure",
                        fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                            fs::perms::others_read | fs::perms::others_exec);
    }
    auto chroot_archive_package = make_host_package("test:chroot-source-directory");
    chroot_archive_package.context = alfs::core::ExecContext::ChrootRoot;
    chroot_archive_package.artifacts.push_back({"", "chroot-source.tar.gz", "", "", false});
    chroot_archive_package.steps.push_back({alfs::core::CommandRole::Build,
                                            {"../configure && test -f ../secondary.tar.xz && "
                                             "pwd > /source-pwd"},
                                            false});
    require(run_plan(chroot_archive_root, chroot_archive_package),
            "Chroot package should enter the extracted source directory");
    require(!fs::exists(chroot_archive_sources / "chroot-source"),
            "Chroot package success should remove the extracted source tree");
    std::ifstream chroot_pwd_file(chroot_archive_rootfs / "source-pwd");
    std::string chroot_pwd;
    std::getline(chroot_pwd_file, chroot_pwd);
    require(chroot_pwd == "/sources/chroot-source",
            "Chroot package commands should run from /sources/<directory>");
    require(fs::is_regular_file(chroot_archive_rootfs / "configure-ran"),
            "Chroot package commands should resolve and run ../configure");

    {
        // test_level = "none": the package's own test suite is not even built.
        const fs::path switch_root = temp_root / "test-switches";
        const fs::path switch_rootfs = switch_root / "rootfs";
        const fs::path switch_sources = switch_rootfs / "sources";
        test_helpers::prepare_chroot_bash(switch_rootfs);
        fs::create_directories(switch_sources / "meson-tests");
        std::ofstream(switch_sources / "meson-tests" / "meson_options.txt")
            << "# test options\n"
               "option('docs', type: 'boolean', value: true)\n"
               "option('tests',\n"
               "       description: 'Build the test suite (tests)',\n"
               "       type: 'boolean',\n"
               "       value: true)\n"
               "option('installed_tests', type : 'feature', value : 'auto')\n"
               "option('test', type: 'feature', value: 'disabled') # a plugin\n"
               "option('build-tests', type: 'combo', choices: ['true', 'unsafe', 'false'])\n";
        create_source_archive(switch_sources, "meson-tests", "meson-tests.tar.gz", "-czf");
        auto switch_package = make_host_package("test:test-switches");
        switch_package.context = alfs::core::ExecContext::ChrootRoot;
        switch_package.artifacts.push_back({"", "meson-tests.tar.gz", "", "", false});
        switch_package.steps.push_back({alfs::core::CommandRole::Build,
                                        {"meson() { printf '%s\\n' \"$*\" >> /meson-args; }\n"
                                         "cmake() { printf '%s\\n' \"$*\" >> /cmake-args; }\n"
                                         "meson setup .. -D installed_tests=enabled --prefix=/usr\n"
                                         "cmake -B build -S ."},
                                        false});
        alfs::runner::BuildOptions switch_options;
        switch_options.allow_file_urls = true;
        switch_options.test_level = "none";
        require(run_plan_with_options(switch_root, make_plan(switch_package), switch_options),
                "A package with meson test options builds");
        require(read_text(switch_rootfs / "meson-args") ==
                    "setup -Dtests=false -Dbuild-tests=false --wrap-mode=nodownload .. "
                    "-D installed_tests=enabled "
                    "--prefix=/usr\n",
                "meson setup gets the test options off, but not the one the book sets");
        require(read_text(switch_rootfs / "cmake-args") ==
                    "-DBUILD_TESTING=OFF -DFETCHCONTENT_FULLY_DISCONNECTED=ON -B build -S .\n",
                "a configuring cmake call gets BUILD_TESTING=OFF");
        require(read_text(switch_root / "logs" / "packages" / "test-test-switches.log")
                        .find("test suite not built (test_level = none): -Dtests=false "
                              "-Dinstalled_tests=disabled -Dbuild-tests=false") !=
                    std::string::npos,
                "the package log names the switched-off options");

        // With tests requested (the package is rebuilt), nothing is added.
        fs::remove(switch_rootfs / "meson-args");
        fs::remove(switch_rootfs / "cmake-args");
        switch_options.test_level = "all";
        switch_options.run_tests = true;
        switch_options.resume = true;
        require(run_plan_with_options(switch_root, make_plan(switch_package), switch_options),
                "The package builds again with tests requested");
        require(
            read_text(switch_rootfs / "meson-args") ==
                    "setup --wrap-mode=nodownload .. -D installed_tests=enabled --prefix=/usr\n" &&
                read_text(switch_rootfs / "cmake-args") ==
                    "-DFETCHCONTENT_FULLY_DISCONNECTED=ON -B build -S .\n",
            "with tests requested the commands stay as the book wrote them");
    }

    const fs::path continuous_root = temp_root / "continuous-package-shell";
    const fs::path continuous_rootfs = continuous_root / "rootfs";
    const fs::path continuous_sources = continuous_rootfs / "sources";
    const fs::path continuous_bin = continuous_rootfs / "test-bin";
    fs::create_directories(continuous_bin);
    create_source_archive(continuous_sources, "continuous-source", "continuous-source.tar.gz",
                          "-czf",
                          "#!/bin/bash\n"
                          "printf '%s\\n' \"$PWD\" > \"$LFS/configure-pwd\"\n");
    {
        std::ofstream mock_make(continuous_bin / "make");
        mock_make << "#!/bin/bash\n"
                  << "printf '%s|%s|%s\\n' \"$*\" \"$PWD\" "
                     "\"${ALFS_CONTINUOUS_STATE:-unset}\" "
                     ">> \"$LFS/make-events\"\n";
        mock_make.close();
        if (!mock_make)
            throw std::runtime_error("Unable to create the continuous-shell mock make.");
        fs::permissions(continuous_bin / "make",
                        fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                            fs::perms::others_read | fs::perms::others_exec);
    }

    auto continuous_package = make_host_package("test:continuous-package-shell");
    continuous_package.artifacts.push_back({"", "continuous-source.tar.gz", "", "", false});
    continuous_package.env_overrides["PATH"] =
        continuous_bin.string() + ":/usr/bin:/usr/sbin:/bin:/sbin";
    continuous_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"mkdir build && cd build"}, false});
    continuous_package.steps.push_back({alfs::core::CommandRole::Build, {"../configure"}, false});
    continuous_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"export ALFS_CONTINUOUS_STATE=persisted"}, false});
    continuous_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"printf 'continued' \\"}, false});
    continuous_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"> \"$LFS/continued-output\""}, false});
    continuous_package.steps.push_back({alfs::core::CommandRole::Build, {"make"}, false});
    continuous_package.steps.push_back({alfs::core::CommandRole::Test,
                                        {R"(printf 'ran\n' > "$LFS/test-step-ran"; cd / && false)"},
                                        true});
    continuous_package.steps.push_back({alfs::core::CommandRole::Build, {"make install"}, false});

    const auto continuous_plan = make_plan(continuous_package);
    alfs::runner::BuildOptions continuous_options;
    continuous_options.allow_file_urls = true; // local fixtures
    continuous_options.rootfs_dir = continuous_rootfs;
    continuous_options.sources_dir = continuous_sources;
    continuous_options.log_dir = continuous_root / "logs";
    continuous_options.output_file = continuous_root / "rootfs.tar.zst";
    continuous_options.run_tests = true;
    alfs::runner::Executor continuous_executor(continuous_options);
    require(continuous_executor.execute_plan(continuous_plan),
            "Multi-step package should execute in one shell session");
    const std::string expected_build_directory =
        (continuous_sources / "continuous-source" / "build").string();
    {
        std::ifstream configure_pwd_file(continuous_rootfs / "configure-pwd");
        std::string configure_pwd;
        std::getline(configure_pwd_file, configure_pwd);
        require(configure_pwd == expected_build_directory,
                "The next userinput should retain the build directory");
    }
    {
        std::ifstream make_events_file(continuous_rootfs / "make-events");
        std::vector<std::string> make_events;
        std::string event;
        while (std::getline(make_events_file, event))
            make_events.push_back(event);
        require(make_events.size() == 2 &&
                    make_events[0] == "|" + expected_build_directory + "|persisted" &&
                    make_events[1] == "install|" + expected_build_directory + "|persisted",
                "Directory and exported environment should survive build and test steps");
    }
    require(!fs::exists(continuous_sources / "continuous-source"),
            "Successful continuous-shell package should clean its source tree");
    require(fs::is_regular_file(continuous_rootfs / "test-step-ran"),
            "Enabled allow-failure test step should execute in its subshell");
    {
        std::ifstream continued_output_file(continuous_rootfs / "continued-output");
        std::string continued_output;
        std::getline(continued_output_file, continued_output);
        require(continued_output == "continued",
                "Trailing backslash continuations should span adjacent steps");
    }

    const fs::path mismatched_root = temp_root / "mismatched-stem";
    const fs::path mismatched_sources = mismatched_root / "rootfs" / "sources";
    fs::create_directories(mismatched_sources);
    create_source_archive(mismatched_sources, "pkg-1.0", "pkg-1.0-src.tar.gz", "-czf");
    auto mismatched_package = make_host_package("test:mismatched-archive-stem");
    mismatched_package.artifacts.push_back({"", "pkg-1.0-src.tar.gz", "", "", false});
    mismatched_package.steps.push_back(
        {alfs::core::CommandRole::Build,
         {"if [ ! -e \"$LFS/fail-once\" ]; then "
          "touch \"$LFS/fail-once\"; touch failed-attempt-tree; exit 1; fi; "
          "test ! -e failed-attempt-tree && test -f README && "
          "pwd > \"$LFS/retry-pwd\""},
         false});
    const bool first_mismatched_build_succeeded = run_plan(mismatched_root, mismatched_package);
    require(!first_mismatched_build_succeeded,
            "The first mismatched-stem package attempt should fail");
    require(fs::is_regular_file(mismatched_sources / "pkg-1.0" / "failed-attempt-tree"),
            "Failed package source trees should be retained for inspection");

    const bool retried_mismatched_build_succeeded = run_plan(mismatched_root, mismatched_package);
    require(retried_mismatched_build_succeeded,
            "Retry should start cleanly for an archive with a mismatched stem");
    require(!fs::exists(mismatched_sources / "pkg-1.0"),
            "Successful retry should clean the extracted directory");
    std::ifstream retry_pwd_file(mismatched_root / "rootfs" / "retry-pwd");
    std::string retry_pwd;
    std::getline(retry_pwd_file, retry_pwd);
    require(retry_pwd == (mismatched_sources / "pkg-1.0").string(),
            "Retry should use the archive's actual top-level directory");

    const fs::path resume_root = temp_root / "resume-extraction";
    const fs::path resume_sources = resume_root / "rootfs" / "sources";
    fs::create_directories(resume_sources);
    create_source_archive(resume_sources, "resume-source", "resume-source.tar.gz", "-czf");
    auto resumable_package = make_host_package("test:resume-existing-source-tree");
    resumable_package.artifacts.push_back({"", "resume-source.tar.gz", "", "", false});
    alfs::core::BuildStep setup_step{.role = alfs::core::CommandRole::Build,
                                     .commands = {"touch completed-setup"},
                                     .allow_failure = false};
    setup_step.resume_unit = "setup";
    resumable_package.steps.push_back(setup_step);
    resumable_package.steps.push_back({alfs::core::CommandRole::Build,
                                       {"if [ ! -e \"$LFS/resume-failure-marker\" ]; then "
                                        "touch \"$LFS/resume-failure-marker\"; exit 1; fi; "
                                        "test -f README && touch \"$LFS/resume-success-marker\""},
                                       false});
    const auto resumable_plan = make_plan(resumable_package);
    const bool first_resume_build_succeeded = run_plan(resume_root, resumable_plan);
    require(!first_resume_build_succeeded,
            "First resumable build should stop after its recorded setup step");
    require(fs::is_directory(resume_sources / "resume-source"),
            "Resumable build should retain the source tree");
    {
        std::ofstream invalid_archive(resume_sources / "resume-source.tar.gz", std::ios::trunc);
        invalid_archive << "not a tar archive\n";
    }
    const bool resumed_build_succeeded = run_plan(resume_root, resumable_plan, true);
    require(resumed_build_succeeded,
            "Resume should reuse the existing source tree without extracting the archive again");
    require(fs::is_regular_file(resume_root / "rootfs" / "resume-success-marker"),
            "Resumed package step should complete");
    require(!fs::exists(resume_sources / "resume-source"),
            "Resumed package success should clean the source tree");

    const fs::path failure_root = temp_root / "failure";
    const fs::path failure_sources = failure_root / "rootfs" / "sources";
    fs::create_directories(failure_sources);
    create_source_archive(failure_sources, "failed-source", "failed-source.tar.gz", "-czf");
    auto failing_package = make_host_package("test:failed-source");
    failing_package.artifacts.push_back({"", "failed-source.tar.gz", "", "", false});
    failing_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"printf 'failure detail\\n'; false"}, false});
    const std::ostringstream failure_error;
    std::streambuf *original_error = std::cerr.rdbuf(failure_error.rdbuf());
    bool failing_build_succeeded = false;
    try
    {
        failing_build_succeeded = run_plan(failure_root, failing_package);
    }
    catch (...)
    {
        std::cerr.rdbuf(original_error);
        throw;
    }
    std::cerr.rdbuf(original_error);
    require(!failing_build_succeeded, "Failing package command should fail the build");
    require(failure_error.str().find("failure detail") != std::string::npos &&
                failure_error.str().find(
                    (failure_root / "logs" / "packages" / "test-failed-source.log").string()) !=
                    std::string::npos,
            "Build failures should print the package log path and its final output lines");
    require(fs::is_directory(failure_sources / "failed-source"),
            "Failed package commands should preserve their extracted tree");

    const fs::path group_root = temp_root / "group";
    const fs::path group_sources = group_root / "rootfs" / "sources";
    fs::create_directories(group_sources);
    create_source_archive(group_sources, "group-source", "group-source.tar.gz", "-czf");
    auto group_package = make_host_package("test:package-group");
    group_package.artifacts.push_back({"", "group-source.tar.gz", "", "", false});
    alfs::core::BuildStep group_step{
        .role = alfs::core::CommandRole::Build,
        .commands = {"test ! -d \"$LFS/sources/group-source\" && "
                     "for package in group-source.tar.gz; do tar -xf $package; done && "
                     "test -f group-source/README && rm -rf group-source"},
        .allow_failure = false};
    group_step.resume_unit = "package:group-source.tar.gz";
    group_package.steps.push_back(group_step);
    const bool group_build_succeeded = run_plan(group_root, group_package);
    require(group_build_succeeded, "Grouped package recipe should execute");
    require(!fs::exists(group_sources / "group-source"),
            "Grouped package recipes should not trigger automatic extraction");

    const fs::path configured_kernel_root = temp_root / "configured-kernel";
    const fs::path configured_kernel_rootfs = configured_kernel_root / "rootfs";
    test_helpers::prepare_chroot_bash(configured_kernel_rootfs);
    create_mock_make(configured_kernel_rootfs);
    const fs::path mock_cp_path = configured_kernel_rootfs / "usr" / "bin" / "cp";
    {
        std::ofstream mock_cp(mock_cp_path);
        mock_cp << "#!/bin/bash\n"
                << "while IFS= read -r line || [[ -n \"$line\" ]]; do\n"
                << "  printf '%s\\n' \"$line\"\n"
                << "done < \"$1\" > \"$2\"\n";
        mock_cp.close();
        if (!mock_cp)
            throw std::runtime_error("Unable to create the configured-kernel mock cp.");
        fs::permissions(mock_cp_path, fs::perms::owner_all | fs::perms::group_read |
                                          fs::perms::group_exec | fs::perms::others_read |
                                          fs::perms::others_exec);
    }
    fs::create_directories(configured_kernel_rootfs / "usr" / "share" / "zoneinfo" / "Test");
    {
        std::ofstream zoneinfo(configured_kernel_rootfs / "usr" / "share" / "zoneinfo" / "Test" /
                               "Zone");
        zoneinfo << "test zone\n";
    }
    const fs::path host_kernel_config = temp_root / "host-kernel.config";
    {
        std::ofstream kernel_config(host_kernel_config);
        kernel_config << "CONFIG_TEST_SETTING=y\n";
    }
    const fs::path configured_kernel_sources = configured_kernel_rootfs / "sources";
    fs::create_directories(configured_kernel_sources);
    create_source_archive(configured_kernel_sources, "linux-configured", "linux-configured.tar.gz",
                          "-czf");
    alfs::core::PackageNode configured_kernel;
    configured_kernel.node_id = "lfs:ch-bootable-kernel";
    configured_kernel.xml_id = "ch-bootable-kernel";
    configured_kernel.name = "Linux kernel";
    configured_kernel.context = alfs::core::ExecContext::ChrootRoot;
    configured_kernel.artifacts.push_back({"", "linux-configured.tar.gz", "", "", false});
    configured_kernel.steps.push_back({alfs::core::CommandRole::Build, {"make mrproper"}, false});
    configured_kernel.steps.push_back({alfs::core::CommandRole::Build, {"make"}, false});
    auto configured_kernel_plan = make_plan(configured_kernel);
    configured_kernel_plan.system.hostname = "plan-host";
    configured_kernel_plan.system.paper_size = "A4";
    const fs::path build_config_path = configured_kernel_root / "distro.toml";
    {
        std::ofstream build_config(build_config_path);
        build_config << "[system]\n"
                     << "hostname = \"test-kernel-host\"\n"
                     << "timezone = \"Test/Zone\"\n"
                     << "locale = \"en_US.UTF-8\"\n"
                     << "keymap = \"uk\"\n"
                     << "paper_size = \"letter\"\n"
                     << "kernel_config = \"" << host_kernel_config.string() << "\"\n"
                     << "root_device = \"/dev/test-root\"\n"
                     << "root_fstype = \"xfs\"\n";
    }
    const auto build_config = alfs::core::DistroConfig::load_from_file(build_config_path.string());
    build_config.apply_system_overrides(configured_kernel_plan.system);
    require(configured_kernel_plan.system.paper_size == "A4",
            "Build-time system overrides should not change plan-time paper size");
    require(configured_kernel_plan.system.hostname == "test-kernel-host",
            "Explicit build-time hostname should override the plan value");
    configured_kernel_plan.distro_name = "Test Distro";
    const bool configured_kernel_succeeded =
        run_plan(configured_kernel_root, configured_kernel_plan);
    require(configured_kernel_succeeded,
            "Kernel .config should be copied and normalized with olddefconfig");

    std::ifstream kernel_events_file(configured_kernel_rootfs / "kernel-events");
    const std::string kernel_events((std::istreambuf_iterator<char>(kernel_events_file)),
                                    std::istreambuf_iterator<char>());
    require(kernel_events.starts_with("mrproper:system-config-ready\n"),
            "Chapter 9-10 files should exist before the kernel starts");
    require(kernel_events.find("olddefconfig:CONFIG_TEST_SETTING=y\n") != std::string::npos,
            "The provided kernel config should be copied after mrproper");
    require(kernel_events.find("olddefconfig:") < kernel_events.find("build:"),
            "olddefconfig should run before the kernel build");
    require(!fs::exists(configured_kernel_sources / "linux-configured"),
            "The configured kernel source tree should be cleaned after success");

    const fs::path configured_etc = configured_kernel_rootfs / "etc";
    auto read_system_file = [&](const std::string &name)
    {
        std::ifstream input(configured_etc / name);
        return std::string((std::istreambuf_iterator<char>(input)),
                           std::istreambuf_iterator<char>());
    };
    require(read_system_file("hostname") == "test-kernel-host\n",
            "System setup should generate the configured hostname");
    require(read_system_file("hosts") == "127.0.0.1 localhost\n"
                                         "127.0.1.1 test-kernel-host\n"
                                         "::1 localhost\n",
            "System setup should generate hosts entries for the configured hostname");
    require(read_system_file("locale.conf") == "LANG=en_US.UTF-8\n",
            "System setup should generate the configured locale");
    require(read_system_file("vconsole.conf") == "KEYMAP=uk\n",
            "System setup should generate the configured keymap");
    require(read_system_file("os-release").find("Test Distro (lfs)") != std::string::npos &&
                read_system_file("lsb-release").find("Test Distro") != std::string::npos,
            "System release files should use the plan distribution and profile");
    require(fs::is_regular_file(configured_etc / "shells") &&
                fs::is_regular_file(configured_etc / "inputrc"),
            "System setup should provide default shells and inputrc files");
    const std::string fstab = read_system_file("fstab");
    require(fstab.find("/dev/test-root  /         xfs") != std::string::npos &&
                fstab.find("devtmpfs        /dev") != std::string::npos,
            "System setup should configure the root and standard filesystems in fstab");
    require(fs::is_symlink(configured_etc / "localtime") &&
                fs::read_symlink(configured_etc / "localtime") ==
                    fs::path("/usr/share/zoneinfo/Test/Zone"),
            "System setup should link localtime to an installed zoneinfo file");
    {
        std::ifstream state_file(configured_kernel_root / "logs" / "build-state.json");
        nlohmann::json state;
        state_file >> state;
        require(state["version"] == 8 && state["system_config_completed"] == true,
                "Checkpoint v7 should persist completed system configuration");
    }

    const fs::path network_root = temp_root / "systemd-network";
    const fs::path network_rootfs = network_root / "rootfs";
    const fs::path network_directory = network_rootfs / "etc" / "systemd" / "network";
    fs::create_directories(network_directory);
    {
        std::ofstream example_network(network_directory / "10-eth-static.network");
        example_network << "[Match]\n"
                        << "Name=<network-device-name>\n"
                        << "[Network]\n"
                        << "Address=192.168.0.2/24\n"
                        << "Gateway=192.168.0.1\n"
                        << "DNS=192.168.0.1\n";
        std::ofstream custom_network(network_directory / "50-custom.network");
        custom_network << "[Match]\n"
                       << "Name=custom0\n"
                       << "[Network]\n"
                       << "Address=10.0.0.2/24\n";
        std::ofstream example_resolv(network_rootfs / "etc" / "resolv.conf");
        example_resolv << "domain <Your Domain Name>\n"
                       << "nameserver 192.168.0.1\n"
                       << "nameserver <IP address of your secondary nameserver>\n";
    }
    const fs::path network_fstab = network_root / "custom-fstab";
    {
        std::ofstream custom_fstab(network_fstab);
        custom_fstab << "UUID=1234 / ext4 defaults 1 1\n";
    }
    alfs::core::PackageNode network_kernel;
    network_kernel.node_id = "lfs:ch-bootable-kernel";
    network_kernel.xml_id = "ch-bootable-kernel";
    network_kernel.name = "Network configuration trigger";
    network_kernel.context = alfs::core::ExecContext::HostCrossUser;
    network_kernel.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
    auto network_plan = make_plan(network_kernel);
    network_plan.system.network_device = "enp0s3";
    // Values that contain the book's own example addresses: each must be
    // replaced once, never again inside an earlier replacement.
    network_plan.system.ip_address = "192.168.0.20";
    network_plan.system.gateway = "192.168.0.254";
    network_plan.system.dns_server = "192.168.0.10";
    network_plan.distro_name = "Net `$x` \\ Distro";
    network_plan.system.secondary_dns_server = "9.9.9.9";
    network_plan.system.domain_name = "localdomain";
    network_plan.system.console_font = "Lat2-Terminus16";
    network_plan.system.console_loglevel = 4;
    network_plan.system.fstab_file = network_fstab.string();
    require(run_plan(network_root, network_plan),
            "Systemd kernel setup should apply network placeholder overrides");
    {
        std::ifstream configured_network(network_directory / "10-eth-static.network");
        const std::string contents((std::istreambuf_iterator<char>(configured_network)),
                                   std::istreambuf_iterator<char>());
        require(contents.find("Name=enp0s3") != std::string::npos &&
                    contents.find("Address=192.168.0.20/24\n") != std::string::npos &&
                    contents.find("Gateway=192.168.0.254\n") != std::string::npos,
                "Network interface, address, and gateway placeholders should be replaced");
        require(contents.find("DNS=192.168.0.10\nDNS=9.9.9.9\n") != std::string::npos,
                "The example DNS line should list the primary and secondary servers");
        std::ifstream untouched_network(network_directory / "50-custom.network");
        const std::string custom_contents((std::istreambuf_iterator<char>(untouched_network)),
                                          std::istreambuf_iterator<char>());
        require(custom_contents == "[Match]\nName=custom0\n[Network]\nAddress=10.0.0.2/24\n",
                "Network files without standard placeholders should remain unchanged");
        std::ifstream configured_resolv(network_rootfs / "etc" / "resolv.conf");
        const std::string resolv_contents((std::istreambuf_iterator<char>(configured_resolv)),
                                          std::istreambuf_iterator<char>());
        require(resolv_contents ==
                    "domain localdomain\nnameserver 192.168.0.10\nnameserver 9.9.9.9\n",
                "DNS placeholders should be replaced in /etc/resolv.conf");
        const auto read_etc = [&](const fs::path &relative)
        {
            std::ifstream input(network_rootfs / "etc" / relative);
            return std::string((std::istreambuf_iterator<char>(input)),
                               std::istreambuf_iterator<char>());
        };
        require(read_etc("systemd/resolved.conf.d/50-alfs-dns.conf") ==
                    "[Resolve]\nDNS=192.168.0.10 9.9.9.9\nDomains=localdomain\n",
                "systemd targets should get a resolved drop-in with both DNS servers");
        // os-release values follow shell double-quote rules.
        require(read_etc("os-release").find("NAME=\"Net \\`\\$x\\` \\\\ Distro\"\n") !=
                    std::string::npos,
                "os-release should escape $, `, and \\ in quoted values");
        require(read_etc("vconsole.conf") == "KEYMAP=us\nFONT=Lat2-Terminus16\n",
                "vconsole.conf should name the configured console font");
        require(read_etc("sysctl.d/50-alfs-console-loglevel.conf") == "kernel.printk = 4 4 1 7\n",
                "systemd targets should set the console log level through sysctl");
        require(read_etc("fstab") == "UUID=1234 / ext4 defaults 1 1\n",
                "A configured fstab file should replace the generated /etc/fstab");
        require(!fs::exists(network_rootfs / "etc" / "sysconfig" / "console"),
                "systemd targets should not get the SysV console file");
    }

    // A static IPv6 address without a prefix gets /64, not /24.
    {
        const fs::path ipv6_root = temp_root / "systemd-ipv6";
        fs::create_directories(ipv6_root / "rootfs" / "etc");
        auto ipv6_plan = make_plan(network_kernel);
        ipv6_plan.system.network_mode = "static";
        ipv6_plan.system.ip_address = "fd00::5";
        ipv6_plan.system.fstab_file = network_fstab.string();
        require(run_plan(ipv6_root, ipv6_plan), "A static IPv6 network should be configured");
        std::ifstream network(ipv6_root / "rootfs/etc/systemd/network/10-eth-static.network");
        const std::string contents((std::istreambuf_iterator<char>(network)),
                                   std::istreambuf_iterator<char>());
        require(contents.find("Address=fd00::5/64\n") != std::string::npos,
                "An IPv6 address without a prefix should get /64");
    }

    const fs::path sysv_root = temp_root / "sysv-system";
    const fs::path sysv_rootfs = sysv_root / "rootfs";
    auto sysv_plan = make_plan(network_kernel);
    sysv_plan.init_system = "sysv";
    sysv_plan.system.locale = "hu_HU.UTF-8";
    sysv_plan.system.keymap = "hu";
    sysv_plan.system.dns_server = "1.1.1.1";
    sysv_plan.system.secondary_dns_server = "9.9.9.9";
    sysv_plan.system.console_font = "lat2-16";
    sysv_plan.system.console_loglevel = 3;
    require(run_plan(sysv_root, sysv_plan), "SysV kernel setup should write system files");
    {
        const auto read_etc = [&](const fs::path &relative)
        {
            std::ifstream input(sysv_rootfs / "etc" / relative);
            return std::string((std::istreambuf_iterator<char>(input)),
                               std::istreambuf_iterator<char>());
        };
        require(read_etc("sysconfig/console") ==
                    "UNICODE=\"1\"\nKEYMAP=\"hu\"\nFONT=\"lat2-16\"\nLOGLEVEL=\"3\"\n",
                "SysV targets should get keymap, font, and log level in sysconfig/console");
        require(read_etc("resolv.conf") == "nameserver 1.1.1.1\nnameserver 9.9.9.9\n",
                "SysV targets should get a static resolv.conf with both DNS servers");
        require(!fs::exists(sysv_rootfs / "etc" / "systemd"),
                "SysV targets should not get systemd drop-ins");
    }

    {
        // A keymap is sourced by the SysV console script: no shell syntax.
        auto injected = sysv_plan;
        injected.system.keymap = "us\"; touch /pwned; \"";
        bool refused = false;
        try
        {
            refused = !run_plan(temp_root / "bad-keymap", injected);
        }
        catch (const std::runtime_error &)
        {
            refused = true;
        }
        require(refused && !fs::exists(temp_root / "bad-keymap" / "rootfs" / "etc" / "sysconfig" /
                                       "console"),
                "A keymap with shell syntax is refused");

        // An etc/fstab symbolic link is replaced, never written through.
        const fs::path link_root = temp_root / "fstab-link";
        const fs::path victim = temp_root / "host-fstab";
        std::ofstream(victim) << "host\n";
        fs::create_directories(link_root / "rootfs" / "etc");
        fs::create_symlink(victim, link_root / "rootfs" / "etc" / "fstab");
        auto linked = sysv_plan;
        linked.system.fstab_file = network_fstab.string();
        require(run_plan(link_root, linked), "A build with an fstab link in the rootfs works");
        std::ifstream victim_input(victim);
        const std::string victim_text((std::istreambuf_iterator<char>(victim_input)), {});
        require(victim_text == "host\n" && !fs::is_symlink(link_root / "rootfs" / "etc" / "fstab"),
                "The configured fstab replaces the link instead of the host file");

        // A link at an intermediate directory (etc itself) must not lead the
        // copy, or any other target file, onto the host.
        const fs::path etc_link_root = temp_root / "fstab-etc-link";
        const fs::path etc_outside = etc_link_root / "outside";
        const fs::path etc_inside = etc_link_root / "rootfs" / etc_outside.relative_path();
        fs::create_directories(etc_outside);
        // The same path inside the rootfs: the link means that one, not the host one.
        fs::create_directories(etc_inside);
        std::ofstream(etc_outside / "fstab") << "host\n";
        fs::create_symlink(etc_outside, etc_link_root / "rootfs" / "etc");
        auto etc_linked = sysv_plan;
        etc_linked.system.fstab_file = network_fstab.string();
        require(run_plan(etc_link_root, etc_linked),
                "A build with an etc link in the rootfs works");
        require(read_text(etc_outside / "fstab") == "host\n",
                "The host fstab must stay untouched through the etc link");
        require(!fs::exists(etc_outside / "hostname") && !fs::exists(etc_outside / "localtime"),
                "Nothing may be written onto the host through the etc link");
        require(read_text(etc_inside / "fstab") == "UUID=1234 / ext4 defaults 1 1\n",
                "The configured fstab should land inside the rootfs");
        require(fs::is_regular_file(etc_inside / "hostname"),
                "The other system files should land inside the rootfs too");
    }

    // Network modes: DHCP and static files for both init systems.
    const auto run_network_mode =
        [&](const std::string &label, const std::string &init_system, const std::string &mode)
    {
        const fs::path root = temp_root / ("network-" + label);
        auto plan = make_plan(network_kernel);
        plan.init_system = init_system;
        plan.system.network_mode = mode;
        plan.system.dns_server = "1.1.1.1";
        if (mode == "static")
        {
            plan.system.network_device = "enp1s0";
            plan.system.ip_address = "10.0.0.5";
            plan.system.gateway = "10.0.0.1";
            plan.system.secondary_dns_server = "9.9.9.9";
            plan.system.domain_name = "lan";
        }
        require(run_plan(root, plan), "Network mode setup should succeed");
        return root / "rootfs" / "etc";
    };
    const auto read_text = [](const fs::path &path)
    {
        std::ifstream input(path);
        return std::string((std::istreambuf_iterator<char>(input)),
                           std::istreambuf_iterator<char>());
    };
    {
        const fs::path etc = run_network_mode("systemd-dhcp", "systemd", "dhcp");
        require(read_text(etc / "systemd/network/10-eth-dhcp.network") ==
                    "[Match]\nName=en* eth*\n\n[Network]\nDHCP=ipv4\n\n[DHCPv4]\nUseDomains=true\n",
                "systemd DHCP should match every wired interface without a device name");
        require(!fs::exists(etc / "systemd/resolved.conf.d/50-alfs-dns.conf"),
                "DHCP mode should leave DNS to the DHCP server");
    }
    {
        const fs::path etc = run_network_mode("systemd-static", "systemd", "static");
        require(read_text(etc / "systemd/network/10-eth-static.network") ==
                    "[Match]\nName=enp1s0\n\n[Network]\nAddress=10.0.0.5/24\nGateway=10.0.0.1\n"
                    "DNS=1.1.1.1\nDNS=9.9.9.9\nDomains=lan\n",
                "systemd static networking should list the address, gateway, and DNS servers");
    }
    {
        const fs::path etc = run_network_mode("sysv-dhcp", "sysv", "dhcp");
        require(read_text(etc / "sysconfig/ifconfig.eth0") ==
                    "ONBOOT=yes\nIFACE=eth0\nSERVICE=\"dhcpcd\"\nDHCP_START=\"-b -q\"\n"
                    "DHCP_STOP=\"-k\"\n",
                "SysV DHCP should use the dhcpcd service on eth0 by default");
        require(!fs::exists(etc / "resolv.conf"), "SysV DHCP should leave resolv.conf to dhcpcd");
    }
    {
        const fs::path etc = run_network_mode("sysv-static", "sysv", "static");
        require(read_text(etc / "sysconfig/ifconfig.enp1s0") ==
                    "ONBOOT=yes\nIFACE=enp1s0\nSERVICE=ipv4-static\nIP=10.0.0.5\n"
                    "GATEWAY=10.0.0.1\nPREFIX=24\n",
                "SysV static networking should write an ipv4-static interface file");
        require(read_text(etc / "resolv.conf") ==
                    "domain lan\nnameserver 1.1.1.1\nnameserver 9.9.9.9\n",
                "SysV static networking should write resolv.conf");
    }

    {
        alfs::core::PackageNode kernel;
        kernel.node_id = "lfs:ch-bootable-kernel";
        kernel.name = "Linux-7.3.6";
        alfs::core::PackageNode headers;
        headers.node_id = "lfs:ch-tools-linux-headers";
        headers.name = "Linux-7.3.6 API Headers";
        for (const char *entry :
             {"linux", "Linux-7.3.6", "ch-bootable-kernel", "LFS:CH-BOOTABLE-KERNEL"})
        {
            require(alfs::runner::keep_entry_matches(entry, kernel),
                    "keep_build_trees entry should match the kernel by ID or name");
        }
        require(!alfs::runner::keep_entry_matches("linux", headers) &&
                    !alfs::runner::keep_entry_matches("lin", kernel),
                "keep_build_trees entries should not match other or partial names");
    }

    const fs::path keep_root = temp_root / "keep-tree";
    const fs::path keep_rootfs = keep_root / "rootfs";
    test_helpers::prepare_chroot_bash(keep_rootfs);
    const fs::path keep_sources = keep_rootfs / "sources";
    fs::create_directories(keep_sources);
    create_source_archive(keep_sources, "linux-keep", "linux-keep.tar.gz", "-czf");
    const fs::path keep_modules = keep_rootfs / "usr" / "lib" / "modules" / "9.9";
    fs::create_directories(keep_modules);
    fs::create_symlink("/sources/linux-keep", keep_modules / "build");
    fs::create_symlink("/somewhere/else", keep_modules / "source");
    alfs::core::PackageNode kept_package;
    kept_package.node_id = "blfs:linux-tree";
    kept_package.xml_id = "linux-tree";
    kept_package.name = "Linux";
    kept_package.context = alfs::core::ExecContext::ChrootRoot;
    kept_package.artifacts.push_back({"", "linux-keep.tar.gz", "", "", false});
    kept_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"printf 'built\\n' > built.o"}, false});
    alfs::runner::BuildOptions keep_options;
    keep_options.allow_file_urls = true; // local fixtures
    keep_options.keep_build_trees = {"LINUX", "missing-package"};
    const std::ostringstream keep_errors;
    std::streambuf *original_errors = std::cerr.rdbuf(keep_errors.rdbuf());
    const bool keep_succeeded =
        run_plan_with_options(keep_root, make_plan(kept_package), keep_options);
    std::cerr.rdbuf(original_errors);
    require(keep_succeeded, "A package with a kept build tree should build");
    require(keep_errors.str().find("'missing-package' matches no package") != std::string::npos,
            "keep_build_trees entries outside the plan should be reported");
    require(!fs::exists(keep_sources / "linux-keep") &&
                fs::is_regular_file(keep_rootfs / "usr" / "src" / "linux-keep" / "built.o"),
            "The built tree should move to /usr/src instead of being deleted");
    require(fs::read_symlink(keep_modules / "build") == fs::path("/usr/src/linux-keep"),
            "Module build links into the kept tree should be repointed");
    require(fs::read_symlink(keep_modules / "source") == fs::path("/somewhere/else"),
            "Unrelated module links should stay unchanged");

    alfs::runner::BuildOptions kernel_dry_run_options;
    kernel_dry_run_options.allow_file_urls = true; // local fixtures
    kernel_dry_run_options.rootfs_dir = temp_root / "kernel-dry-run" / "rootfs";
    kernel_dry_run_options.sources_dir = kernel_dry_run_options.rootfs_dir / "sources";
    kernel_dry_run_options.log_dir = temp_root / "kernel-dry-run" / "logs";
    kernel_dry_run_options.output_file = temp_root / "kernel-dry-run" / "rootfs.tar.zst";
    kernel_dry_run_options.dry_run = true;
    alfs::runner::Executor kernel_dry_run_executor(kernel_dry_run_options);
    const std::ostringstream kernel_dry_run_output;
    std::streambuf *kernel_original_output = std::cout.rdbuf(kernel_dry_run_output.rdbuf());
    const bool kernel_dry_run_succeeded =
        kernel_dry_run_executor.execute_plan(configured_kernel_plan);
    std::cout.rdbuf(kernel_original_output);
    require(kernel_dry_run_succeeded, "Kernel configuration dry-run should complete");
    require(!fs::exists(kernel_dry_run_options.log_dir),
            "Dry-run must not create log directories or package log files");
    const std::string kernel_dry_run_text = kernel_dry_run_output.str();
    const size_t mrproper_log = kernel_dry_run_text.find("$ make mrproper");
    const size_t kernel_config_log = kernel_dry_run_text.find("[DRY-RUN KERNEL-CONFIG]");
    const size_t make_log = kernel_dry_run_text.find("$ make\n", mrproper_log);
    require(mrproper_log != std::string::npos && kernel_config_log > mrproper_log &&
                make_log > kernel_config_log,
            "Dry-run should show kernel config handling after mrproper and before make");

    const fs::path default_kernel_root = temp_root / "default-kernel";
    const fs::path default_kernel_rootfs = default_kernel_root / "rootfs";
    test_helpers::prepare_chroot_bash(default_kernel_rootfs);
    {
        std::ofstream custom_hostname(default_kernel_rootfs / "etc" / "hostname");
        custom_hostname << "customized-host\n";
    }
    create_mock_make(default_kernel_rootfs);
    const fs::path default_kernel_sources = default_kernel_rootfs / "sources";
    fs::create_directories(default_kernel_sources);
    create_source_archive(default_kernel_sources, "linux-default", "linux-default.tar.gz", "-czf");
    auto default_kernel = configured_kernel;
    default_kernel.node_id = "lfs:ch-bootable-kernel";
    default_kernel.artifacts = {{"", "linux-default.tar.gz", "", "", false}};
    auto default_kernel_plan = make_plan(default_kernel);
    const bool default_kernel_succeeded = run_plan(default_kernel_root, default_kernel_plan);
    require(default_kernel_succeeded,
            "Kernel builds without a custom config should run make defconfig");
    std::ifstream default_kernel_events_file(default_kernel_rootfs / "kernel-events");
    const std::string default_kernel_events(
        (std::istreambuf_iterator<char>(default_kernel_events_file)),
        std::istreambuf_iterator<char>());
    require(default_kernel_events.find("defconfig\n") != std::string::npos &&
                default_kernel_events.find("olddefconfig") == std::string::npos,
            "Kernel builds without a custom config should use make defconfig");
    {
        std::ifstream custom_hostname(default_kernel_rootfs / "etc" / "hostname");
        std::string hostname;
        std::getline(custom_hostname, hostname);
        require(hostname == "customized-host",
                "Existing customized system files should not be overwritten");
    }

    auto invalid_kernel_plan = make_plan(make_host_package("test:invalid-kernel-config"));
    invalid_kernel_plan.system.kernel_config = (temp_root / "missing-kernel.config").string();
    bool missing_kernel_config_rejected = false;
    try
    {
        (void)run_plan(temp_root / "invalid-kernel-config", invalid_kernel_plan);
    }
    catch (const std::runtime_error &)
    {
        missing_kernel_config_rejected = true;
    }
    require(missing_kernel_config_rejected,
            "A configured kernel .config path must be validated before build execution");

    const fs::path multi_archive_root = temp_root / "multi-primary-archive";
    const fs::path multi_archive_sources = multi_archive_root / "rootfs" / "sources";
    fs::create_directories(multi_archive_sources);
    create_source_archive(multi_archive_sources, "main-package-1.0", "main-package-1.0.tar.gz",
                          "-czf");
    create_source_archive(multi_archive_sources, "data-submodule", "data-submodule-1.0.tar.gz",
                          "-czf");
    auto multi_archive_package = make_host_package("test:main-package");
    multi_archive_package.xml_id = "main-package";
    multi_archive_package.artifacts = {{"", "data-submodule-1.0.tar.gz", "", "", false},
                                       {"", "main-package-1.0.tar.gz", "", "", false}};
    multi_archive_package.steps.push_back(
        {alfs::core::CommandRole::Build, {"pwd > \"$LFS/multi-primary-workdir\""}, false});
    require(run_plan(multi_archive_root, multi_archive_package),
            "Multi-archive package should build");
    std::ifstream multi_workdir_file(multi_archive_root / "rootfs" / "multi-primary-workdir");
    std::string multi_workdir;
    std::getline(multi_workdir_file, multi_workdir);
    require(multi_workdir == (multi_archive_sources / "main-package-1.0").string(),
            "Primary archive should match package XML ID instead of artifact order");

    const fs::path optimization_root = temp_root / "optimization-flags";
    const fs::path optimization_blacklist = optimization_root / "opt_blacklist.toml";
    fs::create_directories(optimization_root);
    {
        std::ofstream blacklist(optimization_blacklist);
        blacklist << "packages = [\"ch-system-glibc\"]\n";
    }
    auto optimization_host = make_host_package("test:optimization-host");
    optimization_host.steps.push_back(
        {alfs::core::CommandRole::Build,
         {"if [[ -v CFLAGS || -v CXXFLAGS || -v LDFLAGS || -v RUSTFLAGS ]]; "
          "then exit 31; fi"},
         false});
    auto optimization_plan = make_plan(optimization_host);
    alfs::core::PackageNode blacklisted_package;
    blacklisted_package.node_id = "lfs:ch-system-glibc";
    blacklisted_package.xml_id = "ch-system-glibc";
    blacklisted_package.name = "glibc";
    blacklisted_package.context = alfs::core::ExecContext::ChrootRoot;
    blacklisted_package.steps.push_back(
        {alfs::core::CommandRole::Build,
         {"if [[ -v CFLAGS || -v CXXFLAGS || -v LDFLAGS || -v RUSTFLAGS ]]; "
          "then exit 32; fi"},
         false});
    optimization_plan.execution_order.push_back(blacklisted_package.node_id);
    optimization_plan.nodes.emplace(blacklisted_package.node_id, blacklisted_package);
    alfs::core::PackageNode optimized_package;
    optimized_package.node_id = "test:optimization-target";
    optimized_package.xml_id = "optimization-target";
    optimized_package.name = "optimization-target";
    optimized_package.context = alfs::core::ExecContext::ChrootRoot;
    optimized_package.steps.push_back(
        {alfs::core::CommandRole::Build,
         {"test \"$CFLAGS\" = '-O3 -pipe -march=native' && "
          "test \"$CXXFLAGS\" = '-O3 -pipe -march=native' && "
          "test \"$LDFLAGS\" = '-Wl,-O1,--as-needed' && "
          "test \"$RUSTFLAGS\" = '-C target-cpu=native -C opt-level=3'"},
         false});
    optimization_plan.execution_order.push_back(optimized_package.node_id);
    optimization_plan.nodes.emplace(optimized_package.node_id, optimized_package);

    alfs::runner::BuildOptions optimization_options;
    optimization_options.allow_file_urls = true; // local fixtures
    optimization_options.cflags = "-O3 -pipe -march=native";
    optimization_options.cxxflags = "-O3 -pipe -march=native";
    optimization_options.ldflags = "-Wl,-O1,--as-needed";
    optimization_options.rustflags = "-C target-cpu=native -C opt-level=3";
    optimization_options.opt_blacklist_path = optimization_blacklist;
    test_helpers::prepare_chroot_bash(optimization_root / "build" / "rootfs");
    require(
        run_plan_with_options(optimization_root / "build", optimization_plan, optimization_options),
        "Optimization flags should be absent for host and blacklisted builds and exported to "
        "eligible chroot builds");

    test_optional_debug_symbol_stripping(temp_root);
    test_strip_skips_linker_scripts_and_refreshes_manifests(temp_root);
    test_temp_system_snapshot_after_chroot_setup(temp_root);
    test_zero_byte_sources(temp_root);
    test_flat_zip_source(temp_root);
    test_package_job_environment(temp_root);
    test_build_tree_placement(temp_root);
    test_mirror_redirect_retries(temp_root);
    test_download_schemes(temp_root);
    test_unverified_source_warning(temp_root);
    test_rejected_download_content(temp_root);

    fs::remove_all(temp_root);
    std::cout << "Source artifact lifecycle test passed!\n";
    return 0;
}
