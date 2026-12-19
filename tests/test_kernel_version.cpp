#include "alfs/core/Config.hpp"
#include "alfs/core/KernelVersion.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/parser/EntityResolver.hpp"
#include "alfs/runner/KernelRelease.hpp"

#include <algorithm>
#include <cassert>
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
void test_requests_and_picking()
{
    using alfs::core::is_explicit_kernel_version;
    using alfs::core::is_valid_kernel_request;
    using alfs::core::pick_kernel_version;
    for (const char *good : {"book", "latest", "latest-lts", "7.4", "6.18.30"})
        assert(is_valid_kernel_request(good));
    for (const char *bad : {"", "7", "7.", ".7", "7.4.2.1", "v7.4", "7.4-rc1", "LATEST", "7..4"})
        assert(!is_valid_kernel_request(bad));
    assert(is_explicit_kernel_version("7.4") && !is_explicit_kernel_version("latest"));
    // A part too large for a number is no version (and no exception).
    assert(!is_valid_kernel_request("99999999999999999999999.1"));

    assert(pick_kernel_version(kReleases, "latest") == "7.4.2");
    // The EOL 7.1 series loses against the newest supported longterm.
    assert(pick_kernel_version(kReleases, "latest-lts") == "6.18.30");
    assert(pick_kernel_version("not json", "6.1.2") == "6.1.2");
    assert(throws([] { (void)pick_kernel_version("not json", "latest"); }));
    assert(throws([] { (void)pick_kernel_version(R"({"releases": []})", "latest-lts"); }));
    assert(throws([] { (void)pick_kernel_version(R"({"latest_stable": {}})", "latest"); }));

    assert(alfs::core::kernel_tarball_url("7.4") ==
           "https://www.kernel.org/pub/linux/kernel/v7.x/linux-7.4.tar.xz");
    assert(alfs::core::kernel_sha256sums_url("6.18.30") ==
           "https://www.kernel.org/pub/linux/kernel/v6.x/sha256sums.asc");
}

/// @brief Checks the sha256sums.asc lookup.
void test_find_sha256()
{
    using alfs::core::find_sha256;
    assert(find_sha256(kSums, "linux-7.4.2.tar.xz") == kDigest742);
    assert(find_sha256(kSums, "linux-6.18.30.tar.xz") == kDigest618);
    assert(find_sha256(kSums, "linux-7.4.tar.xz") == std::string(64, 'b'));
    assert(!find_sha256(kSums, "linux-7.4.2.tar.gz")); // listed with a short digest
    assert(!find_sha256(kSums, "linux-7.3.tar.xz"));
    const std::string upper = "ABCDEF" + std::string(58, '0') + " *linux-7.0.tar.xz\n";
    assert(find_sha256(upper, "linux-7.0.tar.xz") == "abcdef" + std::string(58, '0'));
}

/// @brief Checks resolving a request with canned downloads.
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
    assert(latest.request == "latest" && latest.version == "7.4.2");
    assert(latest.sha256 == kDigest742 && latest.size_bytes == 1234);
    assert(latest.url == "https://www.kernel.org/pub/linux/kernel/v7.x/linux-7.4.2.tar.xz");
    assert(!latest.resolved_at.empty());
    assert(asked.size() == 2);

    // An explicit version needs no releases.json.
    asked.clear();
    const KernelLock explicit_lock = alfs::runner::resolve_kernel_lock("7.4", fetcher);
    assert(explicit_lock.version == "7.4" && explicit_lock.size_bytes == 0);
    assert(asked.size() == 1 && asked.front().ends_with("v7.x/sha256sums.asc"));

    assert(throws([&] { (void)alfs::runner::resolve_kernel_lock("7.3", fetcher); }));
}

/// @brief Checks the lock file round trip and matching against the configuration.
void test_lock_file()
{
    const TemporaryDirectory scratch;
    alfs::core::DistroConfig config;
    config.config_dir = scratch.path.string();
    const fs::path lock_path = alfs::core::version_lock_path(config);
    assert(lock_path == scratch.path / "alfs-versions.lock");
    assert(!alfs::core::read_kernel_lock(lock_path));

    // Other keys in the lock file survive a rewrite.
    write_file(lock_path, R"({"version": 1, "other": {"keep": true}})");
    const KernelLock lock = lock_for("latest", "7.4.2", kDigest742);
    alfs::core::write_kernel_lock(lock_path, lock);
    assert(alfs::core::read_kernel_lock(lock_path) == lock);
    std::ifstream input(lock_path);
    const std::string text((std::istreambuf_iterator<char>(input)), {});
    assert(text.find("\"keep\": true") != std::string::npos);

    // The lock gets a random temporary name: a link planted at the fixed name an
    // older writer used (alfs-versions.lock.tmp) is not written through.
    const fs::path victim = scratch.path / "victim";
    write_file(victim, "victim\n");
    fs::create_symlink(victim, lock_path.string() + ".tmp");
    alfs::core::write_kernel_lock(lock_path, lock);
    std::ifstream victim_input(victim);
    const std::string victim_text((std::istreambuf_iterator<char>(victim_input)), {});
    alfs::test::require(victim_text == "victim\n",
                        "a link at the old temporary name is left alone");
    alfs::test::require(fs::is_regular_file(fs::symlink_status(lock_path)) &&
                            alfs::core::read_kernel_lock(lock_path) == lock,
                        "the lock is a regular file with the new entry");
    fs::remove(lock_path.string() + ".tmp");

    assert(!alfs::core::matching_kernel_lock(config)); // kernel_version = "book"
    config.kernel_version = "latest";
    assert(alfs::core::matching_kernel_lock(config) == lock);
    config.kernel_version = "latest-lts";
    assert(!alfs::core::matching_kernel_lock(config));
    config.kernel_version = "7.4.2";
    assert(alfs::core::matching_kernel_lock(config) == lock);
    config.kernel_version = "7.4";
    assert(!alfs::core::matching_kernel_lock(config));

    write_file(lock_path, R"({"version": 1, "kernel": {"version": "7.4.2", "sha256": "x"}})");
    assert(throws([&] { (void)alfs::core::read_kernel_lock(lock_path); }));
}

/// @brief Checks the entity values and archive a lock gives the book.
void test_book_overrides()
{
    const auto three =
        alfs::core::kernel_book_overrides(lock_for("latest", "7.4.2", kDigest742), true);
    assert(three.entities.at("linux-version") == "7.4.2");
    assert(three.entities.at("linux-majmin-version") == "7.4");
    assert(three.entities.at("linux-patch-version") == "2");
    assert(three.entities.at("linux-md5").empty());
    assert(three.entities.at("linux-size") == "159180 KB");
    assert(three.book_value_pages.empty());
    assert(three.artifacts.size() == 1);
    assert(three.artifacts.front().filename == "linux-7.4.2.tar.xz");
    assert(three.artifacts.front().hash_algo == "sha256");
    assert(three.artifacts.front().checksum == kDigest742);

    KernelLock two = lock_for("7.4", "7.4", std::string(64, 'b'));
    two.size_bytes = 0;
    const auto two_part = alfs::core::kernel_book_overrides(two, false);
    assert(two_part.entities.at("linux-version") == "7.4");
    assert(two_part.entities.at("linux-patch-version").empty());
    assert(two_part.entities.at("linux-size") == "unknown");
    assert(two_part.book_value_pages == std::vector<std::string>{"ch-tools-linux-headers"});
}

/// @brief Checks parsing and rejecting the [system] keys, and the plan staleness hash.
void test_config_and_plan_hash()
{
    const TemporaryDirectory scratch;
    const fs::path config_path = scratch.path / "distro.toml";
    write_file(config_path,
               "[system]\nkernel_version = \"latest-lts\"\nkernel_headers = \"book\"\n");
    alfs::core::DistroConfig config =
        alfs::core::DistroConfig::load_from_file(config_path.string());
    assert(config.kernel_version == "latest-lts" && config.kernel_headers == "book");
    assert(fs::path(config.config_dir) == scratch.path);
    assert(config.to_toml().find("kernel_version = 'latest-lts'") != std::string::npos);

    for (const char *bad :
         {"kernel_version = \"7\"", "kernel_version = \"newest\"", "kernel_headers = \"latest\""})
    {
        write_file(config_path, std::string("[system]\n") + bad + "\n");
        assert(
            throws([&] { (void)alfs::core::DistroConfig::load_from_file(config_path.string()); }));
    }

    config.kernel_version = "latest";
    const std::string unresolved = alfs::core::plan_config_hash(config);
    alfs::core::write_kernel_lock(alfs::core::version_lock_path(config),
                                  lock_for("latest", "7.4.2", kDigest742));
    const std::string first = alfs::core::plan_config_hash(config);
    alfs::core::write_kernel_lock(alfs::core::version_lock_path(config),
                                  lock_for("latest", "7.4.3", kDigest618));
    const std::string second = alfs::core::plan_config_hash(config);
    assert(unresolved != first && first != second);
    // The book kernel ignores a lock file left behind.
    config.kernel_version = "book";
    const std::string book = alfs::core::plan_config_hash(config);
    fs::remove(alfs::core::version_lock_path(config));
    assert(alfs::core::plan_config_hash(config) == book);
}

/// @brief Checks that pinned entities win over later declarations.
void test_pin_entity()
{
    const TemporaryDirectory scratch;
    write_file(scratch.path / "packages.ent", "<!ENTITY linux-version \"7.3.6\">\n"
                                              "<!ENTITY linux-tar \"linux-&linux-version;\">\n");
    alfs::parser::EntityResolver entities;
    entities.pin_entity("linux-version", "7.4.2");
    entities.load_book_entities(scratch.path);
    assert(entities.expand("&linux-version;") == "7.4.2");
    assert(entities.expand("<p>&linux-tar;</p>") == "<p>linux-7.4.2</p>");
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
LoadedNode load_node(const fs::path &root, const alfs::core::BookOverrides &overrides,
                     const std::string &id)
{
    auto loader = alfs::parser::make_book_loader(alfs::core::BookSource::LFS);
    loader->set_overrides(overrides);
    const auto nodes = loader->load_book_directory(root);
    const auto node = std::ranges::find(nodes, id, &alfs::core::PackageNode::xml_id);
    assert(node != nodes.end());
    LoadedNode loaded;
    for (const auto &step : node->steps)
        for (const auto &command : step.commands)
            loaded.commands += command + "\n";
    const auto tarball = std::ranges::find_if(node->artifacts, [](const auto &artifact)
                                              { return artifact.filename.starts_with("linux-"); });
    assert(tarball != node->artifacts.end());
    loaded.url = tarball->url;
    loaded.hash_algo = tarball->hash_algo;
    loaded.checksum = tarball->checksum;
    return loaded;
}

/// @brief Checks that the book loader applies a kernel override, with and without the headers.
void test_book_loader_overrides()
{
    const TemporaryDirectory scratch;
    write_fixture_book(scratch.path);

    const LoadedNode book = load_node(scratch.path, {}, "ch-bootable-kernel");
    assert(book.commands.find("echo kernel 7.3.6 7.3") != std::string::npos);
    assert(book.hash_algo == "md5" && book.checksum == "1b51eab245496f23a008bb77edaa5d38");

    const KernelLock lock = lock_for("latest", "7.4.2", kDigest742);
    const auto follow = alfs::core::kernel_book_overrides(lock, true);
    const LoadedNode kernel = load_node(scratch.path, follow, "ch-bootable-kernel");
    assert(kernel.commands.find("echo kernel 7.4.2 7.4") != std::string::npos);
    assert(kernel.url == lock.url);
    assert(kernel.hash_algo == "sha256" && kernel.checksum == kDigest742);
    const LoadedNode headers = load_node(scratch.path, follow, "ch-tools-linux-headers");
    assert(headers.commands.find("echo headers 7.4.2") != std::string::npos);
    assert(headers.checksum == kDigest742);

    // kernel_headers = "book": the headers keep the book's version and archive.
    const auto apart = alfs::core::kernel_book_overrides(lock, false);
    const LoadedNode book_headers = load_node(scratch.path, apart, "ch-tools-linux-headers");
    assert(book_headers.commands.find("echo headers 7.3.6") != std::string::npos);
    assert(book_headers.url.ends_with("linux-7.3.6.tar.xz"));
    assert(book_headers.hash_algo == "md5");
    const LoadedNode new_kernel = load_node(scratch.path, apart, "ch-bootable-kernel");
    assert(new_kernel.commands.find("echo kernel 7.4.2") != std::string::npos);
    assert(new_kernel.checksum == kDigest742);
}
} // namespace

/// @brief Runs the kernel version override tests.
int main()
{
    test_requests_and_picking();
    test_find_sha256();
    test_resolve_kernel_lock();
    test_lock_file();
    test_book_overrides();
    test_config_and_plan_hash();
    test_pin_entity();
    test_book_loader_overrides();
    std::cout << "Kernel version tests passed\n";
    return 0;
}
