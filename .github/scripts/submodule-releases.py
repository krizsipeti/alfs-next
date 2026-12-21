#!/usr/bin/env python3
"""Finds new upstream release tags of the third_party/ submodules.

A submodule is pinned to a release tag (v3.8.11, bzip2-1.0.8, ...). For each
one this script lists the upstream tags with `git ls-remote`, keeps the release
tags of the same form (the same prefix, then dotted numbers only: no `latest`,
no `-rc1`), and reports the newest when it is newer than the pinned one.

Without options it only reports (nothing is written). With --open-prs (the
weekly .github/workflows/submodule-releases.yml) it opens one pull request per
new release through the GitHub API: a commit on a new branch
`third-party/<name>-<tag>` that moves the submodule to the tag's commit and
updates the versions that docs/installation.md names, then starts CI on that
branch. A release that already has a pull request (open or closed) is skipped,
so a closed one is not proposed again.

Usage:
  .github/scripts/submodule-releases.py                 report
  .github/scripts/submodule-releases.py --open-prs      open pull requests
  .github/scripts/submodule-releases.py --simulate zstd=v9.9.9
      report as if zstd's newest tag were v9.9.9 and show the documentation
      change a pull request would make (a test of the rewrite; no tag lookup
      is needed for that submodule's new commit)
Environment for --open-prs: GH_TOKEN, GITHUB_REPOSITORY, and the base branch
checked out at HEAD (BASE_BRANCH, default main).
"""
import argparse
import difflib
import json
import os
import re
import subprocess
import sys

DOC_FILES = ["docs/installation.md"]
RELEASE_RE = re.compile(r"^(?P<prefix>(?:.*[^0-9.])?)(?P<version>\d+(?:\.\d+)+)$")


def run(*args, stdin=None, check=True):
    """Runs a command and returns its standard output."""
    result = subprocess.run(args, input=stdin, capture_output=True, text=True, check=False)
    if check and result.returncode != 0:
        raise RuntimeError(f"{' '.join(args)} failed: {result.stderr.strip()}")
    return result.stdout


def gh_api(method, path, payload=None):
    """Calls the GitHub REST API through gh and returns the decoded answer."""
    args = ["gh", "api", "--method", method, path]
    if payload is not None:
        args += ["--input", "-"]
    output = run(*args, stdin=json.dumps(payload) if payload is not None else None)
    return json.loads(output) if output.strip() else None


def version_key(version):
    return tuple(int(part) for part in version.split("."))


def remote_tags(url):
    """Maps each tag of a remote repository to the commit it names."""
    tags = {}
    for attempt in range(3):
        try:
            listing = subprocess.run(["git", "ls-remote", "--tags", url], capture_output=True,
                                     text=True, timeout=120, check=True).stdout
            break
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as error:
            if attempt == 2:
                raise RuntimeError(f"git ls-remote {url} failed: {error}") from error
    for line in listing.splitlines():
        sha, ref = line.split("\t")
        name = ref.removeprefix("refs/tags/")
        if name.endswith("^{}"):
            tags[name[:-3]] = sha  # The commit of an annotated tag wins.
        else:
            tags.setdefault(name, sha)
    return tags


def submodules():
    """Yields (path, url, pinned commit) for every submodule of HEAD."""
    paths = run("git", "config", "-f", ".gitmodules", "--get-regexp", r"\.path$").split("\n")
    for line in filter(None, paths):
        key, path = line.split(" ", 1)
        name = key[len("submodule."):-len(".path")]
        url = run("git", "config", "-f", ".gitmodules", f"submodule.{name}.url").strip()
        entry = run("git", "ls-tree", "HEAD", "--", path).split()
        if len(entry) < 3 or entry[1] != "commit":
            raise RuntimeError(f"{path} is not a submodule in HEAD")
        yield path, url, entry[2]


def bare(tag):
    return RELEASE_RE.match(tag).group("version")


def rewrite_docs(text, name, old_tag, new_tag):
    """Replaces the pinned version of one submodule in documentation text.

    The whole tag (`v3.8.11`) is replaced everywhere; a bare version (3.8.11)
    only right after a word that names the submodule (`libarchive 3.8.11`,
    `xz/liblzma 5.8.5`), so other numbers stay.
    """
    text = re.sub(rf"(?<![\w.-]){re.escape(old_tag)}(?![\w.-]*\d)", new_tag, text)
    word = re.escape(re.sub(r"\d+$", "", name.lower()))
    pattern = rf"(?i)(\b[\w/+-]*{word}[\w/+-]*\s+){re.escape(bare(old_tag))}(?![\d.]*\d)"
    return re.sub(pattern, lambda m: m.group(1) + bare(new_tag), text)


def web_base(url):
    match = re.match(r"https://github\.com/(.+?)(?:\.git)?$", url)
    return f"https://github.com/{match.group(1)}" if match else None


def pull_request_body(path, url, old_tag, new_tag, doc_files):
    base = web_base(url)
    lines = [f"Moves `{path}` from release **{old_tag}** to release **{new_tag}** "
             f"(`{url}`).", ""]
    if base:
        lines += [f"- Release notes: {base}/releases/tag/{new_tag}",
                  f"- Changes: {base}/compare/{old_tag}...{new_tag}"]
    lines += [f"- Updated versions in: {', '.join(doc_files)}" if doc_files else
              "- No documentation names this version.", "",
              "Before merging:",
              "- [ ] Read the release notes: build options, removed files, or new "
              "dependencies may need a change in `cmake/` (`BundledArchive.cmake`, "
              "`Bubblewrap.cmake`, `cmake/bzip2/`) or in the license list of `README.md`.",
              "- [ ] CI passes. It was started on this branch by the workflow; a push "
              "to the branch starts it again.", "",
              "Opened by `.github/workflows/submodule-releases.yml` "
              "(`.github/scripts/submodule-releases.py`)."]
    return "\n".join(lines) + "\n"


def open_pull_request(repo, base_branch, path, url, old_tag, new_tag, new_sha):
    name = os.path.basename(path)
    branch = f"third-party/{name}-{new_tag}"
    existing = run("gh", "pr", "list", "--repo", repo, "--head", branch, "--state", "all",
                   "--json", "number,state", "--jq", '.[] | "#\\(.number) \\(.state)"').strip()
    if existing:
        print(f"  {branch}: pull request exists ({existing.splitlines()[0]}); skipped.")
        return
    base_sha = run("git", "rev-parse", "HEAD").strip()
    base_tree = gh_api("GET", f"repos/{repo}/git/commits/{base_sha}")["tree"]["sha"]
    entries = [{"path": path, "mode": "160000", "type": "commit", "sha": new_sha}]
    changed_docs = []
    for doc in DOC_FILES:
        with open(doc, encoding="utf-8") as handle:
            text = handle.read()
        updated = rewrite_docs(text, name, old_tag, new_tag)
        if updated != text:
            entries.append({"path": doc, "mode": "100644", "type": "blob", "content": updated})
            changed_docs.append(doc)
    tree = gh_api("POST", f"repos/{repo}/git/trees", {"base_tree": base_tree, "tree": entries})
    message = (f"third_party: update {name} to {new_tag}\n\n"
               f"{name} {old_tag} -> {new_tag}, a new upstream release found by the weekly "
               f"submodule-releases workflow.\n")
    commit = gh_api("POST", f"repos/{repo}/git/commits",
                    {"message": message, "tree": tree["sha"], "parents": [base_sha]})
    gh_api("POST", f"repos/{repo}/git/refs", {"ref": f"refs/heads/{branch}", "sha": commit["sha"]})
    pull = gh_api("POST", f"repos/{repo}/pulls", {
        "title": f"third_party: update {name} to {new_tag}", "head": branch, "base": base_branch,
        "body": pull_request_body(path, url, old_tag, new_tag, changed_docs)})
    try:
        gh_api("POST", f"repos/{repo}/issues/{pull['number']}/labels",
               {"labels": ["dependencies", "submodules"]})
    except RuntimeError as error:
        print(f"  labels not set: {error}")
    # A pull request opened with GITHUB_TOKEN starts no workflow; start CI by hand.
    run("gh", "workflow", "run", "ci.yml", "--repo", repo, "--ref", branch)
    print(f"  opened #{pull['number']} ({branch}) and started CI on it.")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--open-prs", action="store_true")
    parser.add_argument("--simulate", action="append", default=[], metavar="NAME=TAG")
    options = parser.parse_args()
    simulate = dict(item.split("=", 1) for item in options.simulate)
    os.chdir(run("git", "rev-parse", "--show-toplevel").strip())
    repo = os.environ.get("GITHUB_REPOSITORY", "")
    base_branch = os.environ.get("BASE_BRANCH", "main")
    if options.open_prs and (not repo or not os.environ.get("GH_TOKEN")):
        sys.exit("--open-prs needs GITHUB_REPOSITORY and GH_TOKEN")

    failures = 0
    for path, url, sha in submodules():
        name = os.path.basename(path)
        try:
            tags = remote_tags(url)
        except RuntimeError as error:
            print(f"{path}: {error}")
            failures += 1
            continue
        releases = {tag: commit for tag, commit in tags.items() if RELEASE_RE.match(tag)}
        pinned = [tag for tag, commit in releases.items() if commit == sha]
        if not pinned:
            print(f"{path}: {sha[:12]} is not a release tag; pin it to one by hand.")
            failures += 1
            continue
        old_tag = max(pinned, key=lambda tag: version_key(bare(tag)))
        prefix = RELEASE_RE.match(old_tag).group("prefix")
        same_form = [tag for tag in releases if RELEASE_RE.match(tag).group("prefix") == prefix]
        new_tag = max(same_form, key=lambda tag: version_key(bare(tag)))
        if name in simulate:
            new_tag = simulate[name]
        if version_key(bare(new_tag)) <= version_key(bare(old_tag)):
            print(f"{path}: {old_tag} is the newest release.")
            continue
        print(f"{path}: {old_tag} -> {new_tag} (new release).")
        if name in simulate:
            for doc in DOC_FILES:
                with open(doc, encoding="utf-8") as handle:
                    text = handle.read()
                diff = difflib.unified_diff(text.splitlines(), rewrite_docs(
                    text, name, old_tag, new_tag).splitlines(), doc, doc, lineterm="", n=0)
                print("\n".join("  " + line for line in diff))
        elif options.open_prs:
            open_pull_request(repo, base_branch, path, url, old_tag, new_tag, releases[new_tag])
    if failures:
        sys.exit(1)


if __name__ == "__main__":
    main()
