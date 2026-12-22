#include "alfs/core/Config.hpp"
#include "alfs/core/KernelVersion.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/parser/EntityResolver.hpp"
#include "alfs/runner/KernelRelease.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

namespace fs = std::filesystem;
using alfs::core::KernelLock;

/// @brief A canned kernel.org releases.json: 7.4.2 stable, two longterm series, one EOL.
const std::string kReleases = R"({
  "latest_stable": {"version": "7.4.2"},
  "releases": [
    {"moniker": "mainline", "version": "7.5-rc3", "iseol": false},
    {"moniker": "stable", "version": "7.4.2", "iseol": false},
    {"moniker": "longterm", "version": "7.1.40", "iseol": true},
    {"moniker": "longterm", "version": "6.18.30", "iseol": false},
    {"moniker": "longterm", "version": "6.12.80", "iseol": false},
    {"moniker": "linux-next", "version": "next-20261214", "iseol": false}
  ]
})";

/// @brief Digest of the canned 7.4.2 tarball.
const std::string kDigest742 = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
/// @brief Digest of the canned 6.18.30 tarball.
const std::string kDigest618 = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";

/// @brief A canned, clear-signed sha256sums.asc listing.
const std::string kSums = "-----BEGIN PGP SIGNED MESSAGE-----\n"
                          "Hash: SHA256\n\n"
                          "aaaa  linux-7.4.2.tar.gz\n" +
                          kDigest742 + "  linux-7.4.2.tar.xz\n" + std::string(64, 'b') +
                          "  linux-7.4.tar.xz\n" + kDigest618 +
                          "  linux-6.18.30.tar.xz\r\n"
                          "-----BEGIN PGP SIGNATURE-----\nxyz\n-----END PGP SIGNATURE-----\n";

/// @brief Scratch directory removed on destruction.
struct TemporaryDirectory
{
    fs::path path = alfs::test::make_temp_dir("alfs-next-kernel");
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

/// @brief Writes @p text to @p path, creating parent directories.
void write_file(const fs::path &path, const std::string &text)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path) << text;
}

/// @brief Tells whether @p action throws std::runtime_error.
template <typename Action>
bool throws(Action action)
{
    try
    {
        action();
    }
    catch (const std::runtime_error &)
    {
        return true;
    }
    return false;
}

/// @brief A lock for kernel @p version as `fetch` would write it.
KernelLock lock_for(const std::string &request, const std::string &version,
                    const std::string &digest)
{
    return KernelLock{.request = request,
                      .version = version,
                      .url = alfs::core::kernel_tarball_url(version),
                      .sha256 = digest,
                      .size_bytes = 163000000,
                      .resolved_at = "2026-12-15T00:00:00Z"};
}

/// @brief Checks request validation and version picking from releases.json.
/// @throws std::runtime_error If a check fails.
void test_requests_and_picking()
{
    using alfs::core::is_explicit_kernel_version;
    using alfs::core::is_valid_kernel_request;
    using alfs::core::pick_kernel_version;
    for (const char *good : {"book", "latest", "latest-lts", "7.4", "6.18.30"})
        require(is_valid_kernel_request(good),
                "book, latest, latest-lts, and X.Y or X.Y.Z versions are valid requests");
    for (const char *bad : {"", "7", "7.", ".7", "7.4.2.1", "v7.4", "7.4-rc1", "LATEST", "7..4"})
        require(!is_valid_kernel_request(bad), "a malformed kernel request is invalid");
    require(is_explicit_kernel_version("7.4") && !is_explicit_kernel_version("latest"),
            "only a version number is an explicit version");
    // A part too large for a number is no version (and no exception).
    require(!is_valid_kernel_request("99999999999999999999999.1"),
            "a version part too large for a number is no version");

    require(pick_kernel_version(kReleases, "latest") == "7.4.2",
            "latest picks the newest stable release");
    // The EOL 7.1 series loses against the newest supported longterm.
    require(pick_kernel_version(kReleases, "latest-lts") == "6.18.30",
            "latest-lts prefers the newest supported longterm series over an EOL one");
    require(pick_kernel_version("not json", "6.1.2") == "6.1.2",
            "an explicit version needs no releases.json");
    require(throws([] { (void)pick_kernel_version("not json", "latest"); }),
            "latest needs a releases.json that parses");
    require(throws([] { (void)pick_kernel_version(R"({"releases": []})", "latest-lts"); }),
            "latest-lts needs a longterm release");
    require(throws([] { (void)pick_kernel_version(R"({"latest_stable": {}})", "latest"); }),
            "latest needs a version in latest_stable");

    require(alfs::core::kernel_tarball_url("7.4") ==
                "https://www.kernel.org/pub/linux/kernel/v7.x/linux-7.4.tar.xz",
            "the tarball URL uses the major version's directory");
    require(alfs::core::kernel_sha256sums_url("6.18.30") ==
                "https://www.kernel.org/pub/linux/kernel/v6.x/sha256sums.asc",
            "the sha256sums URL uses the major version's directory");
}

/// @brief Checks the sha256sums.asc lookup.
/// @throws std::runtime_error If a check fails.
void test_find_sha256()
{
    using alfs::core::find_sha256;
    require(find_sha256(kSums, "linux-7.4.2.tar.xz") == kDigest742,
            "the digest of a three-part release is found");
    require(find_sha256(kSums, "linux-6.18.30.tar.xz") == kDigest618,
            "the digest of another release is found");
    require(find_sha256(kSums, "linux-7.4.tar.xz") == std::string(64, 'b'),
            "the digest of a two-part release is found");
    require(!find_sha256(kSums, "linux-7.4.2.tar.gz"),
            "another archive suffix has no digest"); // listed with a short digest
    require(!find_sha256(kSums, "linux-7.3.tar.xz"), "a release that is not listed has no digest");
    const std::string upper = "ABCDEF" + std::string(58, '0') + " *linux-7.0.tar.xz\n";
    require(find_sha256(upper, "linux-7.0.tar.xz") == "abcdef" + std::string(58, '0'),
            "an uppercase digest with a binary-mode marker is found in lowercase");
}

/// @brief Checks resolving a request with canned downloads.
/// @throws std::runtime_error If a check fails.
void test_resolve_kernel_lock()
{
    std::vector<std::string> asked;
    const alfs::runner::TextFetcher fetcher = [&](const std::string &url)
    {
        asked.push_back(url);
        return url == alfs::core::kKernelReleasesUrl ? kReleases : kSums;
    };
    const KernelLock latest = alfs::runner::resolve_kernel_lock(
        "latest", fetcher, [](const std::string &) { return 1234LL; });
    require(latest.request == "latest" && latest.version == "7.4.2",
            "latest resolves to the newest stable release");
    require(latest.sha256 == kDigest742 && latest.size_bytes == 1234,
            "the lock records the digest and the size");
    require(latest.url == "https://www.kernel.org/pub/linux/kernel/v7.x/linux-7.4.2.tar.xz",
            "the lock records the tarball URL");
    require(!latest.resolved_at.empty(), "the lock records when it was resolved");
    require(asked.size() == 2, "latest asks for releases.json and the sums");

    // An explicit version needs no releases.json.
    asked.clear();
    const KernelLock explicit_lock = alfs::runner::resolve_kernel_lock("7.4", fetcher);
    require(explicit_lock.version == "7.4" && explicit_lock.size_bytes == 0,
            "an explicit version has no size without a size lookup");
    require(asked.size() == 1 && asked.front().ends_with("v7.x/sha256sums.asc"),
            "an explicit version asks only for its sums");

    require(throws([&] { (void)alfs::runner::resolve_kernel_lock("7.3", fetcher); }),
            "a version without a digest in the sums is refused");
}

/// @brief Checks the lock file round trip and matching against the configuration.
/// @throws std::runtime_error If a check fails.
void test_lock_file()
{
    const TemporaryDirectory scratch;
    alfs::core::DistroConfig config;
    config.config_dir = scratch.path.string();
    const fs::path lock_path = alfs::core::version_lock_path(config);
    require(lock_path == scratch.path / "alfs-versions.lock",
            "the lock file is alfs-versions.lock next to distro.toml");
    require(!alfs::core::read_kernel_lock(lock_path), "a missing lock file gives no lock");

    // Other keys in the lock file survive a rewrite.
    write_file(lock_path, R"({"version": 1, "other": {"keep": true}})");
    const KernelLock lock = lock_for("latest", "7.4.2", kDigest742);
    alfs::core::write_kernel_lock(lock_path, lock);
    require(alfs::core::read_kernel_lock(lock_path) == lock, "the written lock reads back");
    std::ifstream input(lock_path);
    const std::string text((std::istreambuf_iterator<char>(input)), {});
    require(text.find("\"keep\": true") != std::string::npos,
            "writing the lock keeps the other entries of the file");

    // The lock gets a random temporary name: a link planted at the fixed name an
    // older writer used (alfs-versions.lock.tmp) is not written through.
    const fs::path victim = scratch.path / "victim";
    write_file(victim, "victim\n");
    fs::create_symlink(victim, lock_path.string() + ".tmp");
    alfs::core::write_kernel_lock(lock_path, lock);
    std::ifstream victim_input(victim);
    const std::string victim_text((std::istreambuf_iterator<char>(victim_input)), {});
    require(victim_text == "victim\n", "a link at the old temporary name is left alone");
    require(fs::is_regular_file(fs::symlink_status(lock_path)) &&
                alfs::core::read_kernel_lock(lock_path) == lock,
            "the lock is a regular file with the new entry");
    fs::remove(lock_path.string() + ".tmp");

    require(!alfs::core::matching_kernel_lock(config),
            "kernel_version book matches no lock"); // kernel_version = "book"
    config.kernel_version = "latest";
    require(alfs::core::matching_kernel_lock(config) == lock,
            "latest matches the lock resolved from latest");
    config.kernel_version = "latest-lts";
    require(!alfs::core::matching_kernel_lock(config), "another request does not match the lock");
    config.kernel_version = "7.4.2";
    require(alfs::core::matching_kernel_lock(config) == lock,
            "the locked version matches the lock");
    config.kernel_version = "7.4";
    require(!alfs::core::matching_kernel_lock(config),
            "a version other than the locked one does not match");

    write_file(lock_path, R"({"version": 1, "kernel": {"version": "7.4.2", "sha256": "x"}})");
    require(throws([&] { (void)alfs::core::read_kernel_lock(lock_path); }),
            "a lock with a malformed digest is refused");
}

/// @brief Checks the entity values and archive a lock gives the book.
/// @throws std::runtime_error If a check fails.
void test_book_overrides()
{
    const auto three =
        alfs::core::kernel_book_overrides(lock_for("latest", "7.4.2", kDigest742), true);
    require(three.entities.at("linux-version") == "7.4.2",
            "the lock sets the kernel version entity");
    require(three.entities.at("linux-majmin-version") == "7.4",
            "the lock sets the major.minor entity");
    require(three.entities.at("linux-patch-version") == "2", "the lock sets the patch entity");
    require(three.entities.at("linux-md5").empty(), "the lock clears the book's MD5");
    require(three.entities.at("linux-size") == "159180 KB", "the lock sets the size in KB");
    require(three.book_value_pages.empty(), "following the headers overrides no book value");
    require(three.artifacts.size() == 1, "the lock gives one artifact");
    require(three.artifacts.front().filename == "linux-7.4.2.tar.xz",
            "the artifact is the locked tarball");
    require(three.artifacts.front().hash_algo == "sha256", "the artifact is checked with SHA-256");
    require(three.artifacts.front().checksum == kDigest742, "the artifact has the locked digest");

    KernelLock two = lock_for("7.4", "7.4", std::string(64, 'b'));
    two.size_bytes = 0;
    const auto two_part = alfs::core::kernel_book_overrides(two, false);
    require(two_part.entities.at("linux-version") == "7.4",
            "a two-part lock sets the version entity");
    require(two_part.entities.at("linux-patch-version").empty(),
            "a two-part version has an empty patch entity");
    require(two_part.entities.at("linux-size") == "unknown", "an unknown size is shown as unknown");
    require(two_part.book_value_pages == std::vector<std::string>{"ch-tools-linux-headers"},
            "kernel_headers book keeps the headers page's book values");
}

/// @brief Checks parsing and rejecting the [system] keys, and the plan staleness hash.
/// @throws std::runtime_error If a check fails.
void test_config_and_plan_hash()
{
    const TemporaryDirectory scratch;
    const fs::path config_path = scratch.path / "distro.toml";
    write_file(config_path,
               "[system]\nkernel_version = \"latest-lts\"\nkernel_headers = \"book\"\n");
    alfs::core::DistroConfig config =
        alfs::core::DistroConfig::load_from_file(config_path.string());
    require(config.kernel_version == "latest-lts" && config.kernel_headers == "book",
            "kernel_version and kernel_headers load");
    require(fs::path(config.config_dir) == scratch.path,
            "config_dir is the configuration's directory");
    require(config.to_toml().find("kernel_version = 'latest-lts'") != std::string::npos,
            "kernel_version is saved");

    for (const char *bad :
         {"kernel_version = \"7\"", "kernel_version = \"newest\"", "kernel_headers = \"latest\""})
    {
        write_file(config_path, std::string("[system]\n") + bad + "\n");
        require(
            throws([&] { (void)alfs::core::DistroConfig::load_from_file(config_path.string()); }),
            "a malformed kernel_version or kernel_headers is refused");
    }

    config.kernel_version = "latest";
    const std::string unresolved = alfs::core::plan_config_hash(config);
    alfs::core::write_kernel_lock(alfs::core::version_lock_path(config),
                                  lock_for("latest", "7.4.2", kDigest742));
    const std::string first = alfs::core::plan_config_hash(config);
    alfs::core::write_kernel_lock(alfs::core::version_lock_path(config),
                                  lock_for("latest", "7.4.3", kDigest618));
    const std::string second = alfs::core::plan_config_hash(config);
    require(unresolved != first && first != second,
            "resolving the lock and a new lock each change the config hash");
    // The book kernel ignores a lock file left behind.
    config.kernel_version = "book";
    const std::string book = alfs::core::plan_config_hash(config);
    fs::remove(alfs::core::version_lock_path(config));
    require(alfs::core::plan_config_hash(config) == book,
            "kernel_version book ignores the lock in the config hash");
}

/// @brief Checks that pinned entities win over later declarations.
/// @throws std::runtime_error If a check fails.
void test_pin_entity()
{
    const TemporaryDirectory scratch;
    write_file(scratch.path / "packages.ent", "<!ENTITY linux-version \"7.3.6\">\n"
                                              "<!ENTITY linux-tar \"linux-&linux-version;\">\n");
    alfs::parser::EntityResolver entities;
    entities.pin_entity("linux-version", "7.4.2");
    entities.load_book_entities(scratch.path);
    require(entities.expand("&linux-version;") == "7.4.2",
            "a pinned entity wins over the book's declaration");
    require(entities.expand("<p>&linux-tar;</p>") == "<p>linux-7.4.2</p>",
            "entities built on a pinned one follow it");
}

/// @brief A minimal LFS book: the materials page, the headers page and the kernel page.
void write_fixture_book(const fs::path &root)
{
    write_file(root / "packages.ent",
               R"(<!ENTITY kernel "https://downloads.test/">
<!ENTITY linux-major-version "7">
<!ENTITY linux-minor-version "3">
<!ENTITY linux-majmin-version "&linux-major-version;.&linux-minor-version;">
<!ENTITY linux-patch-version "6">
<!ENTITY linux-version "&linux-major-version;.&linux-minor-version;.&linux-patch-version;">
<!ENTITY linux-size "158,802 KB">
<!ENTITY linux-url "&kernel;linux/kernel/v&linux-major-version;.x/linux-&linux-version;.tar.xz">
<!ENTITY linux-md5 "1b51eab245496f23a008bb77edaa5d38">
)");
    write_file(root / "chapter03" / "packages.xml", R"(<sect1><variablelist>
  <varlistentry><term>Linux (&linux-version;) - <token>&linux-size;</token>:</term><listitem>
    <para>Download: <ulink url="&linux-url;"/></para>
    <para>MD5 sum: <literal>&linux-md5;</literal></para>
  </listitem></varlistentry>
</variablelist></sect1>)");
    write_file(
        root / "chapter05" / "linux-headers.xml",
        R"(<sect1 id="ch-tools-linux-headers"><title>Linux-&linux-version; API Headers</title>
  <sect2 role="package"/>
  <sect2 role="installation">
    <screen><userinput>echo headers &linux-version;</userinput></screen>
  </sect2>
</sect1>)");
    write_file(root / "chapter10" / "kernel.xml",
               R"(<sect1 id="ch-bootable-kernel"><title>Linux-&linux-version;</title>
  <sect2 role="package"/>
  <sect2 role="installation">
    <screen><userinput>echo kernel &linux-version; &linux-majmin-version;</userinput></screen>
  </sect2>
</sect1>)");
}

/// @brief The node with xml id @p id, with its commands joined.
struct LoadedNode
{
    std::string commands;
    std::string url;
    std::string hash_algo;
    std::string checksum;
};

/// @brief Loads the fixture book with @p overrides and describes node @p id.
/// @throws std::runtime_error If a check fails.
LoadedNode load_node(const fs::path &root, const alfs::core::BookOverrides &overrides,
                     const std::string &id)
{
    auto loader = alfs::parser::make_book_loader(alfs::core::BookSource::LFS);
    loader->set_overrides(overrides);
    const auto nodes = loader->load_book_directory(root);
    const auto node = std::ranges::find(nodes, id, &alfs::core::PackageNode::xml_id);
    require(node != nodes.end(), "the fixture node is loaded");
    LoadedNode loaded;
    for (const auto &step : node->steps)
        for (const auto &command : step.commands)
            loaded.commands += command + "\n";
    const auto tarball = std::ranges::find_if(node->artifacts, [](const auto &artifact)
                                              { return artifact.filename.starts_with("linux-"); });
    require(tarball != node->artifacts.end(), "the fixture node has a kernel tarball");
    loaded.url = tarball->url;
    loaded.hash_algo = tarball->hash_algo;
    loaded.checksum = tarball->checksum;
    return loaded;
}

/// @brief Checks that the book loader applies a kernel override, with and without the headers.
/// @throws std::runtime_error If a check fails.
void test_book_loader_overrides()
{
    const TemporaryDirectory scratch;
    write_fixture_book(scratch.path);

    const LoadedNode book = load_node(scratch.path, {}, "ch-bootable-kernel");
    require(book.commands.find("echo kernel 7.3.6 7.3") != std::string::npos,
            "the book's kernel version is used without an override");
    require(book.hash_algo == "md5" && book.checksum == "1b51eab245496f23a008bb77edaa5d38",
            "the book's MD5 is used without an override");

    const KernelLock lock = lock_for("latest", "7.4.2", kDigest742);
    const auto follow = alfs::core::kernel_book_overrides(lock, true);
    const LoadedNode kernel = load_node(scratch.path, follow, "ch-bootable-kernel");
    require(kernel.commands.find("echo kernel 7.4.2 7.4") != std::string::npos,
            "the override sets the kernel version in the commands");
    require(kernel.url == lock.url, "the override sets the tarball URL");
    require(kernel.hash_algo == "sha256" && kernel.checksum == kDigest742,
            "the override sets the SHA-256 digest");
    const LoadedNode headers = load_node(scratch.path, follow, "ch-tools-linux-headers");
    require(headers.commands.find("echo headers 7.4.2") != std::string::npos,
            "following headers use the locked version");
    require(headers.checksum == kDigest742, "following headers use the locked digest");

    // kernel_headers = "book": the headers keep the book's version and archive.
    const auto apart = alfs::core::kernel_book_overrides(lock, false);
    const LoadedNode book_headers = load_node(scratch.path, apart, "ch-tools-linux-headers");
    require(book_headers.commands.find("echo headers 7.3.6") != std::string::npos,
            "kernel_headers book keeps the book's headers version");
    require(book_headers.url.ends_with("linux-7.3.6.tar.xz"),
            "kernel_headers book keeps the book's headers tarball");
    require(book_headers.hash_algo == "md5", "kernel_headers book keeps the book's MD5");
    const LoadedNode new_kernel = load_node(scratch.path, apart, "ch-bootable-kernel");
    require(new_kernel.commands.find("echo kernel 7.4.2") != std::string::npos,
            "the kernel follows the lock when the headers do not");
    require(new_kernel.checksum == kDigest742,
            "the kernel gets the locked digest when the headers do not");
}
} // namespace

/// @brief Runs the kernel version override tests.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("requests_and_picking", test_requests_and_picking);
    cases.run("find_sha256", test_find_sha256);
    cases.run("resolve_kernel_lock", test_resolve_kernel_lock);
    cases.run("lock_file", test_lock_file);
    cases.run("book_overrides", test_book_overrides);
    cases.run("config_and_plan_hash", test_config_and_plan_hash);
    cases.run("pin_entity", test_pin_entity);
    cases.run("book_loader_overrides", test_book_loader_overrides);
    return cases.finish();
}
