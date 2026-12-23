#include "alfs/core/BuildStep.hpp"
#include "alfs/core/CargoVendor.hpp"
#include "alfs/core/SourceArtifact.hpp"
#include "alfs/core/Subprocess.hpp"
#include "alfs/runner/ArchiveIO.hpp"

#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
namespace fs = std::filesystem;
using alfs::test::require;

/// @brief A SHA-256 written in the test lock files.
constexpr std::string_view kDigest =
    "6b86b273ff34fce19d6b804eff5a3f5747ada4eaa22f1d49c01e52ddb7875b4b";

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
/// @param path File.
/// @return Its content.
/// @throws None.
std::string read_text(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Checks which packages of a `Cargo.lock` are crates to download.
/// @throws std::runtime_error If a package is misread.
void test_parse_cargo_lock()
{
    const std::string lock = "version = 4\n\n"
                             "[[package]]\nname = \"hello\"\nversion = \"0.1.0\"\n"
                             "dependencies = [\"serde\"]\n\n"
                             "[[package]]\nname = \"serde\"\nversion = \"1.0.219\"\n"
                             "source = \"registry+https://github.com/rust-lang/crates.io-index\"\n"
                             "checksum = \"" +
                             std::string(kDigest) +
                             "\"\n\n"
                             "[[package]]\nname = \"libc\"\nversion = \"0.2.170\"\n"
                             "source = \"sparse+https://index.crates.io/\"\n"
                             "checksum = \"" +
                             std::string(kDigest) + "\"\n";
    const std::vector<alfs::core::VendoredCrate> crates = alfs::core::parse_cargo_lock(lock);
    require(crates.size() == 2 && crates[0].name == "libc" && crates[0].version == "0.2.170" &&
                crates[1].name == "serde" && crates[1].sha256 == kDigest,
            "the crates.io crates, sorted, without the project's own package");
    const std::string git = "[[package]]\nname = \"x\"\nversion = \"1.0.0\"\n"
                            "source = \"git+https://example.org/x.git#abc\"\n";
    require(error_of([&] { static_cast<void>(alfs::core::parse_cargo_lock(git)); })
                    .find("comes from git+https://example.org/x.git#abc, not crates.io") !=
                std::string::npos,
            "a Git crate is refused");
    const std::string unsummed = "[[package]]\nname = \"x\"\nversion = \"1.0.0\"\n"
                                 "source = \"registry+https://github.com/rust-lang/"
                                 "crates.io-index\"\n";
    require(error_of([&] { static_cast<void>(alfs::core::parse_cargo_lock(unsummed)); })
                    .find("no SHA-256 checksum") != std::string::npos,
            "a crate without a checksum is refused");
    const std::string bad_name = "[[package]]\nname = \"../x\"\nversion = \"1.0.0\"\n"
                                 "source = \"sparse+https://index.crates.io/\"\n"
                                 "checksum = \"" +
                                 std::string(kDigest) + "\"\n";
    require(!error_of([&] { static_cast<void>(alfs::core::parse_cargo_lock(bad_name)); }).empty(),
            "a name that could leave the vendor directory is refused");
    require(!error_of([] { static_cast<void>(alfs::core::parse_cargo_lock("[[package")); }).empty(),
            "invalid TOML is refused");
}

/// @brief Checks the lock keys and the artifact of a crate.
/// @throws std::runtime_error If a key does not read back or the artifact differs.
void test_crate_keys()
{
    const alfs::core::VendoredCrate crate{
        .name = "serde_json", .version = "1.0.140+x", .sha256 = std::string(kDigest)};
    const std::string key = alfs::core::vendored_crate_key(crate);
    require(key == "serde_json@1.0.140+x:" + std::string(kDigest), "the key: " + key);
    require(alfs::core::parse_vendored_crate_key(key) == crate, "the key reads back");
    for (const std::string_view bad : {"serde", "serde@1.0", "serde@1.0:zz", "@1.0:x", "a/b@1:x"})
        require(!alfs::core::parse_vendored_crate_key(bad), "refused: " + std::string(bad));
    const alfs::core::SourceArtifact artifact = alfs::core::crate_artifact(crate);
    require(artifact.filename == "serde_json-1.0.140+x.crate" &&
                artifact.url ==
                    "https://static.crates.io/crates/serde_json/serde_json-1.0.140+x.crate" &&
                artifact.hash_algo == "sha256" && artifact.checksum == kDigest,
            "the crate's artifact");
}

/// @brief Runs the vendor step in a source directory below a sources directory.
/// @param source_dir The package's source directory.
/// @param step The vendor step.
/// @return The result of `bash -e -c` over its commands.
/// @throws None.
alfs::core::SubprocessResult run_step(const fs::path &source_dir, const alfs::core::BuildStep &step)
{
    std::string script;
    for (const std::string &command : step.commands)
        script += command + "\n";
    alfs::core::SubprocessRequest request;
    request.argv = {"/bin/bash", "-e", "-c", script};
    request.working_directory = source_dir;
    return alfs::core::run_subprocess(request);
}

/// @brief Checks that the vendor step unpacks crates where Cargo's source replacement looks.
/// @throws std::runtime_error If the vendor directory or the Cargo configuration differ.
void test_vendor_step()
{
    const alfs::test::TempDir dir("alfs-cargo-vendor");
    const fs::path source_dir = dir.path() / "hello-1.0";
    fs::create_directories(source_dir / ".cargo");
    std::ofstream(source_dir / ".cargo" / "config.toml") << "[build]\njobs = 2\n";
    {
        alfs::runner::TarWriter writer(dir.path() / "serde-1.0.219.crate",
                                       alfs::runner::ArchiveCompression::Gzip);
        writer.add_data("serde-1.0.219/Cargo.toml", "[package]\nname = \"serde\"\n");
        writer.add_data("serde-1.0.219/src/lib.rs", "// lib\n");
        writer.close();
    }
    const std::vector<alfs::core::VendoredCrate> crates = {
        {.name = "serde", .version = "1.0.219", .sha256 = std::string(kDigest)}};
    const alfs::core::SubprocessResult result =
        run_step(source_dir, alfs::core::cargo_vendor_step(crates));
    require(result.exit_code == 0, "the vendor step succeeds: " + result.output);
    const fs::path vendored = source_dir / "vendor" / "serde-1.0.219";
    require(fs::exists(vendored / "Cargo.toml") && fs::exists(vendored / "src" / "lib.rs"),
            "the crate is unpacked without its top directory");
    require(read_text(vendored / ".cargo-checksum.json") ==
                R"({"files":{},"package":")" + std::string(kDigest) + "\"}\n",
            "the checksum file Cargo checks");
    const std::string config = read_text(source_dir / ".cargo" / "config.toml");
    require(config.starts_with("[build]\njobs = 2\n") &&
                config.find("[source.crates-io]\nreplace-with = \"alfs-vendored\"") !=
                    std::string::npos &&
                config.find("directory = \"vendor\"") != std::string::npos,
            "the project's configuration keeps its settings and gets the replacement: " + config);
    const std::vector<alfs::core::VendoredCrate> missing = {
        {.name = "absent", .version = "1.0.0", .sha256 = std::string(kDigest)}};
    require(run_step(source_dir, alfs::core::cargo_vendor_step(missing)).exit_code != 0,
            "a missing crate fails the step");
}
} // namespace

/// @brief Runs the Cargo vendoring tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("parse_cargo_lock", test_parse_cargo_lock);
    cases.run("crate_keys", test_crate_keys);
    cases.run("vendor_step", test_vendor_step);
    return cases.finish();
}
