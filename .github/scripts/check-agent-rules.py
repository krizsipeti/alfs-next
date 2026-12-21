#!/usr/bin/env python3
"""Checks that every coding agent reads one and the same set of agent rules.

The rules live under .github/ (copilot-instructions.md, instructions/, skills/).
GitHub Copilot reads them there; the agents that follow the AGENTS.md standard
read AGENTS.md and .agents/skills/, links to them; Claude Code reads them
through CLAUDE.md and links under .claude/. This script fails when the agents
could see different rules:

- AGENTS.md is not a link to .github/copilot-instructions.md, or CLAUDE.md does
  not import that file;
- an instruction file's `applyTo` (Copilot) and `paths` (Claude Code) differ,
  or one of its globs matches no tracked file;
- the table of section 0 of copilot-instructions.md (for the agents that do not
  load instruction files by path) lacks an instruction file, lists one twice,
  names one that does not exist, or gives other globs than its `applyTo`;
- .claude/rules/<name>.md is missing, is not a link to
  .github/instructions/<name>.instructions.md, or has no instruction file;
- .agents/skills/<name> or .claude/skills/<name> is missing, is not a link to
  .github/skills/<name>, or has no skill; a SKILL.md lacks `name: <name>` or a
  `description`, or copilot-instructions.md does not name it;
- the repository tracks a copy of the rules for a single tool (GEMINI.md,
  .cursorrules, ...) or an AGENTS.md below the root;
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
shared = ".github/copilot-instructions.md"


def error(message):
    errors.append(message)


def frontmatter(path):
    """Returns the frontmatter lines of a Markdown file, or None."""
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    match = re.match(r"---\n(.*?)\n---\n", text, re.S)
    return match.group(1).split("\n") if match else None


def git_files(*pathspecs):
    """Returns the tracked files that match the pathspecs."""
    result = subprocess.run(["git", "ls-files", "--", *pathspecs], check=True,
                            capture_output=True, text=True)
    return result.stdout.split()


def tracked(pattern):
    """Tells whether a glob (as Copilot and Claude Code read it) matches a tracked file."""
    return bool(git_files(f":(glob){pattern}"))


def check_link(link, target):
    if not os.path.islink(link):
        error(f"{link}: must be a symbolic link to {target}")
    elif os.readlink(link) != target:
        error(f"{link}: links to {os.readlink(link)}, expected {target}")
    elif not os.path.exists(link):
        error(f"{link}: dangling link")


# The shared instructions: AGENTS.md links to them, CLAUDE.md imports them.
check_link("AGENTS.md", shared)
if not os.path.isfile("CLAUDE.md"):
    error("CLAUDE.md: missing")
elif not re.search(r"^@\.github/copilot-instructions\.md$",
                   open("CLAUDE.md", encoding="utf-8").read(), re.M):
    error("CLAUDE.md: must import @.github/copilot-instructions.md on a line of its own")
with open(shared, encoding="utf-8") as handle:
    shared_text = handle.read()

# The rows "| `<glob>`, `<glob>` | `.github/instructions/<name>.instructions.md` |"
# of the table in section 0.
table = {}
row_re = re.compile(r"\s*\|(.*)\|\s*`\.github/instructions/([^`]*)\.instructions\.md`\s*\|\s*")
for line in shared_text.split("\n"):
    row = row_re.fullmatch(line)
    if row:
        if row.group(2) in table:
            error(f"{shared}: the table of section 0 lists {row.group(2)} twice")
        table[row.group(2)] = re.findall(r"`([^`]*)`", row.group(1))

# Instruction files, their .claude/rules links, and their rows in the table.
instruction_dir = ".github/instructions"
names = sorted(f[: -len(".instructions.md")] for f in os.listdir(instruction_dir)
               if f.endswith(".instructions.md"))
for name in names:
    path = f"{instruction_dir}/{name}.instructions.md"
    check_link(f".claude/rules/{name}.md", f"../../{path}")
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
    if name not in table:
        error(f"{shared}: the table of section 0 has no row for {path}")
    elif table[name] != copilot_globs:
        error(f"{shared}: the table of section 0 gives {table[name]} for {path},"
              f" whose applyTo is {copilot_globs}")

for name in sorted(set(table) - set(names)):
    error(f"{shared}: the table of section 0 names {name}, which has no {instruction_dir}"
          f"/{name}.instructions.md")

if os.path.isdir(".claude/rules"):
    for entry in sorted(os.listdir(".claude/rules")):
        if not entry.endswith(".md") or entry[:-3] not in names:
            error(f".claude/rules/{entry}: no matching {instruction_dir}/*.instructions.md;"
                  " Claude-only rules would diverge from Copilot's")

# Skills, their .agents/skills and .claude/skills links, and the workflow list.
skill_dir = ".github/skills"
skill_link_dirs = [".agents/skills", ".claude/skills"]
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
    if f"`{path}`" not in shared_text:
        error(f"{shared}: the workflow list of section 0 does not name `{path}`")
    for link_dir in skill_link_dirs:
        check_link(f"{link_dir}/{skill}", f"../../{skill_dir}/{skill}")

for link_dir in skill_link_dirs:
    if os.path.isdir(link_dir):
        for entry in sorted(os.listdir(link_dir)):
            if entry not in skills:
                error(f"{link_dir}/{entry}: no matching {skill_dir}/{entry}")

# Copies of the rules for a single tool, and AGENTS.md files below the root,
# which some agents read instead of the root one.
for copy in git_files("GEMINI.md", ".cursorrules", ".cursor/rules", ".windsurfrules",
                      ".windsurf/rules", ".clinerules", ":(glob)*/**/AGENTS.md"):
    error(f"{copy}: no copies of the rules and no AGENTS.md below the root"
          f" (section 4 of {shared})")

# Repository paths that the rules name must exist.
rule_files = (["CLAUDE.md", shared]
              + [f"{instruction_dir}/{name}.instructions.md" for name in names]
              + [f"{skill_dir}/{skill}/SKILL.md" for skill in skills])
path_re = re.compile(r"`((?:src|include|tests|docs|cmake|rules|tools|\.github|\.claude|\.agents)/"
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
