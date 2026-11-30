# CLAUDE.md — ai-usage

Project rules. They override the global AGENTS.md where the two differ.

## TUI first

- `ai-usage-tui` (`src/tui.c`) is the primary interface. Every feature lands in
  the TUI first and is verified there; CLI and GTK follow only when asked.
- "Done" means visible in the **installed** TUI the user runs
  (`~/.local/bin/ai-usage-tui`) at the user's terminal size (about 90 columns,
  where provider cards stack), not only in `build/` or in tests. After a
  change: `pixi run test`, `pixi run install`, then launch the installed TUI
  (e.g. `rex run --focus=false -- ~/.local/bin/ai-usage-tui`) and read the
  screen with `rex capture` before reporting.

## Git

- Work directly on `main`. No feature branches, no per-task issues.
- Commits still need the user's explicit go-ahead.

## Providers

- claude, codex, antigravity (`agy -p /usage --output-format json`, cached in
  `~/.cache/ai-usage/agy-usage.json`). Validate any quota against the
  provider's own readout before claiming it works.
- Read `.claude/MISTAKES.md` at session start.
