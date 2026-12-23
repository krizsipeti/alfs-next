#include "alfs/core/BuildSystemGuess.hpp"
#include "alfs/core/CustomBuild.hpp"
#include "alfs/core/CustomLock.hpp"
#include "alfs/core/CustomRecipe.hpp"
#include "alfs/core/CustomSource.hpp"
#include "alfs/core/Subprocess.hpp"
#include "alfs/runner/ArchiveIO.hpp"
#include "alfs/runner/SourceInspection.hpp"

#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "TestHttpServer.hpp"
#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
namespace fs = std::filesystem;
using alfs::test::require;

/// @brief Files of a test archive: member names with their content.
using ArchiveFiles = std::vector<std::pair<std::string, std::string>>;

/// @brief Runs a function and returns the message of the exception it throws.
/// @param body Function expected to throw.
/// @return The message, or empty when nothing was thrown.
/// @throws None.
std::string error_of(const std::function<void()> &body)
{
    try
    {
        body();
    }
    catch (const std::exception &error)
    {
        return error.what();
    }
    return {};
}

/// @brief Reads a whole file.
/// @param path File to read.
/// @return Its contents; empty when it cannot be read.
/// @throws None.
std::string read_text(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Writes a gzip-compressed tar archive of regular files.
/// @param path Archive to write.
/// @param files Member names with their content.
/// @throws std::runtime_error If the archive cannot be written.
void write_archive(const fs::path &path, const ArchiveFiles &files)
{
    alfs::runner::TarWriter writer(path, alfs::runner::ArchiveCompression::Gzip);
    for (const auto &[name, data] : files)
        writer.add_data(name, data);
    writer.close();
}

/// @brief Makes the bytes of a release archive.
/// @param dir Directory for the archive file.
/// @param files Member names with their content.
/// @return The archive's bytes.
/// @throws std::runtime_error If the archive cannot be written.
std::string archive_bytes(const fs::path &dir, const ArchiveFiles &files)
{
    const fs::path path = dir / "release.tar.gz";
    write_archive(path, files);
    std::string bytes = read_text(path);
    fs::remove(path);
    return bytes;
}

/// @brief Checks what the archive of a project with one top directory tells.
/// @throws std::runtime_error If the top files or the guess differ.
void test_inspect_tree()
{
    const alfs::test::TempDir dir("alfs-inspect-tree");
    const fs::path archive = dir.path() / "hello-1.0.tar.gz";
    write_archive(archive, {{"hello-1.0/meson.build", "project('hello', 'c')\n"},
                            {"hello-1.0/CMakeLists.txt", "project(hello)\n"},
                            {"hello-1.0/src/meson.build", "executable('hello')\n"},
                            {"hello-1.0/README", "hello\n"}});
    const alfs::runner::SourceInspection inspection = alfs::runner::inspect_source_archive(archive);
    require(inspection.top_directory == "hello-1.0", "the top directory");
    require(inspection.top_files ==
                std::vector<std::string>{"CMakeLists.txt", "README", "meson.build"},
            "the top-level files, sorted, without the nested ones");
    require(inspection.build.system == alfs::core::CustomBuildSystem::Meson &&
                inspection.build.evidence == "meson.build" &&
                inspection.build.notes ==
                    std::vector<std::string>{"also has CMakeLists.txt (build = \"cmake\")"},
            "Meson, noting CMake");
    require(
        alfs::core::has_build_files(alfs::core::CustomBuildSystem::CMake, inspection.top_files) &&
            !alfs::core::has_build_files(alfs::core::CustomBuildSystem::Autotools,
                                         inspection.top_files),
        "the files a recipe's build system needs");
}

/// @brief Checks an archive with files at its top, and the size limit of read files.
/// @throws std::runtime_error If the guess reads an oversized file or misses the Makefile.
void test_inspect_flat()
{
    const alfs::test::TempDir dir("alfs-inspect-flat");
    const fs::path archive = dir.path() / "tool.tar.gz";
    // A pyproject.toml over the limit is not read, so it cannot make this a Python package.
    std::string pyproject = "[project]\nname = \"tool\"\n";
    pyproject.append(alfs::runner::kInspectedFileLimit, '#');
    write_archive(archive,
                  {{"pyproject.toml", pyproject}, {"Makefile", "prefix ?= /usr/local\nall:\n"}});
    const alfs::runner::SourceInspection inspection = alfs::runner::inspect_source_archive(archive);
    require(inspection.top_directory.empty() &&
                inspection.top_files == std::vector<std::string>{"Makefile", "pyproject.toml"},
            "files at the top");
    require(inspection.build.system == alfs::core::CustomBuildSystem::Make &&
                inspection.build.configure_args == std::vector<std::string>{"prefix=/usr"},
            "the Makefile, read for its prefix variable");
    const fs::path text = dir.path() / "notes.txt";
    std::ofstream(text) << "not an archive\n";
    require(
        !error_of([&] { static_cast<void>(alfs::runner::inspect_source_archive(text)); }).empty(),
        "a file that is no archive is refused");
}

/// @brief Runs alfs-builder in a directory.
/// @param directory Working directory.
/// @param arguments Arguments after the program name.
/// @return Exit code and the combined output.
/// @throws None.
alfs::core::SubprocessResult run_builder(const fs::path &directory,
                                         const std::vector<std::string> &arguments)
{
    alfs::core::SubprocessRequest request;
    request.argv = {ALFS_BUILDER_PATH};
    request.argv.insert(request.argv.end(), arguments.begin(), arguments.end());
    request.working_directory = directory;
    return alfs::core::run_subprocess(request);
}

/// @brief Scripts a download page listing `hello` 0.9 and 1.0, then the 1.0 archive.
/// @param archive Bytes of the 1.0 archive.
/// @return The two responses.
/// @throws std::bad_alloc If memory runs out.
std::vector<alfs::test::ScriptedResponse> release_responses(const std::string &archive)
{
    return {{.status = "200 OK",
             .headers = {},
             .body = R"(<a href="hello-0.9.tar.gz">0.9</a> <a href="hello-1.0.tar.gz">1.0</a>)"},
            {.status = "200 OK", .headers = {}, .body = archive}};
}

/// @brief Checks `custom-add` end to end: the recipe, the lock, the events, and a repeat.
/// @throws std::runtime_error If the command fails or writes the wrong recipe.
void test_custom_add_command()
{
    const alfs::test::TempDir dir("alfs-custom-add");
    alfs::test::ScriptedHttpServer server(release_responses(
        archive_bytes(dir.path(), {{"hello-1.0/meson.build", "project('hello', 'c')\n"}})));
    const std::string url = server.url("/hello/");
    const alfs::core::SubprocessResult add = run_builder(
        dir.path(), {"--events", "events.jsonl", "custom-add", url, "--file", "custom.toml"});
    server.join_and_rethrow();
    require(add.exit_code == 0, "custom-add succeeds: " + add.output);
    require(add.output.find("[CUSTOM] Added hello to custom.toml and locked 1.0") !=
                    std::string::npos &&
                add.output.find("[HINT] plan reads the recipes of [books].custom_file") !=
                    std::string::npos,
            "the recipe is added, with a hint about the configuration: " + add.output);
    const std::vector<alfs::core::CustomRecipe> recipes =
        alfs::core::read_custom_recipes(dir.path() / "custom.toml");
    require(recipes.size() == 1, "one recipe: " + read_text(dir.path() / "custom.toml"));
    const alfs::core::CustomRecipe &recipe = recipes.front();
    require(recipe.id == "hello" && recipe.build &&
                recipe.build->system == alfs::core::CustomBuildSystem::Meson &&
                recipe.commands.empty() && recipe.required.empty() && recipe.source &&
                recipe.source->type == alfs::core::CustomSourceType::Html &&
                recipe.source->url == url,
            "a meson recipe following the download page: " + read_text(dir.path() / "custom.toml"));
    require(read_text(dir.path() / "custom.toml").find("found meson.build") != std::string::npos,
            "the comment says where the build system came from");
    const alfs::core::CustomLock lock = alfs::core::read_custom_lock(dir.path() / "custom.lock");
    require(lock.size() == 1 && lock.at("hello").version == "1.0" &&
                lock.at("hello").url == server.url("/hello/hello-1.0.tar.gz"),
            "the lock records the release");
    const std::string events = read_text(dir.path() / "events.jsonl");
    require(events.find(R"("id":"custom/hello")") != std::string::npos &&
                events.find("Custom package added") != std::string::npos,
            "a step and a summary: " + events);
    const alfs::core::SubprocessResult again =
        run_builder(dir.path(), {"custom-add", url, "--file", "custom.toml"});
    require(again.exit_code != 0 &&
                again.output.find("already has a package 'hello'") != std::string::npos,
            "the same ID is refused before any download: " + again.output);
}

/// @brief Checks `custom-add --dry-run` with another ID on a CMake project.
/// @throws std::runtime_error If the preview writes a file or shows the wrong recipe.
void test_custom_add_dry_run()
{
    const alfs::test::TempDir dir("alfs-custom-add-dry");
    alfs::test::ScriptedHttpServer server(release_responses(
        archive_bytes(dir.path(), {{"hello-1.0/CMakeLists.txt", "project(hello)\n"}})));
    const alfs::core::SubprocessResult preview =
        run_builder(dir.path(), {"--events", "events.jsonl", "custom-add", server.url("/hello/"),
                                 "--id", "greeting", "--dry-run", "--file", "custom.toml"});
    server.join_and_rethrow();
    require(preview.exit_code == 0, "the preview succeeds: " + preview.output);
    require(preview.output.find("[DRY-RUN] Would add to custom.toml:") != std::string::npos &&
                preview.output.find("id = \"greeting\"") != std::string::npos &&
                preview.output.find("build = \"cmake\"") != std::string::npos &&
                preview.output.find("required = [\"cmake\"]") != std::string::npos,
            "the recipe is shown, needing cmake: " + preview.output);
    require(!fs::exists(dir.path() / "custom.toml") && !fs::exists(dir.path() / "custom.lock"),
            "nothing is written");
    require(read_text(dir.path() / "events.jsonl").find("Custom package preview") !=
                std::string::npos,
            "the summary is titled as a preview");
}

/// @brief Writes a configuration that loads the miniature books of the golden plan tests.
/// @param dir Directory of the configuration; the custom packages file is `custom.toml` there.
/// @throws std::runtime_error If the file cannot be written.
void write_golden_config(const fs::path &dir)
{
    const fs::path books = fs::path(ALFS_SOURCE_DIR) / "tests" / "golden" / "books";
    std::ofstream config(dir / "distro.toml");
    config << "[distro]\nprofile = \"blfs-lfs\"\ntarget_arch = \"x86_64\"\n"
           << "[books]\nlfs_dir = \"" << (books / "lfs").string() << "\"\nblfs_dir = \""
           << (books / "blfs").string() << "\"\nglfs_dir = \"\"\nslfs_dir = \"\"\n"
           << "custom_file = \"custom.toml\"\n";
    require(static_cast<bool>(config.flush()), "the configuration is written");
}

/// @brief Checks that `custom-add` maps the declared dependencies to the loaded books.
/// @throws std::runtime_error If a dependency is mapped wrongly or not recorded.
void test_custom_add_dependencies()
{
    const alfs::test::TempDir dir("alfs-custom-add-deps");
    write_golden_config(dir.path());
    const std::string meson = "project('hello', 'c')\n"
                              "dependency('freetype2')\n"
                              "dependency('zlib')\n"
                              "dependency('x11')\n"
                              "dependency('libidn2', required: false)\n"
                              "dependency('nothing-here')\n"
                              "subdir('tests')\n";
    alfs::test::ScriptedHttpServer server(release_responses(archive_bytes(
        dir.path(), {{"hello-1.0/meson.build", meson},
                     {"hello-1.0/tests/meson.build", "dependency('fuse3')\n"},
                     {"hello-1.0/subprojects/x/meson.build", "dependency('harfbuzz')\n"}})));
    const alfs::core::SubprocessResult add =
        run_builder(dir.path(), {"--events", "events.jsonl", "custom-add", server.url("/hello/")});
    server.join_and_rethrow();
    require(add.exit_code == 0, "custom-add succeeds: " + add.output);
    const std::string text = read_text(dir.path() / "custom.toml");
    const std::vector<alfs::core::CustomRecipe> recipes =
        alfs::core::read_custom_recipes(dir.path() / "custom.toml");
    require(recipes.size() == 1, "one recipe: " + text);
    const alfs::core::CustomRecipe &recipe = recipes.front();
    require(recipe.required == std::vector<std::string>{"blfs:freetype2", "blfs:xorg7-lib"} &&
                recipe.optional == std::vector<std::string>{"blfs:libidn2", "blfs:fuse3"},
            "required and optional packages of the books: " + text);
    require(text.find("zlib (pkg-config, meson.build): base system") != std::string::npos &&
                text.find("nothing-here (pkg-config, meson.build): not found") !=
                    std::string::npos &&
                text.find("fuse3 (pkg-config, tests/meson.build, optional): blfs:fuse3") !=
                    std::string::npos &&
                text.find("harfbuzz") == std::string::npos,
            "the comments list every dependency, not those of subprojects: " + text);
    require(add.output.find("no loaded package provides the required nothing-here") !=
                    std::string::npos &&
                add.output.find("6 dependencies: 2 required, 2 optional, 1 base system, "
                                "1 not found") != std::string::npos,
            "the unmatched name is a note, and the counts are printed: " + add.output);
    const alfs::core::CustomLock lock = alfs::core::read_custom_lock(dir.path() / "custom.lock");
    require(lock.at("hello").dependencies ==
                std::vector<std::string>{"pkg-config:freetype2", "pkg-config:fuse3",
                                         "pkg-config:libidn2", "pkg-config:nothing-here",
                                         "pkg-config:x11", "pkg-config:zlib"},
            "the lock records the declared dependencies");
    require(read_text(dir.path() / "events.jsonl").find("\"Dependencies\"") != std::string::npos,
            "the summary counts the dependencies");
}

/// @brief Checks that `custom-update` warns about the dependencies a new release adds.
/// @throws std::runtime_error If the warning or the recorded dependencies are wrong.
void test_custom_update_new_dependencies()
{
    const alfs::test::TempDir dir("alfs-custom-update-deps");
    const std::string first = archive_bytes(
        dir.path(), {{"hello-1.0/meson.build", "project('hello', 'c')\ndependency('zlib')\n"}});
    const std::string second = archive_bytes(
        dir.path(), {{"hello-1.1/meson.build",
                      "project('hello', 'c')\ndependency('zlib')\ndependency('libpng')\n"}});
    alfs::test::ScriptedHttpServer server(
        {{.status = "200 OK", .headers = {}, .body = R"(<a href="hello-1.0.tar.gz">1.0</a>)"},
         {.status = "200 OK", .headers = {}, .body = first},
         {.status = "200 OK",
          .headers = {},
          .body = R"(<a href="hello-1.0.tar.gz">1.0</a> <a href="hello-1.1.tar.gz">1.1</a>)"},
         {.status = "200 OK", .headers = {}, .body = second}});
    const alfs::core::SubprocessResult add =
        run_builder(dir.path(), {"custom-add", server.url("/hello/"), "--file", "custom.toml"});
    require(add.exit_code == 0, "custom-add succeeds: " + add.output);
    const alfs::core::SubprocessResult update =
        run_builder(dir.path(), {"custom-update", "--file", "custom.toml"});
    server.join_and_rethrow();
    require(update.exit_code == 0 &&
                update.output.find("hello: 1.1 declares new dependencies (pkg-config:libpng)") !=
                    std::string::npos,
            "the new dependency is a warning: " + update.output);
    const alfs::core::CustomLock lock = alfs::core::read_custom_lock(dir.path() / "custom.lock");
    require(lock.at("hello").version == "1.1" &&
                lock.at("hello").dependencies ==
                    std::vector<std::string>{"pkg-config:libpng", "pkg-config:zlib"},
            "the lock records the new release's dependencies");
}

/// @brief Checks `custom-add` on a Rust project: the crates of its Cargo.lock are locked,
///        and a project without Cargo.lock is refused.
/// @throws std::runtime_error If the crates are not locked or the refusal writes files.
void test_custom_add_cargo()
{
    const alfs::test::TempDir dir("alfs-custom-add-cargo");
    const std::string digest(64, 'a');
    const std::string cargo_lock = "version = 4\n[[package]]\nname = \"hello\"\n"
                                   "version = \"1.0.0\"\n[[package]]\nname = \"memchr\"\n"
                                   "version = \"2.7.4\"\n"
                                   "source = \"registry+https://github.com/rust-lang/"
                                   "crates.io-index\"\nchecksum = \"" +
                                   digest + "\"\n";
    const std::string locked =
        archive_bytes(dir.path(), {{"hello-1.0/Cargo.toml", "[package]\nname = \"hello\"\n"},
                                   {"hello-1.0/Cargo.lock", cargo_lock}});
    const std::string unlocked =
        archive_bytes(dir.path(), {{"hello-1.0/Cargo.toml", "[package]\nname = \"hello\"\n"}});
    std::vector<alfs::test::ScriptedResponse> responses = release_responses(unlocked);
    for (alfs::test::ScriptedResponse &response : release_responses(locked))
        responses.push_back(std::move(response));
    alfs::test::ScriptedHttpServer server(std::move(responses));
    const std::string url = server.url("/hello/");
    const alfs::core::SubprocessResult refused =
        run_builder(dir.path(), {"custom-add", url, "--file", "custom.toml"});
    require(refused.exit_code != 0 &&
                refused.output.find("Cannot vendor the crates of hello 1.0: the release has no "
                                    "Cargo.lock") != std::string::npos &&
                !fs::exists(dir.path() / "custom.toml"),
            "a Rust project without Cargo.lock is refused: " + refused.output);
    const alfs::core::SubprocessResult add =
        run_builder(dir.path(), {"custom-add", url, "--file", "custom.toml"});
    server.join_and_rethrow();
    require(add.exit_code == 0 &&
                add.output.find("hello: 1 crates from Cargo.lock") != std::string::npos,
            "custom-add locks the crates: " + add.output);
    const alfs::core::CustomRecipe recipe =
        alfs::core::read_custom_recipes(dir.path() / "custom.toml").front();
    require(recipe.build && recipe.build->system == alfs::core::CustomBuildSystem::Cargo &&
                recipe.required == std::vector<std::string>{"rust"},
            "a cargo recipe needing rust");
    const alfs::core::CustomLock lock = alfs::core::read_custom_lock(dir.path() / "custom.lock");
    require(lock.at("hello").crates ==
                std::vector<alfs::core::VendoredCrate>{
                    {.name = "memchr", .version = "2.7.4", .sha256 = digest}},
            "the lock records the crate");
}

/// @brief Checks a release without a known build system, with and without `--build`.
/// @throws std::runtime_error If the guess is not refused or the choice is not written.
void test_custom_add_build_choice()
{
    const alfs::test::TempDir dir("alfs-custom-add-choice");
    const std::string archive = archive_bytes(
        dir.path(), {{"hello-1.0/README", "hello\n"}, {"hello-1.0/build.zig", "// zig\n"}});
    std::vector<alfs::test::ScriptedResponse> responses = release_responses(archive);
    for (alfs::test::ScriptedResponse &response : release_responses(archive))
        responses.push_back(std::move(response));
    alfs::test::ScriptedHttpServer server(std::move(responses));
    const std::string url = server.url("/hello/");
    const alfs::core::SubprocessResult unknown =
        run_builder(dir.path(), {"custom-add", url, "--file", "custom.toml"});
    require(unknown.exit_code != 0 &&
                unknown.output.find("Cannot tell how to build hello 1.0 (top-level files: "
                                    "README, build.zig)") != std::string::npos &&
                unknown.output.find("build.zig: Zig has no template") != std::string::npos,
            "no known build system: " + unknown.output);
    require(!fs::exists(dir.path() / "custom.toml") && !fs::exists(dir.path() / "custom.lock"),
            "a refused package writes nothing");
    const alfs::core::SubprocessResult chosen =
        run_builder(dir.path(), {"custom-add", url, "--build", "make", "--file", "custom.toml"});
    server.join_and_rethrow();
    require(chosen.exit_code == 0, "--build make: " + chosen.output);
    const std::vector<alfs::core::CustomRecipe> recipes =
        alfs::core::read_custom_recipes(dir.path() / "custom.toml");
    require(recipes.size() == 1, "one recipe");
    const std::optional<alfs::core::CustomBuild> &build = recipes.front().build;
    require(build && build->system == alfs::core::CustomBuildSystem::Make &&
                build->configure_args == std::vector<std::string>{"PREFIX=/usr"},
            "the chosen template with the default prefix");
    const alfs::core::SubprocessResult invalid =
        run_builder(dir.path(), {"custom-add", url, "--build", "cargo", "--file", "other.toml"});
    require(invalid.exit_code != 0 && !fs::exists(dir.path() / "other.toml"),
            "an unknown build system is refused: " + invalid.output);
}
} // namespace

/// @brief Runs the custom-add tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("inspect_tree", test_inspect_tree);
    cases.run("inspect_flat", test_inspect_flat);
    cases.run("custom_add_command", test_custom_add_command);
    cases.run("custom_add_dry_run", test_custom_add_dry_run);
    cases.run("custom_add_build_choice", test_custom_add_build_choice);
    cases.run("custom_add_dependencies", test_custom_add_dependencies);
    cases.run("custom_add_cargo", test_custom_add_cargo);
    cases.run("custom_update_new_dependencies", test_custom_update_new_dependencies);
    return cases.finish();
}
