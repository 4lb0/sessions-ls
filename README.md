# sessions-ls

<img width="1392" height="916" alt="image" src="https://github.com/user-attachments/assets/cf8872c6-e989-4a04-afb5-b554e1e6abb5" />

List every terminal coding agent (opencode, claude, pi) running in a tmux pane,
with its session name and status, and jump straight to the pane.

## Install

Needs `tmux` and Python 3 (standard library only). The interactive picker is
Python; the non-interactive paths use a native collector.

### From a release

```bash
curl -fsSL https://raw.githubusercontent.com/4lb0/sessions-ls/main/install.sh | sh
```

The installer detects Linux x86_64 / i386 or macOS (universal arm64+x86_64),
downloads the matching tarball from the latest GitHub release, verifies
`SHA256SUMS`, installs into `~/.local/share/sessions-ls` and links
`~/.local/bin/{sessions-ls,sl,sl-fast}`. Use
`PREFIX=/usr/local` for a system-wide install, or `SESSIONS_LS_BIN=…` to change
the link directory.

Release assets:

| asset | platform |
| --- | --- |
| `sessions-ls-linux-x86_64.tar.gz` | Linux x86_64, static (musl) |
| `sessions-ls-linux-i386.tar.gz` | Linux x86 32-bit, static (musl) |
| `sessions-ls-macos-universal.tar.gz` | macOS arm64 + x86_64 |

The macOS binaries are ad-hoc signed by the linker. If a browser downloads the
tarball, clear the quarantine flag before running:
`xattr -dr com.apple.quarantine ~/.local/share/sessions-ls`.

### From source

```bash
git clone git@github.com:4lb0/sessions-ls.git ~/self/sessions-ls
ln -sf ~/self/sessions-ls/sessions-ls ~/bin/sessions-ls
ln -sf ~/self/sessions-ls/sessions-ls ~/bin/sl

# Optional but recommended: native collector for count/--json/--plain.
make -C ~/self/sessions-ls
ln -sf ~/self/sessions-ls/build/sl-fast ~/bin/sl-fast
```

`scripts/build-release.sh linux-x86_64|linux-i386|macos-universal` builds the
same tarballs locally; the Linux targets use `zig cc` + musl + the SQLite
amalgamation, so they are static and do not depend on the host glibc.

`sl-fast` only needs the system `sqlite3` library when built locally. It is
found next to `sessions-ls`, in `build/`, or on `PATH`; disable it with
`SESSION_LS_FAST=python` and force a path with `SESSION_LS_FAST=/path/to/sl-fast`.

`sessions-ls` is a small POSIX `sh` dispatcher: it sends `count`, `--json`,
`--plain` and piped output to `build/sl-fast`, and execs `sessions-ls.py` for
the interactive picker, `--watch` and `--help`. That keeps the tmux status bar
from paying the Python startup on every refresh.

`tlock` and `tlock-monitor` now live in their own repo:
[4lb0/tlock](https://github.com/4lb0/tlock), with its own releases and
installer.

## Usage

```
sessions-ls              # interactive picker, refreshes itself every second
sessions-ls | less       # pipeline: plain listing, newest activity first
sessions-ls --plain      # same as above, explicitly
sessions-ls --header     # plain listing with a header row
sessions-ls --json       # machine readable
sessions-ls count        # tmux status-bar counters (same as --count)
sl                       # short alias for sessions-ls
```

Interactive keys:

| key            | action                          |
| -------------- | ------------------------------- |
| `↑` `↓` / `j` `k` | move selection               |
| `1`…`9`, `0`   | jump to the 1st…10th row        |
| `/`            | filter the list                 |
| `Enter`        | jump to that pane in tmux       |
| `g` / `G`      | first / last                    |
| `r`            | re-sort by activity             |
| `C-a`          | open `pase tui`, then come back |
| `q` / `Esc`    | quit                            |

`C-a` hands the terminal to `pase tui` and returns to the picker when you quit
it, so the sessions list doubles as the entry point for PASE in the tmux popup.
If `pase` is not on `PATH` the footer says so instead of leaving the picker.

The first ten rows carry a shortcut: `1` to `9`, and `0` for the tenth. The
number sits immediately to the left of the session name, so it lines up with
the field the eye follows. It is the position in what is on screen, so after
filtering `2` is the second match. Rows below the tenth have no shortcut.

`/` filters as you type: case- and accent-insensitive, so `sincronizacion`
matches `Sincronización`, and multiple words are ANDed. While filtering, a
number still picks from the filtered list, `Enter` jumps to the highlighted
match, `Esc` returns to the full list.

Plain output is shaped like `ls -lht`: long-ish, human ages (`now`, `13m`,
`3h`, `2d`), sorted by most recent activity.

```
STATUS    AGENT     TMUX        ACTIVE  NAME
working  opencode albo:7.0   now     sessions-ls tmux session picker  ~/self/sessions-ls
awaiting claude   pausa:4.1  6h      Sincronización de datos del tablero  ~/work/pausa/all
```

## Statuses

| status     | meaning                                                  |
| ---------- | -------------------------------------------------------- |
| `working`  | the agent is busy (tool running / generating)             |
| `awaiting` | last turn finished, it is waiting for your next message   |
| `question` | the agent asked you a question, the dialog is on screen    |
| `approval` | a permission prompt is on screen, the agent is blocked    |
| `unknown`  | process found but its session could not be read           |

On a narrow terminal the status is abbreviated (`awa`, `wor`, `ask`) and the
agent kind / age columns are dropped before the session name is cut.

## How it works

* **Panes**: `tmux list-panes -a` gives pane id, pid, title and cwd.
* **Processes**: `ps` finds interactive `opencode` / `claude` / `pi` processes
  and maps them to a pane through their parent chain (`TMUX_PANE` as a
  fallback).
* **opencode sessions**: read-only SQLite on
  `~/.local/share/opencode/opencode.db` (`session_v2`). The pane title is
  `OC | <session title>`, so the title (plus the pane cwd) identifies the
  session; `time_busy` / `time_idle` give its status. A session with a running
  subagent is `working` even if its own turn is idle.
* **claude sessions**: transcripts in `~/.claude/projects/<munged-cwd>/*.jsonl`.
  The last `ai-title` entry matches the pane title; the last real transcript
  entry tells whether the turn ended.
* **pi sessions**: JSONL files in `~/.pi/agent/sessions/--<munged-cwd>--/`.
  The first line carries the session id and cwd, `session_info` entries carry
  the name, and the last assistant message's `stopReason` tells whether the
  turn ended. Pi titles the pane `π - <name> - <dir>` when the session has a
  name; when it has none and only one pi pane runs in that directory, the
  newest session there is shown as a (marked) guess, because pi rewrites its
  argv and `pi -c` leaves no trace on the command line.
* **matching**: a session is claimed by at most one pane. The id passed to
  `opencode -s` / `claude --resume` / `pi --session` wins, then the pane title.
  Panes with no title get a session created after their agent process started,
  so a second agent in the same directory does not inherit the first one's
  name or status. An opencode session that has no title yet shows its slug
  (e.g. `playful-wizard`).
* **prompts**: the bottom lines of the pane are checked for permission
  prompts (`approval`) and interactive question dialogs (`question`).
* **PASE summarizer runs**: one-shot calls made by `pase` (the
  `Do not use tools. Return only the requested…` prompt, `pi -p`,
  `--no-session`, `opencode run`) are never treated as live agents or pi
  sessions, so they cannot show up in the picker or the counters.

No dependencies beyond the Python 3 standard library.

## tmux binding

Bind it to a popup key, e.g. globally on `C-Space` with a fallback that keeps
Neovim's own `C-Space` mapping intact:

```tmux
bind -n C-Space if-shell -F '#{==:#{pane_current_command},nvim}' \
  'send-keys C-Space' \
  'display-popup -E -b rounded -w 90% -h 60% -T agents ~/bin/sessions-ls'
bind A display-popup -E -b rounded -w 90% -h 60% -T agents ~/bin/sessions-ls
```

`Enter` switches the client to the selected pane, whether it lives in the
current session or another one.

## Options

```
--plain, -l        print and exit
--json             JSON output
--header           header row in plain mode
--watch SECONDS    plain mode, reprint every N seconds
--interval SECONDS interactive refresh interval (default 1)
--count            tmux status-bar counters
```

Environment overrides: `SESSION_LS_OPENCODE_DB`, `SESSION_LS_CLAUDE_DIR`,
`SESSION_LS_PI_DIR`.

## Status bar counters

`sessions-ls --count` (or the `sessions-ls count` subcommand) prints the three
counters for a tmux `#()` segment, with their colors:

```
#[bg=#282a36]  #[fg=#50fa7b]3 W  #[fg=#ff5555]1 B  #[fg=#6272a4]4 I
```

`W` is working, `B` is blocked (question or approval prompt) and `I` is idle.
It prints nothing when no agent is running, and never fails: a broken counter
must not break the status bar. Wire it into `status-right` with
`#(~/bin/sessions-ls count)`.

## Performance

`collect()` is the expensive part, not Python itself: measured on this machine
(10 agents, macOS arm64), the Python path takes ~230 ms warm and up to 2–5 s
under load, because it shells out to `ps`/`tmux` and parses JSONL tails. The
native `sl-fast` collector enumerates processes itself (`/proc` on Linux,
`libproc`/`KERN_PROCARGS2` on macOS) instead of spawning `ps`, and brings
`count` down to **~50 ms** direct, or **~85 ms** through `sessions-ls count`
(the extra is Python startup). `--json`/`--plain` land in the same range.
The remaining floor is `tmux` itself. `SL_FAST_PS=1` forces the old `ps` path.
The picker still uses the Python implementation.

```bash
SESSION_LS_FAST=python sessions-ls count   # force the Python path
SL_FAST_PS=1 sessions-ls count             # native binary, ps fallback
SESSION_LS_FAST=$(pwd)/build/sl-fast sessions-ls --json
```

