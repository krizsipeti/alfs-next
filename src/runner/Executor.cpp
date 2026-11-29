#include "alfs/runner/Executor.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/parser/HostRequirements.hpp"
#include <openssl/evp.h>
#include <array>
#include <chrono>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace alfs::runner
{
    namespace
    {
        using ResumeUnit = std::pair<std::string, std::string>;

        struct BuildProgress
        {
            std::vector<std::string> completed_nodes;
            std::vector<ResumeUnit> completed_units;
            bool host_requirements_passed = false;
        };

        std::string fingerprint_json(const nlohmann::json &value)
        {
            const std::string serialized = value.dump();
            std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
            unsigned int digest_size = 0;
            if (EVP_Digest(serialized.data(), serialized.size(), digest.data(), &digest_size,
                           EVP_sha256(), nullptr) != 1)
            {
                throw std::runtime_error("Unable to calculate build plan fingerprint.");
            }

            std::ostringstream result;
            result << std::hex << std::setfill('0');
            for (unsigned int i = 0; i < digest_size; ++i)
                result << std::setw(2) << static_cast<unsigned int>(digest[i]);
            return result.str();
        }

        std::string plan_fingerprint(const core::BuildPlan &plan)
        {
            return fingerprint_json(nlohmann::json(plan));
        }

        std::string legacy_plan_fingerprint(const core::BuildPlan &plan)
        {
            nlohmann::json serialized_plan = plan;
            for (auto &[node_id, node] : serialized_plan["nodes"].items())
            {
                (void)node_id;
                for (auto &step : node["steps"])
                    step.erase("resume_unit");
            }
            return fingerprint_json(serialized_plan);
        }

        BuildProgress load_build_progress(
            const std::filesystem::path &checkpoint_path,
            const std::string &fingerprint,
            const std::string &legacy_fingerprint,
            const std::filesystem::path &rootfs,
            const std::filesystem::path &sources,
            bool run_tests,
            const core::BuildPlan &plan)
        {
            if (!std::filesystem::exists(checkpoint_path))
                return {};

            std::ifstream input(checkpoint_path);
            if (!input)
                throw std::runtime_error("Cannot read build checkpoint: " + checkpoint_path.string());

            nlohmann::json checkpoint;
            input >> checkpoint;
            const int version = checkpoint.at("version").get<int>();
            if (version < 1 || version > 3)
                throw std::runtime_error("Unsupported build checkpoint version in " + checkpoint_path.string());
            const std::string checkpoint_fingerprint =
                checkpoint.at("plan_fingerprint").get<std::string>();
            if (checkpoint_fingerprint != fingerprint &&
                (version != 1 || checkpoint_fingerprint != legacy_fingerprint))
                throw std::runtime_error("Build checkpoint does not match the current plan.");
            if (checkpoint.at("rootfs").get<std::string>() != rootfs.string())
                throw std::runtime_error("Build checkpoint belongs to a different root filesystem.");
            if (checkpoint.contains("sources") &&
                checkpoint.at("sources").get<std::string>() != sources.string())
                throw std::runtime_error("Build checkpoint belongs to a different sources directory.");
            if (!checkpoint.contains("sources") && sources != rootfs / "sources")
                throw std::runtime_error("Legacy build checkpoint cannot verify the sources directory.");
            if (checkpoint.contains("run_tests") &&
                checkpoint.at("run_tests").get<bool>() != run_tests)
                throw std::runtime_error("Build checkpoint was created with a different test-suite setting.");
            if (!checkpoint.contains("run_tests") && run_tests)
                throw std::runtime_error("Legacy build checkpoint cannot verify the test-suite setting.");

            BuildProgress progress;
            progress.completed_nodes = checkpoint.at("completed_nodes").get<std::vector<std::string>>();
            if (version >= 3)
                progress.host_requirements_passed =
                    checkpoint.at("host_requirements_passed").get<bool>();
            if (progress.completed_nodes.size() > plan.execution_order.size())
                throw std::runtime_error("Build checkpoint contains more completed nodes than the current plan.");
            for (size_t i = 0; i < progress.completed_nodes.size(); ++i)
            {
                if (progress.completed_nodes[i] != plan.execution_order[i])
                    throw std::runtime_error("Build checkpoint is not a valid completed prefix of the current plan.");
            }

            if (version >= 2)
            {
                for (const auto &unit : checkpoint.at("completed_units"))
                {
                    progress.completed_units.emplace_back(
                        unit.at("node_id").get<std::string>(),
                        unit.at("unit_id").get<std::string>());
                }
            }

            if (!progress.completed_units.empty())
            {
                if (progress.completed_nodes.size() == plan.execution_order.size())
                    throw std::runtime_error("Build checkpoint has package progress after all nodes completed.");

                const std::string &node_id = plan.execution_order[progress.completed_nodes.size()];
                std::vector<ResumeUnit> expected_units;
                for (const auto &step : plan.nodes.at(node_id).steps)
                {
                    if (!step.resume_unit.empty())
                        expected_units.emplace_back(node_id, step.resume_unit);
                }
                if (progress.completed_units.size() > expected_units.size())
                    throw std::runtime_error("Build checkpoint contains unknown package progress.");
                for (size_t i = 0; i < progress.completed_units.size(); ++i)
                {
                    if (progress.completed_units[i] != expected_units[i])
                        throw std::runtime_error("Build checkpoint package progress does not match the current plan.");
                }
            }
            return progress;
        }

        void save_build_progress(
            const std::filesystem::path &checkpoint_path,
            const std::string &fingerprint,
            const std::filesystem::path &rootfs,
            const std::filesystem::path &sources,
            bool run_tests,
            const BuildProgress &progress)
        {
            const auto temporary_path =
                checkpoint_path.string() + ".tmp-" + std::to_string(static_cast<long long>(getpid()));
            std::ofstream output(temporary_path, std::ios::trunc);
            if (!output)
                throw std::runtime_error("Cannot write build checkpoint: " + temporary_path);

            nlohmann::json checkpoint = {
                {"version", 3},
                {"plan_fingerprint", fingerprint},
                {"rootfs", rootfs.string()},
                {"sources", sources.string()},
                {"run_tests", run_tests},
                {"host_requirements_passed", progress.host_requirements_passed},
                {"completed_nodes", progress.completed_nodes},
                {"completed_units", nlohmann::json::array()}};
            for (const auto &[node_id, unit_id] : progress.completed_units)
            {
                checkpoint["completed_units"].push_back({
                    {"node_id", node_id},
                    {"unit_id", unit_id}});
            }
            output << checkpoint.dump(2) << '\n';
            output.close();
            if (!output)
            {
                std::error_code ec;
                std::filesystem::remove(temporary_path, ec);
                throw std::runtime_error("Failed while writing build checkpoint: " + temporary_path);
            }

            std::error_code ec;
            std::filesystem::rename(temporary_path, checkpoint_path, ec);
            if (ec)
            {
                std::error_code cleanup_error;
                std::filesystem::remove(temporary_path, cleanup_error);
                throw std::runtime_error("Unable to update build checkpoint: " + ec.message());
            }
        }

        int run_command(const std::vector<std::string> &args)
        {
            pid_t pid = fork();
            if (pid < 0)
                throw std::runtime_error("Unable to start artifact exporter.");
            if (pid == 0)
            {
                std::vector<char *> argv;
                argv.reserve(args.size() + 1);
                for (const auto &arg : args)
                    argv.push_back(const_cast<char *>(arg.c_str()));
                argv.push_back(nullptr);
                execvp(argv.front(), argv.data());
                std::perror("tar");
                _exit(127);
            }

            int status = 0;
            while (waitpid(pid, &status, 0) < 0)
            {
                if (errno != EINTR)
                    throw std::runtime_error("Unable to wait for artifact exporter.");
            }
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
        }

        void export_rootfs(const core::BuildPlan &plan,
                           const std::filesystem::path &rootfs,
                           const std::filesystem::path &output_file)
        {
            namespace fs = std::filesystem;
            fs::create_directories(output_file.parent_path());
            const fs::path canonical_rootfs = fs::weakly_canonical(rootfs);
            const fs::path canonical_output = fs::weakly_canonical(output_file);
            const fs::path relative_output = canonical_output.lexically_relative(canonical_rootfs);
            if (relative_output.empty() || *relative_output.begin() != "..")
                throw std::runtime_error("Artifact output must be outside the target root filesystem.");

            const fs::path staging_dir =
                output_file.parent_path() /
                (".alfs-output-" + std::to_string(static_cast<long long>(getpid())));
            if (fs::exists(staging_dir))
                throw std::runtime_error("Temporary output path already exists: " + staging_dir.string());
            if (mkdir(staging_dir.c_str(), S_IRWXU) != 0)
                throw std::runtime_error("Unable to create temporary output directory: " +
                                         std::string(std::strerror(errno)));
            const fs::path metadata_path = staging_dir / "ALFS-BUILD.json";
            const nlohmann::json metadata = {
                {"schema_version", plan.schema_version},
                {"distribution", plan.distro_name},
                {"profile", plan.profile},
                {"target_arch", plan.target_arch},
                {"book_revisions", plan.book_revisions}};
            std::ofstream metadata_file(metadata_path);
            if (!metadata_file)
            {
                fs::remove_all(staging_dir);
                throw std::runtime_error("Unable to create build metadata for the artifact.");
            }
            metadata_file << metadata.dump(2) << '\n';
            metadata_file.close();
            if (!metadata_file)
            {
                fs::remove_all(staging_dir);
                throw std::runtime_error("Failed while writing build metadata for the artifact.");
            }

            const fs::path temporary_file = staging_dir / "rootfs.tar.zst";

            const int rc = run_command({
                "tar", "--zstd", "--numeric-owner", "--xattrs", "--acls",
                "--exclude=./sources", "-cpf", temporary_file.string(),
                "-C", rootfs.string(), ".",
                "-C", staging_dir.string(), "ALFS-BUILD.json"});
            if (rc != 0)
            {
                std::error_code ec;
                fs::remove_all(staging_dir, ec);
                throw std::runtime_error("Failed to create root filesystem archive (tar exit code " +
                                         std::to_string(rc) + ").");
            }
            if (!fs::is_regular_file(temporary_file) || fs::file_size(temporary_file) == 0)
            {
                std::error_code ec;
                fs::remove_all(staging_dir, ec);
                throw std::runtime_error("Root filesystem archive was not created correctly.");
            }
            std::error_code ec;
            fs::rename(temporary_file, output_file, ec);
            if (ec)
            {
                std::error_code cleanup_error;
                fs::remove_all(staging_dir, cleanup_error);
                throw std::runtime_error("Unable to move completed archive into place: " + ec.message());
            }
            fs::remove_all(staging_dir, ec);
            if (ec)
                throw std::runtime_error("Archive was created, but temporary output cleanup failed: " +
                                         ec.message());
        }
    } // namespace

    Executor::Executor(BuildOptions opts)
        : opts_(std::move(opts)), jail_(opts_.rootfs_dir)
    {
        opts_.rootfs_dir = std::filesystem::absolute(opts_.rootfs_dir).lexically_normal();
        if (opts_.sources_dir == std::filesystem::path("/mnt/lfs/sources") &&
            opts_.rootfs_dir != std::filesystem::path("/mnt/lfs"))
        {
            opts_.sources_dir = opts_.rootfs_dir / "sources";
        }
        opts_.sources_dir = std::filesystem::absolute(opts_.sources_dir).lexically_normal();
        opts_.output_file = std::filesystem::absolute(opts_.output_file).lexically_normal();
        opts_.log_dir = std::filesystem::absolute(opts_.log_dir).lexically_normal();
    }

    bool Executor::execute_plan(const core::BuildPlan &plan)
    {
        if (!core::is_supported_profile(plan.profile))
            throw std::runtime_error("Build plan contains unsupported profile '" + plan.profile + "'.");
        const std::string expected_host_book =
            core::profile_uses_mlfs_base(plan.profile) ? "mlfs" : "lfs";
        if (plan.host_requirements_book != expected_host_book ||
            plan.host_requirements_script.empty())
            throw std::runtime_error(
                "Build plan is missing the profile-matched host requirements script; regenerate the plan.");

        BuildProgress progress;
        const std::string fingerprint = plan_fingerprint(plan);
        const std::string legacy_fingerprint = legacy_plan_fingerprint(plan);
        const auto checkpoint_path = opts_.log_dir / "build-state.json";
        if (opts_.resume)
        {
            progress = load_build_progress(
                checkpoint_path, fingerprint, legacy_fingerprint,
                opts_.rootfs_dir, opts_.sources_dir,
                opts_.run_tests, plan);
        }

        if (progress.host_requirements_passed)
        {
            std::cout << "[SKIP]  Host requirements check already passed\n";
        }
        else
        {
            std::cout << "[CHECK] Running " << plan.host_requirements_book
                      << " host requirements script\n";
            const auto result =
                alfs::parser::HostRequirements::run_script(plan.host_requirements_script);
            std::cout << result.output;
            if (!result.passed)
            {
                std::cerr << "[ERROR] Host requirements check failed; build cannot continue\n";
                return false;
            }
            progress.host_requirements_passed = true;
        }

        if (!opts_.dry_run)
        {
            std::filesystem::create_directories(opts_.rootfs_dir);
            std::filesystem::create_directories(opts_.sources_dir);
            std::filesystem::create_directories(opts_.log_dir);
            save_build_progress(checkpoint_path, fingerprint, opts_.rootfs_dir, opts_.sources_dir,
                                opts_.run_tests, progress);
        }

        for (size_t node_index = 0; node_index < plan.execution_order.size(); ++node_index)
        {
            const auto &node_id = plan.execution_order[node_index];
            const auto &node = plan.nodes.at(node_id);
            if (node_index < progress.completed_nodes.size())
            {
                std::cout << "[SKIP]  " << node.node_id << " already completed\n";
                continue;
            }
            std::cout << "[BUILD] " << node.node_id << " (" << node.name << ")\n";
            const size_t resume_unit_count =
                node_index == progress.completed_nodes.size() ? progress.completed_units.size() : 0;
            size_t unit_index = 0;
            if (opts_.dry_run)
            {
                for (const auto &step : node.steps)
                {
                    if (!step.resume_unit.empty() && unit_index < resume_unit_count)
                    {
                        std::cout << "  [SKIP] " << step.resume_unit << " already completed\n";
                        ++unit_index;
                        continue;
                    }
                    for (const auto &cmd : step.commands)
                    {
                        std::cout << "  $ " << cmd << "\n";
                    }
                    if (!step.resume_unit.empty())
                        ++unit_index;
                }
                continue;
            }
            auto env = node.env_overrides;
            env["MAKEFLAGS"] = "-j" + std::to_string(opts_.jobs);
            if (node.context == core::ExecContext::ChrootRoot ||
                node.context == core::ExecContext::ChrootUnprivileged)
                env["LFS"] = "/";
            auto start = std::chrono::steady_clock::now();
            for (const auto &step : node.steps)
            {
                if (!step.resume_unit.empty() && unit_index < resume_unit_count)
                {
                    std::cout << "[SKIP]  " << node.node_id << "/" << step.resume_unit
                              << " already completed\n";
                    ++unit_index;
                    continue;
                }

                if (step.role == core::CommandRole::Test && !opts_.run_tests)
                {
                    if (step.resume_unit.empty())
                        continue;
                }
                else
                {
                    for (const auto &cmd : step.commands)
                    {
                        int rc = jail_.run_in_context(
                            node.context, cmd, env,
                            node.context == core::ExecContext::HostCrossUser
                                ? opts_.sources_dir
                                : std::filesystem::path("/sources"));
                        if (rc != 0 && !step.allow_failure)
                        {
                            std::cerr << "[ERROR] Package " << node.node_id
                                      << (step.resume_unit.empty() ? "" : " unit " + step.resume_unit)
                                      << " failed with exit code " << rc << "\n";
                            return false;
                        }
                    }
                }

                if (!step.resume_unit.empty())
                {
                    progress.completed_units.emplace_back(node_id, step.resume_unit);
                    ++unit_index;
                    save_build_progress(checkpoint_path, fingerprint, opts_.rootfs_dir,
                                        opts_.sources_dir, opts_.run_tests, progress);
                    std::cout << "[OK]    " << node.node_id << "/" << step.resume_unit
                              << " completed\n";
                }
            }
            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                                     std::chrono::steady_clock::now() - start)
                                     .count();
            std::cout << "[OK]    " << node.node_id << " finished in " << elapsed << "s\n";
            if (!opts_.dry_run)
            {
                progress.completed_nodes.push_back(node_id);
                progress.completed_units.clear();
                save_build_progress(checkpoint_path, fingerprint, opts_.rootfs_dir, opts_.sources_dir,
                                    opts_.run_tests, progress);
            }
        }
        if (!opts_.dry_run)
            export_rootfs(plan, opts_.rootfs_dir, opts_.output_file);
        return true;
    }
} // namespace alfs::runner
