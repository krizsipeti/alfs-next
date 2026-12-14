#include "alfs/core/BookSource.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/parser/BookRefs.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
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
/// @throws None.
void test_lists(const std::filesystem::path &clone)
{
    const std::vector<RevisionRef> branches = alfs::parser::list_branches(clone);
    assert((names(branches) == std::vector<std::string>{"work/feature", "trunk", "12.4"}));
    assert(branches[1].date == "2026-03-02" && branches[1].subject == "Change 60");

    const std::vector<RevisionRef> tags = alfs::parser::list_tags(clone);
    assert((names(tags) == std::vector<std::string>{"r2.0", "junk-tag", "r1.0"}));
    // The annotated tag is listed with the commit it points to.
    assert(tags[0].subject == "Change 50" && tags[0].hash.size() == 40);

    const std::vector<RevisionRef> page =
        alfs::parser::list_commits(clone, "trunk", alfs::parser::kRevisionPageSize);
    assert(page.size() == alfs::parser::kRevisionPageSize);
    assert(page.front().subject == "Change 60" && page.back().subject == "Change 11");
    assert(page.front().name.size() == 7 && page.front().hash.starts_with(page.front().name));
    assert(alfs::parser::list_commits(clone, "trunk", 100).size() == 60);
    assert(alfs::parser::list_commits(clone, "12.4", 5).front().subject == "Change 40");
    // An unknown or invalid branch falls back to the default branch.
    assert(alfs::parser::list_commits(clone, "-x", 1).front().subject == "Change 60");

    const std::optional<RevisionRef> head = alfs::parser::read_head_commit(clone);
    assert(head && head->subject == "Change 60");
}

/// @brief Checks filtering by name, subject, and hash prefix.
/// @param clone Full clone of the origin.
/// @throws None.
void test_filter(const std::filesystem::path &clone)
{
    const std::vector<RevisionRef> commits = alfs::parser::list_commits(clone, "", 100);
    assert(alfs::parser::filter_revision_refs(commits, "").size() == 60);
    assert((names(alfs::parser::filter_revision_refs(commits, "change 5")).size() == 11));
    const std::string prefix = commits[7].hash.substr(0, 10);
    const std::vector<RevisionRef> by_hash = alfs::parser::filter_revision_refs(commits, prefix);
    assert(by_hash.size() == 1 && by_hash[0].hash == commits[7].hash);
    const std::vector<RevisionRef> tags = alfs::parser::list_tags(clone);
    assert((names(alfs::parser::filter_revision_refs(tags, "R2")) ==
            std::vector<std::string>{"r2.0"}));
    assert(alfs::parser::filter_revision_refs(tags, "nothing").empty());
}

/// @brief Checks pin validation, its row status, and the rejection of option-like values.
/// @param clone Full clone of the origin.
/// @throws None.
void test_validation(const std::filesystem::path &clone)
{
    const std::optional<RevisionRef> release = alfs::parser::resolve_book_revision(clone, "r2.0");
    assert(release && release->subject == "Change 50" && release->name == "r2.0");
    assert(alfs::parser::describe_revision(*release) ==
           release->hash.substr(0, 7) + " (2026-02-20) Change 50");
    const std::optional<RevisionRef> branch = alfs::parser::resolve_book_revision(clone, "12.4");
    assert(branch && branch->subject == "Change 40");
    assert(alfs::parser::resolve_book_revision(clone, release->hash.substr(0, 12)));
    assert(!alfs::parser::resolve_book_revision(clone, "no-such-tag"));
    assert(!alfs::parser::resolve_book_revision(clone, ""));
    // Option-like values never reach Git.
    for (const char *value : {"-n", "--all", "--output=/tmp/x", "-1"})
    {
        assert(!alfs::parser::resolve_book_revision(clone, value));
    }
    assert(!alfs::parser::resolve_book_revision(clone.parent_path() / "missing", "r2.0"));

    assert(alfs::parser::describe_pin_status(clone, "").empty());
    const std::string same = alfs::parser::describe_pin_status(clone, "trunk");
    assert(same.starts_with("→ ") && same.find("⚠") == std::string::npos);
    const std::string differs = alfs::parser::describe_pin_status(clone, "r1.0");
    assert(differs.find("(2026-01-11)") != std::string::npos);
    assert(differs.find("checkout differs, run fetch") != std::string::npos);
    assert(alfs::parser::describe_pin_status(clone, "nope").find("not in the local checkout") !=
           std::string::npos);
    assert(alfs::parser::describe_pin_status(clone.parent_path() / "missing", "r1.0")
               .find("not fetched") != std::string::npos);
}

/// @brief Checks that fetching a shallow single-branch clone adds refs but keeps the checkout.
/// @param origin Origin repository.
/// @param shallow Directory for the shallow clone.
/// @throws std::runtime_error If git fails.
void test_fetch(const std::filesystem::path &origin, const std::filesystem::path &shallow)
{
    run_or_fail("git clone -q --depth 1 --single-branch --no-tags --branch 12.4 'file://" +
                origin.string() + "' '" + shallow.string() + "'");
    assert((names(alfs::parser::list_branches(shallow)) == std::vector<std::string>{"12.4"}));
    assert(alfs::parser::list_tags(shallow).empty());
    const std::optional<RevisionRef> before = alfs::parser::read_head_commit(shallow);

    alfs::parser::fetch_book_refs(shallow);
    assert(alfs::parser::list_branches(shallow).size() == 3);
    assert(alfs::parser::list_tags(shallow).size() == 3);
    assert(alfs::parser::read_head_commit(shallow)->hash == before->hash);
    // Each branch brings at least its last 50 commits.
    assert(alfs::parser::list_commits(shallow, "trunk", 100).size() >=
           alfs::parser::kRevisionPageSize);

    bool failed = false;
    try
    {
        alfs::parser::fetch_book_refs(shallow.parent_path() / "missing");
    }
    catch (const std::runtime_error &)
    {
        failed = true;
    }
    assert(failed);
}

/// @brief Checks which branches and tags each book lists by default.
/// @throws std::invalid_argument If a book source is unknown.
void test_policies()
{
    using alfs::core::BookSource;
    const auto lfs = alfs::parser::make_book_policy(BookSource::LFS);
    assert(lfs->lists_revision_ref(RevisionRefKind::Branch, "trunk"));
    assert(lfs->lists_revision_ref(RevisionRefKind::Branch, "12.4"));
    assert(!lfs->lists_revision_ref(RevisionRefKind::Branch, "13.1-rc1"));
    assert(!lfs->lists_revision_ref(RevisionRefKind::Branch, "multilib"));
    assert(!lfs->lists_revision_ref(RevisionRefKind::Branch, "xry111/arm64"));
    assert(lfs->lists_revision_ref(RevisionRefKind::Tag, "r13.1"));
    assert(!lfs->lists_revision_ref(RevisionRefKind::Tag, "ml-13.1"));
    assert(!lfs->is_release_tag("11.1-final"));

    const auto mlfs = alfs::parser::make_book_policy(BookSource::MLFS);
    assert(mlfs->lists_revision_ref(RevisionRefKind::Branch, "multilib"));
    assert(!mlfs->lists_revision_ref(RevisionRefKind::Branch, "trunk"));
    assert(mlfs->is_release_tag("ml-13.1") && mlfs->is_release_tag("ml-r12.3"));
    assert(!mlfs->is_release_tag("ml-12.0rc1") && !mlfs->is_release_tag("r13.1"));

    const auto glfs = alfs::parser::make_book_policy(BookSource::GLFS);
    assert(glfs->lists_revision_ref(RevisionRefKind::Branch, "stable"));
    assert(glfs->lists_revision_ref(RevisionRefKind::Tag, "13.1"));
    assert(!glfs->lists_revision_ref(RevisionRefKind::Tag, "#05cf7"));

    assert(alfs::parser::is_release_name("6.1.1", ""));
    assert(!alfs::parser::is_release_name("13", "") && !alfs::parser::is_release_name("1..2", ""));
}
} // namespace

/// @brief Runs the book revision query tests against temporary repositories.
/// @return Zero when every check passes.
/// @throws std::runtime_error If git cannot set up a repository.
int main()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("alfs-book-refs-" + std::to_string(stamp));
    const std::filesystem::path origin = root / "origin";
    const std::filesystem::path clone = root / "clone";
    create_origin(origin);
    run_or_fail("git clone -q '" + origin.string() + "' '" + clone.string() + "'");
    test_lists(clone);
    test_filter(clone);
    test_validation(clone);
    test_fetch(origin, root / "shallow");
    test_policies();
    std::filesystem::remove_all(root);
    std::cout << "All book revision query tests passed!\n";
    return 0;
}
