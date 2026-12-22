/// @file test_source_trees.cpp
/// @brief Source trees: extraction, working directories, kept and placed build trees.

#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/BuildTreeKeeper.hpp"
#include "alfs/runner/BuildTreePlacement.hpp"
#include "alfs/runner/Executor.hpp"

#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

#include "TestBuildPlan.hpp"
#include "TestSupport.hpp"
#include "TestTempDir.hpp"
#include "test_chroot_environment.hpp"

namespace
{
namespace fs = std::filesystem;

using alfs::test::create_source_archive;
using alfs::test::make_host_package;
using alfs::test::make_plan;
using alfs::test::read_text;
using alfs::test::require;
using alfs::test::run_plan;
using alfs::test::run_plan_with_options;
using alfs::test::run_quiet;

/// @brief Extracts gzip and xz source archives and runs the commands in the source tree.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_archive_extraction(const fs::path &test_root)
{
    for (const auto &[suffix, compression] :
         {std::pair{".tar.gz", "-czf"}, std::pair{".tar.xz", "-cJf"}})
    {
        const std::string directory_name =
            suffix == std::string(".tar.gz") ? "gzip-source" : "xz-source";
        const fs::path case_root = test_root / directory_name;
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
}

/// @brief Builds from an archive when the path to the rootfs goes through a symbolic link.
///
/// @details libarchive refuses to extract through a link anywhere in the
/// destination path, so the executor resolves the links leading to the
/// rootfs (`/home -> var/home` on Fedora Atomic, a linked `/mnt/lfs`).
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_linked_rootfs_path(const fs::path &test_root)
{
    const fs::path real_root = test_root / "linked-target";
    const fs::path linked_root = test_root / "link-to-target";
    fs::create_directories(real_root / "rootfs" / "sources");
    fs::create_directory_symlink(real_root, linked_root);
    create_source_archive(linked_root / "rootfs" / "sources", "linked-source",
                          "linked-source.tar.gz", "-czf");

    auto package = make_host_package("test:linked-source");
    package.artifacts.push_back({"", "linked-source.tar.gz", "", "", false});
    package.steps.push_back({alfs::core::CommandRole::Build, {"pwd > \"$LFS/build-pwd\""}, false});
    require(run_plan(linked_root, package),
            "A rootfs reached through a symbolic link should build from its archive");
    const fs::path real_sources = fs::canonical(real_root) / "rootfs" / "sources";
    require(!fs::exists(real_sources / "linked-source"),
            "The extracted tree should be removed after success");
    std::ifstream pwd_file(real_root / "rootfs" / "build-pwd");
    std::string build_pwd;
    std::getline(pwd_file, build_pwd);
    require(build_pwd == (real_sources / "linked-source").string(),
            "Package commands should run in the extracted tree: " + build_pwd);
}

/// @brief Refuses a sources directory replaced by a link, and caches kept inside it.
///
/// @details Before each package is extracted, every directory in the sources directory is
/// removed, and a finished tree is removed after the build: through a link put in place of
/// `<rootfs>/sources` both would delete directories on the host.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_sources_directory_guards(const fs::path &test_root)
{
    const fs::path victim = test_root / "victim";
    fs::create_directories(victim / "keep-me");
    fs::create_directories(victim / "planter-source");

    // A link left by a step of an earlier run: the node fails before its sources are touched,
    // so the cleanup before its extraction removes no directory the link leads to.
    const fs::path before_root = test_root / "planted-before";
    fs::create_directories(before_root / "rootfs");
    fs::create_directory_symlink(victim, before_root / "rootfs" / "sources");
    create_source_archive(victim, "planted-before-source", "planted-before-source.tar.gz", "-czf");
    auto refused = make_host_package("test:planted-before");
    refused.artifacts.push_back({"", "planted-before-source.tar.gz", "", "", false});
    refused.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
    require(!run_plan(before_root, refused), "A sources directory replaced by a link is refused");
    require(fs::exists(victim / "keep-me"),
            "The stale-tree cleanup does not follow a link out of the rootfs");
    require(read_text(alfs::runner::package_log_path(before_root / "logs", refused.node_id))
                    .find("is a symbolic link") != std::string::npos,
            "The package log says why the sources were refused");

    // A link put in place by the package itself: its tree is not removed through the link. The
    // link leads to another directory of the rootfs because the sandbox hides this test's /tmp
    // directories (an empty tmpfs): the package's commands must still find the sources through
    // it, as they would through a link to any host directory outside /tmp.
    const fs::path during_root = test_root / "planted-during";
    const fs::path elsewhere = during_root / "rootfs" / "elsewhere";
    fs::create_directories(during_root / "rootfs" / "sources");
    fs::create_directories(elsewhere / "planter-source");
    create_source_archive(during_root / "rootfs" / "sources", "planter-source",
                          "planter-source.tar.gz", "-czf");
    auto planter = make_host_package("test:planted-during");
    planter.artifacts.push_back({"", "planter-source.tar.gz", "", "", false});
    planter.steps.push_back(
        {alfs::core::CommandRole::Build,
         {R"(mv "$LFS/sources" "$LFS/sources.real" && ln -s "$LFS/elsewhere" "$LFS/sources")"},
         false});
    require(!run_plan(during_root, planter),
            "A package that replaced the sources directory with a link fails");
    require(fs::exists(elsewhere / "planter-source"),
            "The finished tree is not removed through a link the package planted");
    require(read_text(alfs::runner::package_log_path(during_root / "logs", planter.node_id))
                    .find("Refusing to clean up after") != std::string::npos,
            "The package log says why the package failed");

    // Caches and logs kept across packages are never inside the sources directory.
    const fs::path cache_root = test_root / "cache-in-sources";
    const fs::path cache_sources = cache_root / "rootfs" / "sources";
    fs::create_directories(cache_sources / "cache" / "kept");
    auto cached = make_host_package("test:cache-in-sources");
    cached.steps.push_back({alfs::core::CommandRole::Build, {"true"}, false});
    for (const bool source_cache : {false, true})
    {
        alfs::runner::BuildOptions options;
        if (source_cache)
            options.source_cache_dir = cache_sources;
        else
            options.cache_dir = cache_sources / "cache";
        std::string error;
        try
        {
            (void)run_plan_with_options(cache_root, make_plan(cached), options);
        }
        catch (const std::runtime_error &failure)
        {
            error = failure.what();
        }
        require(error.find(source_cache ? "--source-cache-dir" : "--cache-dir") !=
                        std::string::npos &&
                    error.find("is inside the sources directory") != std::string::npos,
                "A cache inside the sources directory is refused before anything runs: " + error);
    }
    require(fs::exists(cache_sources / "cache" / "kept"), "A refused build removes nothing");
}

/// @brief Runs a chroot package in /sources/<directory> of its extracted archive.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_chroot_source_directory(const fs::path &test_root)
{
    const fs::path chroot_archive_root = test_root / "chroot-source-directory";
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
}

/// @brief Keeps a failed tree whose name differs from the archive's, and retries cleanly.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_mismatched_archive_stem(const fs::path &test_root)
{
    const fs::path mismatched_root = test_root / "mismatched-stem";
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
}

/// @brief Reuses the kept source tree on resume instead of extracting the archive again.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_resume_keeps_source_tree(const fs::path &test_root)
{
    const fs::path resume_root = test_root / "resume-extraction";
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
}

/// @brief Keeps the source tree of a failed package and prints its log path and last lines.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_failure_keeps_source_tree(const fs::path &test_root)
{
    const fs::path failure_root = test_root / "failure";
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
}

/// @brief Leaves the archives of a grouped package recipe to its own commands.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_grouped_recipe(const fs::path &test_root)
{
    const fs::path group_root = test_root / "group";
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
}

/// @brief Picks the primary archive by the package's XML ID, not by artifact order.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_multi_primary_archive(const fs::path &test_root)
{
    const fs::path multi_archive_root = test_root / "multi-primary-archive";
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
}

/// @brief Matches keep_build_trees entries against a package's ID and name.
/// @throws std::runtime_error If a check fails.
void test_keep_entry_matches()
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

/// @brief Moves a kept build tree to /usr/src and repoints the module links into it.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If a check fails.
void test_kept_build_tree(const fs::path &test_root)
{
    const fs::path keep_root = test_root / "keep-tree";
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
}

/// @brief Checks that a zip without a single top directory is extracted into a directory of its
/// own.
///
/// @details Like `docbook-xml-4.5.zip`: files at the top next to one `ent/`
/// directory. The commands must run in `sources/<archive stem>`, not in `ent/`
/// and not in `sources/`. An upper-case `FLAT-2.0.ZIP` is an archive too, and
/// its directory is `sources/FLAT-2.0`, never the archive's own name.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If the archive is not extracted where the book expects it.
void test_flat_zip_source(const fs::path &test_root)
{
    for (const auto &[archive_name, stem] :
         {std::pair{"flat-1.0.zip", "flat-1.0"}, std::pair{"FLAT-2.0.ZIP", "FLAT-2.0"}})
    {
        const fs::path root = test_root / ("flat-zip-" + std::string(stem));
        const fs::path sources = root / "rootfs" / "sources";
        const fs::path content = root / "content";
        fs::create_directories(content / "ent");
        fs::create_directories(sources);
        std::ofstream(content / "catalog.xml") << "<catalog/>\n";
        std::ofstream(content / "ent" / "README") << "entities\n";
        const std::string zip_command = "cd '" + content.string() + "' && python3 -m zipfile -c '" +
                                        (sources / archive_name).string() + "' catalog.xml ent";
        // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
        require(std::system(zip_command.c_str()) == 0, "The test zip should be created");

        auto package = make_host_package("test:flat");
        package.artifacts.push_back({"", archive_name, "", "", false});
        package.steps.push_back({alfs::core::CommandRole::Build,
                                 {"test -f catalog.xml && test -f ent/README && "
                                  "pwd > \"$LFS/flat-pwd\""},
                                 false});
        require(run_plan(root, package),
                std::string(archive_name) + ", a zip without a top directory, should build");
        std::ifstream pwd_file(root / "rootfs" / "flat-pwd");
        std::string build_pwd;
        std::getline(pwd_file, build_pwd);
        require(build_pwd == (sources / stem).string(),
                "The commands should run in a directory named after " + std::string(archive_name) +
                    " without its suffix");
    }
}

/// @brief Checks that a source named only an archive suffix fails its package before
///        anything is extracted or deleted.
///
/// @details The stem of `.zip`, `.ZIP`, or `.tar.gz` is empty, so the directory of
/// such an archive without a single top directory would be `sources/` itself, and
/// extracting it would first empty `sources/`, the archive included. The package
/// must fail on the name instead: its commands do not run, and the archive and an
/// ordinary file next to it stay in `sources/`.
///
/// @param test_root Test scratch directory.
/// @throws std::runtime_error If the package builds or `sources/` loses a file.
void test_bare_suffix_source(const fs::path &test_root)
{
    for (const auto &[archive_name, case_name] :
         {std::pair{".zip", "bare-zip"}, std::pair{".ZIP", "bare-upper-zip"},
          std::pair{".tar.gz", "bare-tar-gz"}})
    {
        const std::string name(archive_name);
        const fs::path root = test_root / case_name;
        const fs::path sources = root / "rootfs" / "sources";
        const fs::path content = root / "content";
        fs::create_directories(content);
        fs::create_directories(sources);
        std::ofstream(content / "catalog.xml") << "<catalog/>\n";
        std::ofstream(sources / "keep.txt") << "kept\n";
        const std::string archive_command =
            "cd '" + content.string() + "' && " +
            (name.ends_with(".gz") ? "tar -czf '" : "python3 -m zipfile -c '") +
            (sources / name).string() + "' catalog.xml";
        // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
        require(std::system(archive_command.c_str()) == 0, "The test archive should be created");

        auto package = make_host_package("test:bare");
        package.artifacts.push_back({"", name, "", "", false});
        package.steps.push_back(
            {alfs::core::CommandRole::Build, {"touch \"$LFS/bare-ran\""}, false});
        std::string output;
        require(!run_quiet(root, package, {}, output), name + " should fail its package");
        require(fs::is_regular_file(sources / name) && fs::is_regular_file(sources / "keep.txt"),
                "sources/ should keep " + name + " and the file next to it");
        require(!fs::exists(root / "rootfs" / "bare-ran"), "The commands should not run");
        require(read_text(root / "logs" / "packages" / "test-bare.log")
                        .find("Unsafe source artifact filename: " + name) != std::string::npos,
                "The package log should name the unsafe file name " + name);
    }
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
} // namespace

/// @brief Verifies where source trees are extracted, built, kept, and removed.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws std::runtime_error If a check fails.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const fs::path temp_root = alfs::test::make_temp_dir("alfs-next-source-trees");
    cases.run("archive_extraction", [&] { test_archive_extraction(temp_root); });
    cases.run("linked_rootfs_path", [&] { test_linked_rootfs_path(temp_root); });
    cases.run("sources_directory_guards", [&] { test_sources_directory_guards(temp_root); });
    cases.run("chroot_source_directory", [&] { test_chroot_source_directory(temp_root); });
    cases.run("mismatched_archive_stem", [&] { test_mismatched_archive_stem(temp_root); });
    cases.run("resume_keeps_source_tree", [&] { test_resume_keeps_source_tree(temp_root); });
    cases.run("failure_keeps_source_tree", [&] { test_failure_keeps_source_tree(temp_root); });
    cases.run("grouped_recipe", [&] { test_grouped_recipe(temp_root); });
    cases.run("multi_primary_archive", [&] { test_multi_primary_archive(temp_root); });
    cases.run("keep_entry_matches", test_keep_entry_matches);
    cases.run("kept_build_tree", [&] { test_kept_build_tree(temp_root); });
    cases.run("flat_zip_source", [&] { test_flat_zip_source(temp_root); });
    cases.run("bare_suffix_source", [&] { test_bare_suffix_source(temp_root); });
    cases.run("build_tree_placement", [&] { test_build_tree_placement(temp_root); });

    fs::remove_all(temp_root);
    return cases.finish();
}
