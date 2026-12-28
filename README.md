# AI Usage

AI Usage is a Linux desktop dashboard, terminal dashboard, and CLI for Claude Code, Codex, and Antigravity (Gemini).
The GTK dashboard shows provider quota, reset times, projected
usage at reset, and tokens recorded today. The Models, Daily, and Sessions tabs
show the underlying usage breakdowns.

## Install

```sh
curl -fsSL https://raw.githubusercontent.com/riccardo-enr/ai-usage/main/install.sh | sh
```

This builds the latest `main` and installs everything under `~/.local`:

| Command | What it opens |
| --- | --- |
| `ai-usage-tui` | Terminal dashboard |
| `ai-usage-gtk` | Desktop dashboard, also in the application launcher as AI Usage |
| `ai-usage` | Report in the terminal (`--help` lists the options) |

The build needs a C compiler, CMake, and a few libraries. The script lists
whatever is missing and stops before installing. On Debian or Ubuntu:

```sh
sudo apt install build-essential cmake pkg-config curl libsqlite3-dev libyaml-dev \
  libcurl4-openssl-dev libncurses-dev libgtk-4-dev libadwaita-1-dev
```

To install somewhere else, set `AI_USAGE_PREFIX`:

```sh
curl -fsSL https://raw.githubusercontent.com/riccardo-enr/ai-usage/main/install.sh | AI_USAGE_PREFIX=/your/path sh
```

## Update

```sh
ai-usage update
```

This updates both dashboards, the CLI, and the timer units to the latest `main`,
in the place they are installed. If the download or the build fails, the
installed version stays as it is. Restart any open dashboard afterwards.

Versions before 0.4.0 do not have this command; run the install line instead.

## Screenshots

Native GTK dashboard with sample data.

![Dark dashboard showing provider quota and today's token usage](docs/img/dashboard-dark.png)

Quota windows, reset times, and today's tokens in the dark theme.

![Light dashboard showing usage charts and expanded provider details](docs/img/dashboard-light.png)

Token composition, daily usage, and expanded provider details in the light theme.

## Build from source

Install Pixi and the following system dependencies. Package names vary by
distribution.

- A C11 compiler, CMake 3.20 or later, Ninja, and pkg-config
- Development libraries for SQLite3, libyaml, libcurl, GTK4, Libadwaita, and
  ncursesw

```text
pixi run gui
```

To install the dashboards, CLI, desktop launcher, and icons under `~/.local`,
run `pixi run install`, then open the AI Usage launcher entry. The generated
launcher uses the absolute installed executable path. You can also run
`~/.local/bin/ai-usage-gtk` directly.

## CLI and tests

| Command | Result |
| --- | --- |
| `pixi run usage` | Usage and quota summary |
| `pixi run tui` | Interactive terminal dashboard |
| `pixi run models` | Token counts by model |
| `pixi run daily` | Daily usage totals |
| `pixi run sessions` | Recent sessions |
| `pixi run json` | Machine-readable report |
| `pixi run test` | Build and run core and terminal tests |

## Config

Optional file `$XDG_CONFIG_HOME/ai-usage/config.yaml` (fallback
`~/.config/ai-usage/config.yaml`), or `--config PATH` on `ai-usage` and
`ai-usage-tui`. All keys are optional; a missing file means defaults.

```yaml
providers:
  claude: {enabled: true, dir: ~/.claude}
  codex:  {enabled: true, dir: ~/.codex}
  antigravity: {enabled: true, dir: ~/.gemini}
days: 7
```

Antigravity quota comes from `agy -p /usage --output-format json` (cached for
5 min in `~/.cache/ai-usage/agy-usage.json`); tokens and sessions come from the
transcripts under `~/.gemini/antigravity{,-cli}/brain`. The GTK dashboard shows
Claude and Codex only.

Flags (`--provider`, `--days`, `--all`) override the file. A disabled provider
is skipped unless named with `--provider`. Unknown keys warn on stderr. A
malformed file exits 1 with `config: <path>:<line>: <why>` (the GTK app logs it
and uses defaults). Needs libyaml (`yaml-0.1`) to build.

## Terminal dashboard

Run `pixi run tui` in an interactive terminal, or run the installed
`~/.local/bin/ai-usage-tui`. The top lines show the totals for the selected
providers and time range. Overview has one card per provider, with a row per
quota: percent used, a bar, when it resets, and how it is going.

- The bar is the share of the limit used. The vertical mark on it is the time
  passed in the window.
- `~36% at reset` is where you end up at the current pace. `runs out in 48m`, in
  soft rose, means the limit is reached before the reset.
- `read 2d ago` is the last known value, without a pace estimate. Codex reports
  its quota only while it is used.

All three cards fit on 80x24. They sit side by side at 120 columns and above.
Models is sorted by tokens, Daily and Sessions newest first. Below 135 columns,
token tables show turns, total, input, and combined output plus reasoning; wider
terminals also show cache and separate reasoning counts. Long paths keep their
end. The Catppuccin Mocha palette uses muted borders with peach, blue, and green
provider accents, and custom terminal colors are restored on exit.
UTF-8 locales use rounded card borders and fractional block bars. Other locales
use ASCII borders and bars, and terminals without color use monochrome styling.

| Key | Action |
| --- | --- |
| `1` - `4`, `Tab`, left / right | Select Overview, Models, Daily, or Sessions |
| `j` / `k`, down / up | Scroll one row |
| `PageDown` / `PageUp`, `Home` / `End` | Scroll by page or jump to either end |
| `p` | Cycle all, Claude, Codex, and Antigravity |
| `d` | Cycle 1, 7, 30 days, and all time |
| `r` | Refresh usage and fetch quotas now, even if the cache is fresh |
| `?` | Show the keys and how to read a card; `?` or `Esc` closes it |
| `q` | Quit |

The default is seven days, all providers, and automatic refresh every 60 seconds.
Options are `--days N`, `--all`, `--provider all|claude|codex|antigravity`,
and `--refresh SECONDS` (`0` disables automatic refresh). `--help` lists the
options and controls. Provider filtering uses the collected report immediately;
changing days collects a new report. The previous report stays visible during
refresh. Collection runs on a worker so navigation remains responsive. On exit,
the terminal is restored before waiting for any running collection to finish.

## Quota readings

- Claude quota (5h, 7d and per-model weekly limits such as Fable) comes from
  Anthropic's OAuth usage endpoint, using the token in
  `~/.claude/.credentials.json`. The reply is cached for 5 min in
  `~/.cache/ai-usage/claude-usage.json`, shared by the CLI, TUI and GTK app.
  Saved readings from `~/.claude/usage-history.jsonl` are used when the API is
  unavailable.
- Codex quota comes from local session logs and refreshes when Codex records a
  new quota snapshot.

`ai-usage --refresh-quotas` fetches the Claude and Antigravity quotas into the
cache, whatever its age, and prints no report. A failed fetch keeps the old cache,
and the command names the provider on stderr and exits 1.

A systemd user timer can refresh the Antigravity quota every 4 minutes, because
`agy` takes about 2 s. Claude's quota is fetched when a dashboard opens: it takes
about 0.2 s, and its API rejects frequent requests (HTTP 429).
`pixi run install` copies the units; enable the timer once with:

```sh
systemctl --user daemon-reload
systemctl --user enable --now ai-usage-quota.timer
```

The pace estimate extrapolates the average usage rate in the current quota
window. A projection over 100% means that pace would exhaust quota before reset.
