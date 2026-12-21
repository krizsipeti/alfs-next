# alfs-next – Claude Code Project Instructions

The project rules are shared with every coding agent and live under `.github/`;
this file only connects Claude Code to them. Edit the rules there, never here or
through a link (see section 4 of the imported file).

@.github/copilot-instructions.md

## How Claude Code Reads the Rules
- The import above is the file other agents read as `AGENTS.md`; because this file exists, Claude Code does not load `AGENTS.md` too (with its default "Project instructions" setting), so it reads the rules once.
- `.claude/rules/<name>.md` link to `.github/instructions/<name>.instructions.md`. Each applies when a file matching its `paths` is read or edited with the Read, Edit, or Write tool, so open a file with them before changing it; an edit made only through a shell command (`sed -i`) does not load the rules of that area.
- `.claude/skills/<name>` link to the workflows in `.github/skills/<name>`; the `.agents/skills/` links are for other agents.
- After changing `.github/copilot-instructions.md`, anything under `.github/instructions/`, `.github/skills/`, `.agents/`, or `.claude/`, `AGENTS.md`, or this file, run `.github/scripts/check-agent-rules.py` (CI runs it too).
