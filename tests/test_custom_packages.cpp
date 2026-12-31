#include "alfs/core/Config.hpp"
#include "alfs/core/CustomLock.hpp"
#include "alfs/core/CustomRecipe.hpp"
#include "alfs/core/CustomSource.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/parser/BookLoader.hpp"

#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
namespace fs = std::filesystem;
using alfs::test::require;

/// @brief A SHA-256 digest used for the locked releases of the tests.
constexpr std::string_view kDigest =
    "6b86b273ff34fce19d6b804eff5a3f5747ada4eaa22f1d49c01e52ddb7875b4b";

/// @brief Writes a text file.
/// @param path File to write.
/// @param text Contents.
/// @throws std::runtime_error If the file cannot be written.
void write_text(const fs::path &path, std::string_view text)
{
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << text;
    output.close();
    require(static_cast<bool>(output), "write " + path.string());
}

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

/// @brief Checks that a function throws a message containing a text.
/// @param body Function expected to throw.
/// @param expected Part of the message.
/// @param label What is checked.
/// @throws std::runtime_error If nothing is thrown or the message differs.
void require_error(const std::function<void()> &body, std::string_view expected,
                   std::string_view label)
{
    const std::string message = error_of(body);
    require(message.find(expected) != std::string::npos, std::string(label) + ": expected '" +
                                                             std::string(expected) + "', got '" +
                                                             message + "'");
}

/// @brief A tracked recipe of the GitHub repository `example/hello`, with one patch.
constexpr std::string_view kTrackedRecipe = R"T(
[[package]]
id = "hello"
commands = ["make", "make install"]
required = ["lfs:zlib"]

[package.source]
type = "github"
repo = "example/hello"
series = "2"

[[package.artifacts]]
url = "https://example.test/hello-fix.patch"
filename = "hello-fix.patch"
hash_algo = "sha256"
checksum = "6b86b273ff34fce19d6b804eff5a3f5747ada4eaa22f1d49c01e52ddb7875b4b"
)T";

/// @brief Returns a complete lock entry of `hello` for a source key.
/// @param source_key Key of the recipe's source settings.
/// @return The release.
/// @throws None.
alfs::core::CustomRelease hello_release(std::string source_key)
{
    alfs::core::CustomRelease release;
    release.version = "2.4.1";
    release.tag = "v2.4.1";
    release.url = "https://github.com/example/hello/releases/download/v2.4.1/hello-2.4.1.tar.xz";
    release.filename = "hello-2.4.1.tar.xz";
    release.sha256 = std::string(kDigest);
    release.size = 1234;
    release.upstream_checksum = "sha256:" + std::string(kDigest);
    release.source_key = std::move(source_key);
    release.resolved_at = "2026-12-23T10:00:00Z";
    return release;
}

/// @brief Checks that a recipe without a source reads as before.
/// @throws std::runtime_error If a field is misread.
void test_plain_recipe()
{
    const alfs::test::TempDir dir("alfs-custom-plain");
    const fs::path file = dir.path() / "custom.toml";
    write_text(file, R"T(
[[package]]
id = "tool"
version = "1.0"
context = "chroot_unprivileged"
commands = ["make"]
estimated_sbu = 0.5
)T");
    const std::vector<alfs::core::CustomRecipe> recipes = alfs::core::read_custom_recipes(file);
    require(recipes.size() == 1 && recipes.front().id == "tool" && recipes.front().name == "tool",
            "the name defaults to the ID");
    require(!recipes.front().source &&
                recipes.front().menu_path == std::vector<std::string>{"Custom"},
            "no source, the default menu path");
    require(recipes.front().context == alfs::core::ExecContext::ChrootUnprivileged,
            "the context is read");
    const auto nodes = alfs::parser::BookLoader::load_custom_packages(file);
    require(nodes.size() == 1 && nodes.front().version == "1.0" && nodes.front().artifacts.empty(),
            "an untracked package keeps its version and needs no lock");
    require(!fs::exists(alfs::core::custom_lock_path(file)), "no lock is written");
    require(alfs::core::read_custom_recipes({}).empty(), "no file, no recipes");
}

/// @brief Checks that the source tables of every type are read.
/// @throws std::runtime_error If a source is misread or refused.
void test_source_tables()
{
    const alfs::test::TempDir dir("alfs-custom-sources");
    const fs::path file = dir.path() / "custom.toml";
    write_text(file, R"T(
[[package]]
id = "torrent"
commands = ["true"]
source = { type = "git", url = "https://github.com/arvidn/libtorrent.git", tag_pattern = "v(2\\..+)" }

[[package]]
id = "dnsmasq"
commands = ["true"]
source = { type = "html", url = "https://thekelleys.org.uk/dnsmasq/" }

[[package]]
id = "minidlna"
commands = ["true"]
source = { type = "sourceforge", project = "minidlna", path = "minidlna", prerelease = true }

[[package]]
id = "tip"
commands = ["true"]
source = { type = "git", url = "https://gitlab.com/libosinfo/osinfo-db.git", branch = "main" }
)T");
    const std::vector<alfs::core::CustomRecipe> recipes = alfs::core::read_custom_recipes(file);
    require(recipes.size() == 4, "four recipes");
    require(recipes.at(0).source->type == alfs::core::CustomSourceType::Git &&
                recipes.at(0).source->tag_pattern == "v(2\\..+)",
            "a git source with a tag pattern");
    require(recipes.at(1).source->type == alfs::core::CustomSourceType::Html, "an html source");
    require(recipes.at(2).source->prerelease && recipes.at(2).source->project == "minidlna",
            "a sourceforge source accepting pre-releases");
    require(recipes.at(3).source->branch == "main", "a git source following a branch");
    require(alfs::core::custom_package_names(recipes.at(0)) ==
                std::vector<std::string>({"torrent", "libtorrent"}),
            "the repository name is a package name");
    require(
        alfs::core::default_archive_template("https://gitlab.com/libosinfo/osinfo-db.git", true) ==
            "https://gitlab.com/libosinfo/osinfo-db/-/archive/{commit}/{name}-{commit}.tar.gz",
        "GitLab's commit archive");
    require(alfs::core::default_archive_template("https://example.org/foo.git", false).empty(),
            "no template for an unknown host");
    require(alfs::core::expand_archive_template("https://h/{name}/{tag}/{name}-{version}.tgz",
                                                "v1.0", "1.0", "",
                                                "foo") == "https://h/foo/v1.0/foo-1.0.tgz",
            "the placeholders are replaced");
}

/// @brief Checks the messages of invalid source tables.
/// @throws std::runtime_error If an invalid table is accepted or misreported.
void test_source_errors()
{
    const alfs::test::TempDir dir("alfs-custom-errors");
    const fs::path file = dir.path() / "custom.toml";
    const std::vector<std::pair<std::string, std::string>> cases = {
        {R"T(type = "github"
repo = "example/hello"
token = "secret")T",
         "unknown [package.source] key 'token'"},
        {R"T(repo = "example/hello")T", "'type' must be 'git', 'github', 'html', or 'sourceforge'"},
        {R"T(type = "github"
repo = "hello")T",
         "'repo' must be the 'owner/name'"},
        {R"T(type = "github"
repo = "example/hello"
url = "https://example.org/")T",
         "'url' does not apply to a 'github' source"},
        {R"T(type = "git"
url = "https://github.com/example/hello.git"
branch = "main"
tag_pattern = "v(.+)")T",
         "'branch' follows the newest commit"},
        {R"T(type = "git"
url = "ssh://git@example.org/hello.git")T",
         "'url' must be an https://, http://, or git:// repository URL"},
        {R"T(type = "git"
url = "https://example.org/hello.git")T",
         "'archive' (the URL template"},
        {R"T(type = "html"
url = "https://example.org/"
file_pattern = "hello-.*")T",
         "'file_pattern' cannot be used"},
        {R"T(type = "github"
repo = "example/hello"
prerelease = "yes")T",
         "'prerelease' must be true or false"},
        {R"T(type = "github"
repo = "example/hello"
series = "two")T",
         "'series' 'two' must be version numbers"},
        {R"T(type = "sourceforge"
project = "mad"
path = "../other")T",
         "'path' must be a folder"}};
    for (const auto &[table, expected] : cases)
    {
        write_text(file,
                   "[[package]]\nid = \"hello\"\ncommands = [\"true\"]\n\n[package.source]\n" +
                       table + "\n");
        require_error([&] { static_cast<void>(alfs::core::read_custom_recipes(file)); }, expected,
                      table);
    }
}

/// @brief Checks the messages of tracked recipes that do not fit their source.
/// @throws std::runtime_error If such a recipe is accepted or misreported.
void test_tracked_recipe_errors()
{
    const alfs::test::TempDir dir("alfs-custom-recipe-errors");
    const fs::path file = dir.path() / "custom.toml";
    write_text(file, R"T(
[[package]]
id = "hello"
version = "3.0"
commands = ["true"]
source = { type = "github", repo = "example/hello", series = "2" }
)T");
    require_error([&] { static_cast<void>(alfs::core::read_custom_recipes(file)); },
                  "the pinned 'version' '3.0' is not in the series '2'", "pinned outside series");
    write_text(file, std::string(kTrackedRecipe) + std::string(kTrackedRecipe));
    require_error([&] { static_cast<void>(alfs::core::read_custom_recipes(file)); },
                  "Custom package 'hello' appears twice", "a tracked ID twice");
}

/// @brief Checks that a package ID may appear only once, tracked or not.
/// @throws std::runtime_error If a repeated ID is accepted.
void test_duplicate_ids()
{
    const alfs::test::TempDir dir("alfs-custom-duplicate");
    const fs::path file = dir.path() / "custom.toml";
    write_text(file, "[[package]]\nid = \"tool\"\ncommands = [\"make\"]\n\n"
                     "[[package]]\nid = \"tool\"\ncommands = [\"make install\"]\n");
    require_error([&] { static_cast<void>(alfs::core::read_custom_recipes(file)); },
                  "appears twice", "the same ID twice without sources");
    require_error([&] { static_cast<void>(alfs::core::read_custom_recipes(file)); },
                  "(lines 1 and 5)", "the duplicate ID error names both entries' lines");
    write_text(file, "[[package]]\nid = \"tool\"\ncommands = [\"make\"]\n\n"
                     "[[package]]\nid = \"tool\"\ncommands = [\"make\"]\n"
                     "source = { type = \"github\", repo = \"example/hello\" }\n");
    require_error([&] { static_cast<void>(alfs::core::read_custom_recipes(file)); },
                  "appears twice", "the same ID twice, the second one tracked");
}

/// @brief Checks that the `[[package.artifacts]]` of a recipe are validated when it is read.
/// @throws std::runtime_error If an invalid artifact is accepted or a valid one refused.
void test_artifact_errors()
{
    const alfs::test::TempDir dir("alfs-custom-artifacts");
    const fs::path file = dir.path() / "custom.toml";
    const std::string sha256 = std::string(64, 'a');
    const std::string md5 = std::string(32, 'b');
    const auto check =
        [&](const std::string &artifact, const std::string &expected, const std::string &label)
    {
        write_text(file, "[[package]]\nid = \"tool\"\ncommands = [\"make\"]\n\n"
                         "[[package.artifacts]]\n" +
                             artifact);
        require_error([&] { static_cast<void>(alfs::core::read_custom_recipes(file)); }, expected,
                      label);
    };
    check("url = \"https://example.test/f.tar.xz\"\n",
          "cannot name a file in the sources directory", "no filename");
    check("filename = \"sub/f.tar.xz\"\n", "cannot name a file in the sources directory",
          "a filename with a slash");
    check("filename = \"../f.tar.xz\"\n", "cannot name a file in the sources directory",
          "a filename with ..");
    check("filename = \".tar.xz\"\n", "cannot name a file in the sources directory",
          "a bare archive suffix");
    check("filename = \"f.patch\"\nurl = \"example.test/f.patch\"",
          "is not an http://, https://, or ftp:// address", "a URL without a scheme");
    check("filename = \"f.patch\"\nhash_algo = \"sha1\"\nchecksum = \"" + std::string(40, 'c') +
              "\"",
          "is not sha256 or md5", "an unknown algorithm");
    check("filename = \"f.patch\"\nhash_algo = \"sha256\"\nchecksum = \"abc\"",
          "must be 64 hexadecimal characters", "a short checksum");
    check("filename = \"f.patch\"\nhash_algo = \"md5\"\nchecksum = \"" + sha256 + "\"",
          "must be 32 hexadecimal characters", "a checksum of the other algorithm");
    check("filename = \"f.patch\"\nhash_algo = \"sha256\"",
          "names a 'hash_algo' without a checksum", "an algorithm without a checksum");
    check("filename = \".tbz2\"", "cannot name a file in the sources directory", "a bare .tbz2");
    check("filename = \".tar.lzma\"", "cannot name a file in the sources directory",
          "a bare .tar.lzma");
    check("filename = \".\"", "cannot name a file in the sources directory", "a dot filename");
    check("filename = \"f.patch\"\nurl = \"http://\"",
          "is not an http://, https://, or ftp:// address", "a URL with no host");
    check("filename = \"f.patch\"\nurl = \"http:///f.patch\"",
          "is not an http://, https://, or ftp:// address", "a URL with an empty host");
    check("filename = \"f.patch\"\nurl = \"https://exa mple.test/f.patch\"",
          "is not an http://, https://, or ftp:// address", "a URL with a space in the host");
    check("filename = \"f.patch\"\nchecksum = \"" + sha256 + "\"",
          "names a 'checksum' without a 'hash_algo'", "a checksum without an algorithm");
    check("filename = \"f.patch\"\nhash_algo = \"sha256\"\nchecksum = \"" + std::string(64, 'g') +
              "\"",
          "must be 64 hexadecimal characters", "a sha256 of the right length but not hex");
    check("filename = \"f.patch\"\nhash_algo = \"md5\"\nchecksum = \"" + std::string(31, 'b') +
              "z\"",
          "must be 32 hexadecimal characters", "an md5 whose last character is not hex");
    // Valid artifacts read as before: either algorithm (in any case, with an uppercase
    // digest), a checksum-less hand-placed file, a URL whose scheme is uppercase (the
    // downloader accepts it), and a repeated file name (a second mirror of one file).
    write_text(file, "[[package]]\nid = \"tool\"\ncommands = [\"make\"]\n\n"
                     "[[package.artifacts]]\nurl = \"https://example.test/f.tar.xz\"\n"
                     "filename = \"f.tar.xz\"\nhash_algo = \"sha256\"\nchecksum = \"" +
                         sha256 +
                         "\"\n\n[[package.artifacts]]\nfilename = \"fix.patch\"\n"
                         "url = \"ftp://example.test/fix.patch\"\nhash_algo = \"md5\"\n"
                         "checksum = \"" +
                         md5 +
                         "\"\n\n[[package.artifacts]]\nfilename = \"upper.tar.xz\"\n"
                         "url = \"HTTPS://EXAMPLE.TEST/upper.tar.xz\"\n"
                         "hash_algo = \"SHA256\"\nchecksum = \"" +
                         std::string(64, 'A') +
                         "\"\n\n[[package.artifacts]]\nfilename = \"fix.patch\"\n"
                         "url = \"https://example.test/fix.patch\"\nhash_algo = \"md5\"\n"
                         "checksum = \"" +
                         md5 + "\"\n\n[[package.artifacts]]\nfilename = \"hand.patch\"\n");
    const std::vector<alfs::core::CustomRecipe> recipes = alfs::core::read_custom_recipes(file);
    require(recipes.size() == 1 && recipes.front().artifacts.size() == 5 &&
                recipes.front().artifacts.at(2).filename == "upper.tar.xz" &&
                recipes.front().artifacts.at(2).url.starts_with("HTTPS://") &&
                recipes.front().artifacts.at(4).filename == "hand.patch" &&
                recipes.front().artifacts.at(4).checksum.empty() &&
                recipes.front().artifacts.at(4).hash_algo.empty() &&
                recipes.front().artifacts.at(1).filename ==
                    recipes.front().artifacts.at(3).filename,
            "valid artifacts read as before, a repeated file name included");
}

/// @brief Checks that a lock is written and read back unchanged.
/// @throws std::runtime_error If a field changes on the way.
void test_lock_round_trip()
{
    const alfs::test::TempDir dir("alfs-custom-lock");
    const fs::path lock_path = dir.path() / "custom.lock";
    require(alfs::core::read_custom_lock(lock_path).empty(), "a missing lock is empty");
    alfs::core::CustomLock lock;
    alfs::core::CustomRelease hello =
        hello_release(R"T({"repo":"example/hello","type":"github"})T");
    hello.dependencies = {"cmake:zlib", "pkg-config:glib-2.0"};
    hello.crates = {{.name = "serde", .version = "1.0.219", .sha256 = std::string(kDigest)},
                    {.name = "syn", .version = "2.0.1-rc.1", .sha256 = std::string(kDigest)}};
    lock.emplace("hello", hello);
    alfs::core::CustomRelease minimal =
        hello_release("{\"type\":\"html\",\"note\":\"a\\\\b\x01\"}");
    minimal.tag.clear();
    minimal.upstream_checksum.clear();
    minimal.resolved_at.clear();
    lock.emplace("a \"quoted\" id", minimal);
    alfs::core::write_custom_lock(lock_path, lock, "custom.toml");
    const alfs::core::CustomLock read_back = alfs::core::read_custom_lock(lock_path);
    require(read_back == lock, "every field survives the round trip");
    const std::string text = alfs::core::format_custom_lock(lock, "custom.toml");
    require(text.find("schema = 1\n") != std::string::npos, "the schema is recorded");
    require(text.find("[release.\"hello\"]\nversion = \"2.4.1\"\ntag = \"v2.4.1\"\n") !=
                std::string::npos,
            "entries are tables named after the package");
    require(text.find("custom.toml") != std::string::npos, "the header names the recipes");
    const alfs::core::SourceArtifact artifact =
        alfs::core::custom_release_artifact(read_back.at("hello"));
    require(artifact.filename == "hello-2.4.1.tar.xz" && artifact.hash_algo == "sha256" &&
                artifact.checksum == kDigest,
            "the locked release is a verified artifact");
}

/// @brief Checks that broken lock files are refused with a hint.
/// @throws std::runtime_error If a broken lock is accepted.
void test_lock_errors()
{
    const alfs::test::TempDir dir("alfs-custom-lock-errors");
    const fs::path lock_path = dir.path() / "custom.lock";
    write_text(lock_path, "schema = 2\n");
    require_error([&] { static_cast<void>(alfs::core::read_custom_lock(lock_path)); },
                  "has an unknown schema", "a newer schema");
    const std::string entry = R"T(schema = 1
[release.hello]
version = "2.4.1"
url = "https://example.test/hello-2.4.1.tar.xz"
filename = "hello-2.4.1.tar.xz"
sha256 = "6b86b273ff34fce19d6b804eff5a3f5747ada4eaa22f1d49c01e52ddb7875b4b"
source = "{}"
)T";
    write_text(lock_path, entry);
    require(alfs::core::read_custom_lock(lock_path).at("hello").size == 0, "the size is optional");
    const std::vector<std::pair<std::string, std::string>> broken = {
        {"filename = \"hello-2.4.1.tar.xz\"", "filename = \"../hello.tar.xz\""},
        {"filename = \"hello-2.4.1.tar.xz\"", "filename = \"sub/hello.tar.xz\""},
        {"url = \"https://", "url = \"file://"},
        {"url = \"https://example.test/", "url = \"https://example.test/a b/"},
        {"sha256 = \"6b86", "sha256 = \"zz86"},
        {"version = \"2.4.1\"", "version = \"-1\""},
        {"source = \"{}\"", "source = \"\""}};
    for (const auto &[line, expected] : std::vector<std::pair<std::string, std::string>>{
             {"dependencies = [\"glib-2.0\"]\n", "Invalid dependency of 'hello'"},
             {"crates = [\"serde@1.0:abc\"]\n", "Invalid crate of 'hello'"},
             {"crates = [\"../x@1.0:" + std::string(kDigest) + "\"]\n",
              "Invalid crate of 'hello'"}})
    {
        write_text(lock_path, entry + line);
        require_error([&] { static_cast<void>(alfs::core::read_custom_lock(lock_path)); }, expected,
                      line);
    }
    for (const auto &[original, replacement] : broken)
    {
        std::string text = entry;
        text.replace(text.find(original), original.size(), replacement);
        write_text(lock_path, text);
        require_error([&] { static_cast<void>(alfs::core::read_custom_lock(lock_path)); },
                      "Incomplete release of 'hello'", replacement);
    }
}

/// @brief Checks that the loader takes a tracked package's version and source from the lock.
/// @throws std::runtime_error If the node differs from the locked release.
void test_loader_uses_lock()
{
    const alfs::test::TempDir dir("alfs-custom-loader");
    const fs::path file = dir.path() / "custom.toml";
    write_text(file, kTrackedRecipe);
    const alfs::core::CustomRecipe recipe = alfs::core::read_custom_recipes(file).front();
    alfs::core::CustomLock lock;
    lock.emplace("hello", hello_release(alfs::core::custom_source_key(*recipe.source, "")));
    alfs::core::write_custom_lock(alfs::core::custom_lock_path(file), lock, "custom.toml");
    const auto nodes = alfs::parser::BookLoader::load_custom_packages(file);
    require(nodes.size() == 1 && nodes.front().node_id == "custom:hello", "one custom node");
    const alfs::core::PackageNode &node = nodes.front();
    require(node.version == "2.4.1", "the version comes from the lock");
    require(node.artifacts.size() == 2 && node.artifacts.front().filename == "hello-2.4.1.tar.xz" &&
                node.artifacts.front().checksum == kDigest &&
                node.artifacts.front().hash_algo == "sha256" &&
                node.artifacts.back().filename == "hello-fix.patch",
            "the locked archive comes first, the recipe's patch after it");
}

/// @brief Checks that a Cargo recipe's locked crates become artifacts and a vendor step.
/// @throws std::runtime_error If the node lacks the crates or the step.
void test_loader_vendors_crates()
{
    const alfs::test::TempDir dir("alfs-custom-cargo");
    const fs::path file = dir.path() / "custom.toml";
    write_text(file, "[[package]]\nid = \"hello\"\nbuild = \"cargo\"\n"
                     "source = { type = \"github\", repo = \"example/hello\" }\n");
    const alfs::core::CustomRecipe recipe = alfs::core::read_custom_recipes(file).front();
    alfs::core::CustomRelease release =
        hello_release(alfs::core::custom_source_key(*recipe.source, ""));
    release.crates = {{.name = "libc", .version = "0.2.170", .sha256 = std::string(kDigest)},
                      {.name = "serde", .version = "1.0.219", .sha256 = std::string(kDigest)}};
    alfs::core::write_custom_lock(alfs::core::custom_lock_path(file), {{"hello", release}},
                                  "custom.toml");
    const alfs::core::PackageNode node =
        alfs::parser::BookLoader::load_custom_packages(file).front();
    require(node.artifacts.size() == 3 && node.artifacts[0].filename == "hello-2.4.1.tar.xz" &&
                node.artifacts[1].filename == "libc-0.2.170.crate" &&
                node.artifacts[1].url ==
                    "https://static.crates.io/crates/libc/libc-0.2.170.crate" &&
                node.artifacts[1].checksum == kDigest &&
                node.artifacts[2].filename == "serde-1.0.219.crate",
            "the release first, then its crates");
    require(!node.steps.empty() && node.steps.front().role == alfs::core::CommandRole::Configure &&
                node.steps.front().commands.front().find("serde-1.0.219 " + std::string(kDigest)) !=
                    std::string::npos &&
                node.steps.at(1).commands.front().starts_with("cargo build"),
            "the vendor step comes before the cargo build");
}

/// @brief Checks the messages for a missing or outdated lock entry.
/// @throws std::runtime_error If the loader accepts them.
void test_loader_needs_current_lock()
{
    const alfs::test::TempDir dir("alfs-custom-stale");
    const fs::path file = dir.path() / "custom.toml";
    write_text(file, kTrackedRecipe);
    require_error([&] { static_cast<void>(alfs::parser::BookLoader::load_custom_packages(file)); },
                  "run `alfs-builder custom-update hello`", "no lock");
    alfs::core::CustomLock lock;
    lock.emplace("hello", hello_release(R"T({"repo":"example/hello","type":"github"})T"));
    alfs::core::write_custom_lock(alfs::core::custom_lock_path(file), lock, "custom.toml");
    require_error([&] { static_cast<void>(alfs::parser::BookLoader::load_custom_packages(file)); },
                  "changed since", "the series was added after the lock was written");
}

/// @brief Checks that the menu's tolerant loading lists packages without a usable lock.
/// @throws std::runtime_error If such a package is refused or gets a source.
void test_loader_lists_unlocked()
{
    const alfs::test::TempDir dir("alfs-custom-unlocked");
    const fs::path file = dir.path() / "custom.toml";
    write_text(file, kTrackedRecipe);
    std::vector<std::string> unlocked;
    const auto nodes = alfs::parser::BookLoader::load_custom_packages(file, &unlocked);
    require(nodes.size() == 1 && nodes.front().version.empty() &&
                nodes.front().artifacts.size() == 1 &&
                nodes.front().artifacts.front().filename == "hello-fix.patch",
            "the package is listed without a version or upstream source");
    require(unlocked.size() == 1 &&
                unlocked.front().find("custom-update hello") != std::string::npos,
            "one message names the fix");
    write_text(alfs::core::custom_lock_path(file), "schema = 7\n");
    unlocked.clear();
    require(alfs::parser::BookLoader::load_custom_packages(file, &unlocked).size() == 1 &&
                unlocked.size() == 2 &&
                unlocked.front().find("unknown schema") != std::string::npos,
            "an unreadable lock is reported, not thrown");
}

/// @brief Checks that the plan's configuration hash follows the lock.
/// @throws std::runtime_error If a new release leaves the hash unchanged.
void test_plan_hash_follows_lock()
{
    const alfs::test::TempDir dir("alfs-custom-hash");
    const fs::path file = dir.path() / "custom.toml";
    write_text(file, kTrackedRecipe);
    alfs::core::DistroConfig config;
    config.custom_file = file.string();
    const std::string without_lock = alfs::core::plan_config_hash(config);
    const alfs::core::CustomRecipe recipe = alfs::core::read_custom_recipes(file).front();
    alfs::core::CustomLock lock;
    lock.emplace("hello", hello_release(alfs::core::custom_source_key(*recipe.source, "")));
    const fs::path lock_path = alfs::core::custom_lock_path(file);
    alfs::core::write_custom_lock(lock_path, lock, "custom.toml");
    const std::string locked = alfs::core::plan_config_hash(config);
    require(locked != without_lock, "a lock changes the hash");
    lock.at("hello").version = "2.4.2";
    alfs::core::write_custom_lock(lock_path, lock, "custom.toml");
    require(alfs::core::plan_config_hash(config) != locked, "a new release changes the hash");
    fs::remove(lock_path);
    require(alfs::core::plan_config_hash(config) == without_lock,
            "without a lock the hash is as before");
}
} // namespace

/// @brief Runs the custom package recipe and lock tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("plain_recipe", test_plain_recipe);
    cases.run("source_tables", test_source_tables);
    cases.run("source_errors", test_source_errors);
    cases.run("tracked_recipe_errors", test_tracked_recipe_errors);
    cases.run("duplicate_ids", test_duplicate_ids);
    cases.run("artifact_errors", test_artifact_errors);
    cases.run("lock_round_trip", test_lock_round_trip);
    cases.run("lock_errors", test_lock_errors);
    cases.run("loader_uses_lock", test_loader_uses_lock);
    cases.run("loader_needs_current_lock", test_loader_needs_current_lock);
    cases.run("loader_vendors_crates", test_loader_vendors_crates);
    cases.run("loader_lists_unlocked", test_loader_lists_unlocked);
    cases.run("plan_hash_follows_lock", test_plan_hash_follows_lock);
    return cases.finish();
}
