#include "alfs/core/BookSource.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/parser/BookRefs.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::test::require;

using alfs::parser::RevisionRef;
using alfs::parser::RevisionRefKind;

/// @brief Runs a shell command and fails the test when it fails.
/// @param command Command line.
/// @throws std::runtime_error If the command exits with an error.
void run_or_fail(const std::string &command)
{
    // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe): test fixture setup.
    if (std::system(command.c_str()) != 0)
    {
        throw std::runtime_error("Command failed: " + command);
    }
}

/// @brief Returns the names of entries in order.
/// @param refs Entries.
/// @return Names.
/// @throws None.
std::vector<std::string> names(const std::vector<RevisionRef> &refs)
{
    std::vector<std::string> result;
    result.reserve(refs.size());
    for (const RevisionRef &ref : refs)
    {
        result.push_back(ref.name);
    }
    return result;
}

/// @brief Creates an origin repository with 60 dated commits, tags, and branches.
///
/// @details Commit `n` (1..60) is dated day `n` of 2026 and has the subject
/// `Change n`. `r1.0` (lightweight) tags commit 10, `r2.0` (annotated) commit
/// 50, `junk-tag` commit 30. Branch `12.4` ends at commit 40 and
/// `work/feature` at a commit dated day 70; `trunk` ends at commit 60.
///
/// @param origin Directory to create.
/// @throws std::runtime_error If git fails.
void create_origin(const std::filesystem::path &origin)
{
    const std::string git =
        "git -c user.name=alfs -c user.email=alfs@example.invalid -C '" + origin.string() + "' ";
    const std::string day = "$((1767225600 + $i * 86400)) +0000";
    run_or_fail("git init -q -b trunk '" + origin.string() + "'");
    run_or_fail("for i in $(seq 1 60); do GIT_AUTHOR_DATE=\"" + day + "\" GIT_COMMITTER_DATE=\"" +
                day + "\" " + git + "commit -q --allow-empty -m \"Change $i\" || exit 1; " +
                "case $i in 10) " + git + "tag r1.0;; 30) " + git + "tag junk-tag;; 40) " + git +
                "branch 12.4;; 50) GIT_COMMITTER_DATE=\"" + day + "\" " + git +
                "tag -a -m release r2.0;; esac; done");
    run_or_fail(git + "switch -q -c work/feature && i=70 && GIT_COMMITTER_DATE=\"" + day + "\" " +
                git + "commit -q --allow-empty -m 'Feature work' && " + git + "switch -q trunk");
}

/// @brief Checks the branch, tag, and commit lists against a full clone.
/// @param clone Full clone of the origin.
/// @throws std::runtime_error If a check fails.
void test_lists(const std::filesystem::path &clone)
{
    const std::vector<RevisionRef> branches = alfs::parser::list_branches(clone);
    require(names(branches) == std::vector<std::string>{"work/feature", "trunk", "12.4"},
            "branches are listed newest first");
    require(branches[1].date == "2026-03-02" && branches[1].subject == "Change 60",
            "a branch row shows its commit's date and subject");

    const std::vector<RevisionRef> tags = alfs::parser::list_tags(clone);
    require(names(tags) == std::vector<std::string>{"r2.0", "junk-tag", "r1.0"},
            "tags are listed newest first");
    // The annotated tag is listed with the commit it points to.
    require(tags[0].subject == "Change 50" && tags[0].hash.size() == 40,
            "an annotated tag is listed with the commit it points to");

    const std::vector<RevisionRef> page =
        alfs::parser::list_commits(clone, "trunk", alfs::parser::kRevisionPageSize);
    require(page.size() == alfs::parser::kRevisionPageSize, "the commit list stops at one page");
    require(page.front().subject == "Change 60" && page.back().subject == "Change 11",
            "the commit page runs from the newest commit down");
    require(page.front().name.size() == 7 && page.front().hash.starts_with(page.front().name),
            "a commit is named by its 7-character short hash");
    require(alfs::parser::list_commits(clone, "trunk", 100).size() == 60,
            "the commit list returns every commit when the limit allows");
    require(alfs::parser::list_commits(clone, "12.4", 5).front().subject == "Change 40",
            "another branch lists its own commits");
    // An unknown or invalid branch falls back to the default branch.
    require(alfs::parser::list_commits(clone, "-x", 1).front().subject == "Change 60",
            "an invalid branch falls back to the default branch");

    const std::optional<RevisionRef> head = alfs::parser::read_head_commit(clone);
    require(head && head->subject == "Change 60", "the head commit is read");
}

/// @brief Checks filtering by name, subject, and hash prefix.
/// @param clone Full clone of the origin.
/// @throws std::runtime_error If a check fails.
void test_filter(const std::filesystem::path &clone)
{
    const std::vector<RevisionRef> commits = alfs::parser::list_commits(clone, "", 100);
    require(alfs::parser::filter_revision_refs(commits, "").size() == 60,
            "an empty filter keeps every commit");
    require(names(alfs::parser::filter_revision_refs(commits, "change 5")).size() == 11,
            "the filter matches subjects without regard to case");
    const std::string prefix = commits[7].hash.substr(0, 10);
    const std::vector<RevisionRef> by_hash = alfs::parser::filter_revision_refs(commits, prefix);
    require(by_hash.size() == 1 && by_hash[0].hash == commits[7].hash,
            "a hash prefix finds its commit");
    const std::vector<RevisionRef> tags = alfs::parser::list_tags(clone);
    require(names(alfs::parser::filter_revision_refs(tags, "R2")) ==
                std::vector<std::string>{"r2.0"},
            "the filter matches tag names without regard to case");
    require(alfs::parser::filter_revision_refs(tags, "nothing").empty(),
            "a filter that matches nothing gives an empty list");
}

/// @brief Checks pin validation, its row status, and the rejection of option-like values.
/// @param clone Full clone of the origin.
/// @throws std::runtime_error If a check fails.
void test_validation(const std::filesystem::path &clone)
{
    const std::optional<RevisionRef> release = alfs::parser::resolve_book_revision(clone, "r2.0");
    require(release && release->subject == "Change 50" && release->name == "r2.0",
            "a tag pin resolves to its commit, named after the tag");
    require(alfs::parser::describe_revision(*release) ==
                release->hash.substr(0, 7) + " (2026-02-20) Change 50",
            "a resolved revision is described by short hash, date, and subject");
    const std::optional<RevisionRef> branch = alfs::parser::resolve_book_revision(clone, "12.4");
    require(branch && branch->subject == "Change 40",
            "a branch pin resolves to the branch's commit");
    require(alfs::parser::resolve_book_revision(clone, release->hash.substr(0, 12)).has_value(),
            "a hash prefix pin resolves");
    require(!alfs::parser::resolve_book_revision(clone, "no-such-tag"),
            "an unknown tag does not resolve");
    require(!alfs::parser::resolve_book_revision(clone, ""), "an empty pin does not resolve");
    // Option-like values never reach Git.
    for (const char *value : {"-n", "--all", "--output=/tmp/x", "-1"})
    {
        require(!alfs::parser::resolve_book_revision(clone, value),
                "an option-like pin never reaches Git");
    }
    require(!alfs::parser::resolve_book_revision(clone.parent_path() / "missing", "r2.0"),
            "a missing checkout resolves nothing");

    require(alfs::parser::describe_pin_status(clone, "").empty(), "no pin shows no status");
    const std::string same = alfs::parser::describe_pin_status(clone, "trunk");
    require(same.starts_with("→ ") && same.find("⚠") == std::string::npos,
            "a pin matching the checkout shows an arrow and no warning");
    const std::string differs = alfs::parser::describe_pin_status(clone, "r1.0");
    require(differs.find("(2026-01-11)") != std::string::npos,
            "a pin that differs shows its commit date");
    require(differs.find("checkout differs, run fetch") != std::string::npos,
            "a pin that differs asks for a fetch");
    require(alfs::parser::describe_pin_status(clone, "nope").find("not in the local checkout") !=
                std::string::npos,
            "a pin missing from the checkout is reported");
    require(alfs::parser::describe_pin_status(clone.parent_path() / "missing", "r1.0")
                    .find("not fetched") != std::string::npos,
            "a pin of a book that was never fetched is reported");
}

/// @brief Checks that fetching a shallow single-branch clone adds refs but keeps the checkout.
/// @param origin Origin repository.
/// @param shallow Directory for the shallow clone.
/// @throws std::runtime_error If git fails or a check fails.
void test_fetch(const std::filesystem::path &origin, const std::filesystem::path &shallow)
{
    run_or_fail("git clone -q --depth 1 --single-branch --no-tags --branch 12.4 'file://" +
                origin.string() + "' '" + shallow.string() + "'");
    require(names(alfs::parser::list_branches(shallow)) == std::vector<std::string>{"12.4"},
            "the shallow clone has only its own branch");
    require(alfs::parser::list_tags(shallow).empty(), "the shallow clone has no tags");
    const std::optional<RevisionRef> before = alfs::parser::read_head_commit(shallow);

    alfs::parser::fetch_book_refs(shallow);
    require(alfs::parser::list_branches(shallow).size() == 3, "fetching adds the other branches");
    require(alfs::parser::list_tags(shallow).size() == 3, "fetching adds the tags");
    require(alfs::parser::read_head_commit(shallow)->hash == before->hash,
            "fetching leaves the checkout at its commit");
    // Each branch brings at least its last 50 commits.
    require(alfs::parser::list_commits(shallow, "trunk", 100).size() >=
                alfs::parser::kRevisionPageSize,
            "each fetched branch brings at least one page of commits");

    bool failed = false;
    try
    {
        alfs::parser::fetch_book_refs(shallow.parent_path() / "missing");
    }
    catch (const std::runtime_error &)
    {
        failed = true;
    }
    require(failed, "fetching refs into a missing checkout fails");
}

/// @brief Checks which branches and tags each book lists by default.
/// @throws std::invalid_argument If a book source is unknown.
/// @throws std::runtime_error If a check fails.
void test_policies()
{
    using alfs::core::BookSource;
    const auto lfs = alfs::parser::make_book_policy(BookSource::LFS);
    require(lfs->lists_revision_ref(RevisionRefKind::Branch, "trunk"), "LFS lists trunk");
    require(lfs->lists_revision_ref(RevisionRefKind::Branch, "12.4"), "LFS lists release branches");
    require(!lfs->lists_revision_ref(RevisionRefKind::Branch, "13.1-rc1"),
            "LFS leaves out release candidate branches");
    require(!lfs->lists_revision_ref(RevisionRefKind::Branch, "multilib"),
            "LFS leaves out the multilib branch");
    require(!lfs->lists_revision_ref(RevisionRefKind::Branch, "xry111/arm64"),
            "LFS leaves out personal branches");
    require(lfs->lists_revision_ref(RevisionRefKind::Tag, "r13.1"), "LFS lists release tags");
    require(!lfs->lists_revision_ref(RevisionRefKind::Tag, "ml-13.1"), "LFS leaves out MLFS tags");
    require(!lfs->is_release_tag("11.1-final"), "an LFS tag with a suffix is no release");

    const auto mlfs = alfs::parser::make_book_policy(BookSource::MLFS);
    require(mlfs->lists_revision_ref(RevisionRefKind::Branch, "multilib"),
            "MLFS lists the multilib branch");
    require(!mlfs->lists_revision_ref(RevisionRefKind::Branch, "trunk"), "MLFS leaves out trunk");
    require(mlfs->is_release_tag("ml-13.1") && mlfs->is_release_tag("ml-r12.3"),
            "ml- tags are MLFS releases");
    require(!mlfs->is_release_tag("ml-12.0rc1") && !mlfs->is_release_tag("r13.1"),
            "release candidates and LFS tags are no MLFS releases");

    const auto glfs = alfs::parser::make_book_policy(BookSource::GLFS);
    require(glfs->lists_revision_ref(RevisionRefKind::Branch, "stable"),
            "GLFS lists the stable branch");
    require(glfs->lists_revision_ref(RevisionRefKind::Tag, "13.1"), "GLFS lists release tags");
    require(!glfs->lists_revision_ref(RevisionRefKind::Tag, "#05cf7"),
            "GLFS leaves out tags that are no version");

    require(alfs::parser::is_release_name("6.1.1", ""), "a dotted version is a release name");
    require(!alfs::parser::is_release_name("13", "") && !alfs::parser::is_release_name("1..2", ""),
            "a bare number or a malformed version is no release name");
}
} // namespace

/// @brief Runs the book revision query tests against temporary repositories.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws std::runtime_error If git cannot set up a repository.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    const std::filesystem::path root = alfs::test::make_temp_dir("alfs-book-refs");
    const std::filesystem::path origin = root / "origin";
    const std::filesystem::path clone = root / "clone";
    create_origin(origin);
    run_or_fail("git clone -q '" + origin.string() + "' '" + clone.string() + "'");
    cases.run("lists", [&] { test_lists(clone); });
    cases.run("filter", [&] { test_filter(clone); });
    cases.run("validation", [&] { test_validation(clone); });
    cases.run("fetch", [&] { test_fetch(origin, root / "shallow"); });
    cases.run("policies", test_policies);
    std::filesystem::remove_all(root);
    return cases.finish();
}
