#!/usr/bin/env python3
"""Checks that the agent rules of Copilot and Claude Code stay one rule set.

The rules live under .github/ (copilot-instructions.md, instructions/, skills/).
Claude Code reads them through CLAUDE.md and links under .claude/. This script
fails when the two can drift apart:

- CLAUDE.md does not import .github/copilot-instructions.md;
- an instruction file's `applyTo` (Copilot) and `paths` (Claude Code) differ,
  or one of its globs matches no tracked file;
- .claude/rules/<name>.md is missing, is not a link to
  .github/instructions/<name>.instructions.md, or has no instruction file;
- .claude/skills/<name> is missing, is not a link to .github/skills/<name>, or
  has no skill; a SKILL.md lacks `name: <name>` or a `description`;
- a rule names a repository path (in backticks) that does not exist.

Usage: .github/scripts/check-agent-rules.py   (from anywhere in the checkout)
"""
import os
import re
import subprocess
import sys

top = subprocess.run(["git", "rev-parse", "--show-toplevel"], check=True,
                     capture_output=True, text=True).stdout.strip()
os.chdir(top)
errors = []


def error(message):
    errors.append(message)


def frontmatter(path):
    """Returns the frontmatter lines of a Markdown file, or None."""
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    match = re.match(r"---\n(.*?)\n---\n", text, re.S)
    return match.group(1).split("\n") if match else None


def tracked(pattern):
    """Tells whether a glob (as Copilot and Claude Code read it) matches a tracked file."""
    result = subprocess.run(["git", "ls-files", "--", f":(glob){pattern}"], check=True,
                            capture_output=True, text=True)
    return bool(result.stdout.strip())


def check_link(link, target):
    if not os.path.islink(link):
        error(f"{link}: must be a symbolic link to {target}")
    elif os.readlink(link) != target:
        error(f"{link}: links to {os.readlink(link)}, expected {target}")
    elif not os.path.exists(link):
        error(f"{link}: dangling link")


# CLAUDE.md imports the shared project instructions.
if not os.path.isfile("CLAUDE.md"):
    error("CLAUDE.md: missing")
elif not re.search(r"^@\.github/copilot-instructions\.md$",
                   open("CLAUDE.md", encoding="utf-8").read(), re.M):
    error("CLAUDE.md: must import @.github/copilot-instructions.md on a line of its own")

# Instruction files and their .claude/rules links.
instruction_dir = ".github/instructions"
names = sorted(f[: -len(".instructions.md")] for f in os.listdir(instruction_dir)
               if f.endswith(".instructions.md"))
for name in names:
    path = f"{instruction_dir}/{name}.instructions.md"
    lines = frontmatter(path)
    if lines is None:
        error(f"{path}: no frontmatter")
        continue
    apply_to = [line for line in lines if line.startswith("applyTo:")]
    match = re.fullmatch(r'applyTo: "([^"]*)"', apply_to[0]) if len(apply_to) == 1 else None
    if not match:
        error(f'{path}: needs one line applyTo: "<glob>,<glob>,..."')
        continue
    copilot_globs = match.group(1).split(",")
    claude_globs = []
    if "paths:" in lines:
        for line in lines[lines.index("paths:") + 1:]:
            item = re.fullmatch(r'  - "([^"]*)"', line)
            if not item:
                break
            claude_globs.append(item.group(1))
    if claude_globs != copilot_globs:
        error(f"{path}: paths {claude_globs} differ from applyTo {copilot_globs}")
    for pattern in copilot_globs:
        if pattern != pattern.strip() or not pattern:
            error(f"{path}: glob {pattern!r} is empty or has spaces")
        elif not tracked(pattern):
            error(f"{path}: glob {pattern} matches no tracked file")
    check_link(f".claude/rules/{name}.md", f"../../{instruction_dir}/{name}.instructions.md")

if os.path.isdir(".claude/rules"):
    for entry in sorted(os.listdir(".claude/rules")):
        if not entry.endswith(".md") or entry[:-3] not in names:
            error(f".claude/rules/{entry}: no matching {instruction_dir}/*.instructions.md;"
                  " Claude-only rules would diverge from Copilot's")

# Skills and their .claude/skills links.
skill_dir = ".github/skills"
skills = sorted(d for d in os.listdir(skill_dir) if os.path.isdir(f"{skill_dir}/{d}"))
for skill in skills:
    path = f"{skill_dir}/{skill}/SKILL.md"
    lines = frontmatter(path) if os.path.isfile(path) else None
    if lines is None:
        error(f"{path}: missing or without frontmatter")
    else:
        if f"name: {skill}" not in lines:
            error(f"{path}: needs name: {skill}")
        if not any(re.fullmatch(r"description: \S.*", line) for line in lines):
            error(f"{path}: needs a description")
    check_link(f".claude/skills/{skill}", f"../../{skill_dir}/{skill}")

if os.path.isdir(".claude/skills"):
    for entry in sorted(os.listdir(".claude/skills")):
        if entry not in skills:
            error(f".claude/skills/{entry}: no matching {skill_dir}/{entry}")

# Repository paths that the rules name must exist.
rule_files = (["CLAUDE.md", ".github/copilot-instructions.md"]
              + [f"{instruction_dir}/{name}.instructions.md" for name in names]
              + [f"{skill_dir}/{skill}/SKILL.md" for skill in skills])
path_re = re.compile(r"`((?:src|include|tests|docs|cmake|rules|tools|\.github|\.claude)/"
                     r"[A-Za-z0-9_.+/-]*)`")
for rule in rule_files:
    if not os.path.isfile(rule):
        continue
    with open(rule, encoding="utf-8") as handle:
        for number, line in enumerate(handle, 1):
            for reference in path_re.findall(line):
                if not os.path.exists(reference.rstrip("/")):
                    error(f"{rule}:{number}: names {reference}, which does not exist")

for message in errors:
    print(f"error: {message}", file=sys.stderr)
if errors:
    sys.exit(1)
print(f"Agent rules in sync: {len(names)} instruction files, {len(skills)} skills.")
