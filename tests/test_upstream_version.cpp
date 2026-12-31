#include "alfs/core/UpstreamVersion.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "TestSupport.hpp"

namespace
{
using alfs::core::compare_versions;
using alfs::test::require;

/// @brief Checks that one version is older than another, in both argument orders.
/// @param older The older version.
/// @param newer The newer version.
/// @throws std::runtime_error If the order is wrong.
void require_older(std::string_view older, std::string_view newer)
{
    const std::string pair = std::string(older) + " < " + std::string(newer);
    require(compare_versions(older, newer) < 0, pair);
    require(compare_versions(newer, older) > 0, "reversed: " + pair);
}

/// @brief Checks the order of release numbers, pre-releases, and letter suffixes.
/// @throws std::runtime_error If an order is wrong.
void test_version_order()
{
    require_older("1.9", "1.10");
    require_older("1.0", "1.0.1");
    require_older("2.0.9", "2.1");
    require_older("1.0rc1", "1.0");
    require_older("1.0-rc2", "1.0.0");
    require_older("1.0a1", "1.0b1");
    require_older("1.0b2", "1.0rc1");
    require_older("1.0beta", "1.0pre1");
    require_older("1.0.dev3", "1.0alpha1");
    require_older("1.0.2", "1.0.2a");
    require_older("2.0-rc1", "2.0.1");
    require(compare_versions("1.01", "1.1") == 0, "leading zeros do not count");
    require(compare_versions("2.8.4", "2.8.4") == 0, "equal versions");
    require(compare_versions("1.2.3", "1_2_3") == 0, "separators do not count");
}

/// @brief Checks which versions count as pre-releases.
/// @throws std::runtime_error If a version is misread.
void test_prerelease_words()
{
    for (const std::string_view version :
         {"2.0-rc1", "2.0rc1", "1.0beta", "1.0b3", "1.0a1", "3.0.0-alpha.2", "1.0.dev4", "4.0-pre1",
          "4.1-preview", "20240101-nightly", "1.2-snapshot"})
        require(alfs::core::is_prerelease_version(version), std::string(version) + " is one");
    for (const std::string_view version : {"1.0", "1.0.2a", "2.90", "1.0.0-1", "0.16.3b"})
        require(!alfs::core::is_prerelease_version(version),
                std::string(version) + " is a release");
}

/// @brief Checks release series membership.
/// @throws std::runtime_error If a version is put into the wrong series.
void test_version_series()
{
    require(alfs::core::version_in_series("2.8.4", "2"), "2.8.4 is in series 2");
    require(alfs::core::version_in_series("2.10.1", "2.10"), "2.10.1 is in 2.10");
    require(!alfs::core::version_in_series("2.1.0", "2.10"), "2.1.0 is not in 2.10");
    require(!alfs::core::version_in_series("3.0.0", "2"), "3.0.0 is not in series 2");
    require(!alfs::core::version_in_series("2", "2.8"), "a shorter version is in no longer series");
}

/// @brief Checks the versions read from Git tags.
/// @throws std::runtime_error If a tag is misread.
void test_versions_from_tags()
{
    const std::vector<std::string> names = {"libtorrent", "SDL_image"};
    const auto from_tag = [&names](std::string_view tag)
    {
        return alfs::core::version_from_tag(tag, names);
    };
    require(from_tag("v1.2.3") == "1.2.3", "a v before the number goes");
    require(from_tag("release-5.0.3") == "5.0.3", "release- goes (qBittorrent)");
    require(from_tag("Release_2_8_4") == "2.8.4", "release_ goes and _ become dots");
    require(from_tag("libtorrent-2_0_10") == "2.0.10", "the package name goes");
    require(from_tag("SDL_image-v2.8.2") == "2.8.2", "a name with an underscore goes");
    require(from_tag("0.31.1") == "0.31.1", "a bare number stays");
    require(from_tag("1.0_rc1") == "1.0_rc1", "underscores stay when there is a dot");
    require(!from_tag("latest"), "a word gives no version");
    require(!from_tag("prerelease-2.9.0"), "an unknown prefix gives no version");
    require(!from_tag("other-1.0"), "another package's tag gives no version");
}

/// @brief Checks the versions read from file names.
/// @throws std::runtime_error If a file name is misread.
void test_versions_from_file_names()
{
    const std::vector<std::string> names = {"dnsmasq"};
    require(alfs::core::version_from_filename("dnsmasq-2.90.tar.xz", names) == "2.90",
            "name-version.tar.xz");
    require(alfs::core::version_from_filename("DNSMASQ-v2.91.tgz", names) == "2.91",
            "the name in another case and a v");
    require(!alfs::core::version_from_filename("dnsmasq-2.90.tar.xz.asc", names),
            "a signature is no source");
    require(!alfs::core::version_from_filename("dnsmasq-2.90.html", names), "a page is no source");
    require(!alfs::core::version_from_filename("other-2.90.tar.gz", names),
            "another package's file");
    require(!alfs::core::version_from_filename("dnsmasq-latest.tar.gz", names),
            "a word gives no version");
}

/// @brief Checks archive suffixes and their preference.
/// @throws std::runtime_error If a suffix is misread or misranked.
void test_archive_suffixes()
{
    require(alfs::core::source_archive_suffix("a-1.tar.xz") == ".tar.xz", ".tar.xz");
    require(alfs::core::source_archive_suffix("a-1.TGZ") == ".TGZ", "suffixes in any case");
    require(alfs::core::source_archive_suffix("a-1.tar.gz.sig").empty(), "no signature");
    require(alfs::core::source_archive_suffix(".tar.gz").empty(), "a bare suffix is no archive");
    require(alfs::core::source_archive_suffix("a.tar") == ".tar", ".tar is an archive suffix");
    require(alfs::core::source_archive_rank(".tar.xz") < alfs::core::source_archive_rank(".tar.gz"),
            ".tar.xz before .tar.gz");
    require(alfs::core::source_archive_rank(".tar.bz2") < alfs::core::source_archive_rank(".zip"),
            ".tar.bz2 before .zip");
    require(alfs::core::source_archive_rank(".tar") > alfs::core::source_archive_rank(".zip"),
            ".tar is ranked last");
    require(alfs::core::is_bare_archive_suffix(".tar"), "a bare .tar is a bare archive suffix");
    require(alfs::core::is_bare_archive_suffix(".TAR"), "a bare suffix in any case");
    require(alfs::core::is_bare_archive_suffix(".tbz2") &&
                alfs::core::is_bare_archive_suffix(".tar.lzma") &&
                alfs::core::is_bare_archive_suffix(".TBZ2"),
            "a bare .tbz2 and .tar.lzma are bare archive suffixes");
    require(!alfs::core::is_bare_archive_suffix("a.tar"),
            "a name with a stem is not a bare archive suffix");
    require(alfs::core::is_safe_source_filename("gcc-14.2.0.tar.xz") &&
                alfs::core::is_safe_source_filename(".hidden") &&
                alfs::core::is_safe_source_filename("a.tbz2"),
            "an ordinary name is a safe source file name");
    require(!alfs::core::is_safe_source_filename(".tbz2") &&
                !alfs::core::is_safe_source_filename(".tar.lzma") &&
                !alfs::core::is_safe_source_filename(".ZIP") &&
                !alfs::core::is_safe_source_filename("") &&
                !alfs::core::is_safe_source_filename(".") &&
                !alfs::core::is_safe_source_filename("sub/f.tar.xz") &&
                !alfs::core::is_safe_source_filename("..f.tar.xz"),
            "empty, dot, path, and bare-suffix names are not safe source file names");
}

/// @brief Checks versions read with a recipe's regular expression.
/// @throws std::runtime_error If a pattern is misapplied or misjudged.
void test_version_patterns()
{
    require(alfs::core::version_from_pattern("qmplay2-src-25.09.11.tar.xz",
                                             R"(qmplay2-src-([0-9.]+)\.tar\.xz)") == "25.09.11",
            "the capture group is the version");
    require(!alfs::core::version_from_pattern("qmplay2-25.09.11.tar.xz",
                                              R"(qmplay2-src-([0-9.]+)\.tar\.xz)"),
            "the whole text must match");
    require(alfs::core::version_pattern_problem("v(.+)").empty(), "a valid pattern");
    require(!alfs::core::version_pattern_problem("v.+").empty(), "a pattern needs a group");
    require(!alfs::core::version_pattern_problem("v(.+").empty(), "an invalid pattern");
}

/// @brief Checks which texts are accepted as versions.
/// @throws std::runtime_error If a text is misjudged.
void test_valid_versions()
{
    for (const std::string_view version : {"1.2.3", "2.0~rc1", "1.0+git5", "git.0123456789ab"})
        require(alfs::core::is_valid_upstream_version(version), std::string(version) + " is valid");
    for (const std::string_view version : {"", "-1", ".1", "1 2", "1/2", "1;rm", "1\n2"})
        require(!alfs::core::is_valid_upstream_version(version),
                "'" + std::string(version) + "' is not valid");
    require(!alfs::core::is_valid_upstream_version(std::string(65, '1')), "65 characters");
}
} // namespace

/// @brief Runs the upstream version tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("version_order", test_version_order);
    cases.run("prerelease_words", test_prerelease_words);
    cases.run("version_series", test_version_series);
    cases.run("versions_from_tags", test_versions_from_tags);
    cases.run("versions_from_file_names", test_versions_from_file_names);
    cases.run("archive_suffixes", test_archive_suffixes);
    cases.run("version_patterns", test_version_patterns);
    cases.run("valid_versions", test_valid_versions);
    return cases.finish();
}
