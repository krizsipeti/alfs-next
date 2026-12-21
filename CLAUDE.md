# alfs-next – Claude Code Project Instructions

The project rules are shared with GitHub Copilot and live under `.github/`; this
file only connects Claude Code to them. Edit the rules there, never here or
through a link (see section 4 of the imported file).

@.github/copilot-instructions.md

## How Claude Code Reads the Rules
- `.claude/rules/<name>.md` link to `.github/instructions/<name>.instructions.md`. Each applies when a file matching its `paths` is read or edited with the Read, Edit, or Write tool, so open a file with them before changing it; an edit made only through a shell command (`sed -i`) does not load the rules of that area.
- `.claude/skills/<name>` link to the workflows in `.github/skills/<name>`.
- After changing anything under `.github/instructions/`, `.github/skills/`, `.claude/`, or this file, run `.github/scripts/check-agent-rules.py` (CI runs it too).
