# `sl-fast` — the non-interactive `sessions-ls` data path in C

A single binary that reproduces the Python `collect()` pipeline of
`../../sessions-ls` (v0.8.0) for the modes that do not need a terminal:

| Mode                | Python equivalent          | Parity                        |
|---------------------|----------------------------|-------------------------------|
| `--count` / `count` | `sessions-ls count`        | **byte for byte**             |
| `--json`            | `sessions-ls --json`       | byte for byte except the two clock-derived fields |
| `--plain`, `--header` | `sessions-ls --plain` / `--header` | byte for byte except the age column |
| `--watch N`         | same                       | same as `--plain`             |
| `--version`, `--help` | same                     | same text for `--version`     |

There is no TUI: with no flags on a terminal the plain listing is printed
instead of opening the picker.

Build:

    make build/sl-fast

or, equivalently:

    cc -std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -Wall -Wextra -O2 \
       $(pkg-config --cflags sqlite3) src/sl_fast/*.c \
       $(pkg-config --libs sqlite3) -lm -o build/sl-fast

`sqlite3` comes from the system; nothing is vendored.

## Layout

| File        | Contents |
|-------------|----------|
| `common.h`  | shared types, hashes, buffer, module contracts |
| `util.c`    | allocation, `sbuf`, hash maps, paths (`posixpath` semantics), `stat`, time parsing |
| `text.c`    | whitespace classes, casefold, `norm()`, `fold_text()` |
| `jsonp.c`   | strict JSON reader (arena per line) and JSON string escaping |
| `fileio.c`  | bounded head/tail reads and a `str.splitlines()` equivalent |
| `exec.c`    | `run()` (capture stdout, 5 s deadline) and a concurrent runner |
| `tmux.c`    | `list-panes` parsing, capture-pane prompt filter |
| `proc.c`    | `ps -eo pid=,ppid=,lstart=,command=` parsing, TUI detection, pane ownership |
| `procsys.c` | native process snapshot (`/proc` on Linux, `libproc`/`sysctl` on macOS) + `TMUX_PANE` lookup |
| `paths.c`   | the three index roots, `SESSION_LS_*` overrides, newest-jsonl listing |
| `oc.c`      | opencode SQLite index (recursive CTE + legacy fallback) |
| `claude.c`  | Claude Code JSONL tails |
| `pi.c`      | pi JSONL head + tail |
| `match.c`   | `session_arg`, pane hints, `hint_matches`, `match_group` |
| `collect.c` | the `collect()` pipeline |
| `render.c`  | `--count`, `--plain`, `--json` |
| `main.c`    | argument parsing and the mode dispatch |

## What is replicated

Everything the reference implementation does in those modes:

- `tmux list-panes -a -F <9 SEP-joined fields>` and `tmux capture-pane -p -t
  <pane> -S -12`, including the "last 10 non-blank lines" filter.
- The process snapshot: pid, ppid, argv and start time.  It comes from the
  kernel instead of `ps` (see below) and is interchangeable with
  `ps -eo pid=,ppid=,lstart=,command=` + `ps eww -o pid=,command= -p …`, which
  remain available as the fallback.  Same 20-step ancestor walk, same
  `TMUX_PANE` fallback, same `(score, argc == 1)` preference when two
  processes claim the same pane.
- `looks_like_tui()` for opencode / claude / pi, with the same subcommand and
  flag tables.
- opencode: the recursive `session_v2` CTE verbatim, the `session` fallback,
  `time_busy`/`time_idle` status, the 2 h stale-busy guard, family (subagent)
  activity aggregation, `local()` filtering by `normpath(directory)` and the
  `(time_viewed, time_updated)` order.
- claude: 256 KiB tail, `ai-title`, `message.stop_reason`, the skip-type list,
  the 90 s mtime rule and the 2 h stale-working rule.
- pi: 64 KiB head (header id/timestamp, `session_info` name, first user line
  truncated to 80 codepoints) + 256 KiB tail, `stopReason` table, all the same
  fallbacks.
- `session_arg()` for `-s/--session`, `-r/--resume`, `--session-id`, `--fork`,
  `pi -c/--continue`, and the `len(sid) >= 4` prefix rule.
- `pane_hint()` / `hint_matches()` for all three kinds, including the
  ellipsis-prefix rule.
- `match_group()` in its four phases, the shared "used session" set across
  directory groups, the pi single-pane guess, and the stable sort by activity.
- `APPROVAL_RE` / `QUESTION_RE` (no regex engine: literal + small matchers),
  and the `--count` counters.
- `SESSION_LS_OPENCODE_DB`, `SESSION_LS_CLAUDE_DIR`, `SESSION_LS_PI_DIR`, and
  `HOME`/`NO_COLOR` handling.

## Native process enumeration

`ps -eo pid=,ppid=,lstart=,command=` costs ~65 ms for ~1 000 processes on
macOS, which used to be the single biggest item.  `procsys.c` reads the same
facts from the OS instead:

| | Linux | macOS |
|---|---|---|
| pids | `readdir("/proc")` | `proc_listpids(PROC_ALL_PIDS)` |
| ppid, start | `/proc/<pid>/stat` field 4, field 22 + `/proc/stat` `btime` | `proc_pidinfo(PROC_PIDTBSDINFO)` → `pbi_ppid`, `pbi_start_tvsec` |
| argv | `/proc/<pid>/cmdline` (NUL separated) | `sysctl(KERN_PROCARGS2)`, skipping `argc`/`exec_path`/padding |
| `TMUX_PANE` (orphans only) | `/proc/<pid>/environ` | the same `KERN_PROCARGS2` buffer |

That is ~9 ms for ~900 processes (0.02 ms `proc_listpids`, ~1 ms
`proc_pidinfo`, ~8 ms `KERN_PROCARGS2`).  The snapshot is taken while
`tmux list-panes` and the SQLite index are in flight, so it is almost entirely
hidden.

Three deliberate details:

- **Order.**  The list is sorted by pid because `ps` lists ascending pid and
  the first process to claim a pane wins a score tie.
- **Start time.**  Whole epoch seconds, exactly what `lstart` prints and
  `time.mktime(time.strptime(...))` returns, so `last_activity` for an
  unmatched pane stays byte-identical.
- **Unreadable processes.**  A pid that `proc_pidinfo` refuses (other users'
  processes, kernel tasks) is skipped.  They can never be an agent's ancestor
  in a pane owned by the invoking user, and `ps`-mode stays one env var away.

`SL_FAST_PS=1` forces the old `ps` path (useful with a fake `ps` on `PATH`);
`SL_FAST_PS=0` is the explicit default.  Any platform without a backend
(`#if !__APPLE__ && !__linux__`) compiles the `ps` path only.

Two accepted differences from the `ps` parser, both only for exotic processes:

- argv keeps its real element boundaries, so an argument (or `argv[0]`)
  containing whitespace no longer splits into several tokens the way
  `ps command=` + `str.split()` does.  For agents this is strictly more
  accurate; it can only change `looks_like_tui`/`session_arg` for a process
  whose title or path contains spaces.
- The environment of processes that the kernel hides (some short-lived
  platform binaries on macOS) is unavailable to both paths, so the
  `TMUX_PANE` fallback matches `ps eww` there too.

## Known deviations

1. `--json`: `active_seconds` is computed from the C process clock, so two
   runs a second apart differ. `last_activity` matches whenever the
   underlying session did not change between the two runs (compare with
   `jq -S 'map(del(.active_seconds))'`; add `del(.last_activity)` against a
   live, busy machine).
2. `--plain`: the `ACTIVE` column is a live age, so compare after normalizing
   it (the rest of the row is byte-identical).
3. Unicode: matching needs `norm()` = collapse whitespace + strip + casefold.
   The casefold here is algorithmic for ASCII, Latin-1 Supplement, Latin
   Extended-A/B, Greek and Cyrillic; other scripts are compared unchanged.
   Titles are compared exactly (accents included, as in Python), so this only
   matters for scripts outside those ranges. `fold_text()` (NFKD + strip
   marks + casefold) additionally folds Latin-1/Extended-A accents, fullwidth
   ASCII and the common ligatures; it is provided for completeness but no
   non-interactive mode uses it (Python only calls it from the picker's
   search). No `setlocale()` is ever called, so nothing depends on the
   environment.
4. Invalid UTF-8 inside a JSON string is replaced with U+FFFD per invalid
   byte, which is what Python's `errors="replace"` produces for the common
   cases (a truncated multi-byte sequence yields one U+FFFD per byte here,
   one per maximal subpart in CPython).
5. `--help` prints an equivalent usage text, not argparse's exact formatting;
   unknown options exit 2 with a usage line like argparse does.
6. Argparse prefix abbreviations are supported for long options
   (`--pl`, `--js`, …); ambiguity is an error, as in argparse.
7. The interactive picker is not implemented; the plain listing is printed
   when stdout and stdin are terminals.

## Performance

`ps -eo …` dominates both implementations. On macOS arm64, `ps` costs ~60 ms
for ~1 100 processes (and much more under load); the binary removes the
interpreter start-up and the JSON parsing, overlaps `ps` with
`tmux list-panes`, loads the SQLite index while their output is parsed, and
runs every `capture-pane` concurrently.

Interleaved medians of 10 runs, load average ~5 on 8 cores (`--count`):

| | median | min |
|---|---|---|
| `python3 sessions-ls count` (Python reference) | 258 ms | 237 ms |
| `build/sl-fast --count`, before the native snapshot (`ps`) | 125 ms | 120 ms |
| `build/sl-fast --count`, native snapshot | **60 ms** | **55 ms** |
| of which `ps -eo pid=,ppid=,lstart=,command=` alone | 68 ms | 65 ms |

So the native snapshot removes ~65 ms: 2.1x faster than the previous binary
and 4.3x faster than the Python reference.  Inside the 60 ms: the native
snapshot ~9.5 ms (overlapped with), `tmux list-panes` ~13 ms, SQLite ~6 ms,
Claude/pi transcript tails + matching + the concurrent `capture-pane` batch
~36 ms.

The floor is now `tmux` itself: `list-panes` ~13 ms and `capture-pane` ~7 ms
per working pane (they run concurrently), plus the transcript tails.  The next
levers would be caching transcript tails between invocations (they rarely
change) and fetching `KERN_PROCARGS2` only for processes whose `pbi_comm` looks
like an agent (~1 ms instead of ~8 ms) — both at some cost in fidelity.


## Testing notes

The behaviour was diffed against the Python script in three ways:

- live machine with opencode/claude/pi agents running (`--count` compared 25
  times in a row over ~3 minutes, zero mismatches);
- a deterministic fixture: a fake `tmux` and `ps` on `PATH`, an opencode
  SQLite database (current and legacy schemas, plus a corrupt one and one that
  is a directory), Claude and pi transcripts with the sticky cases (skip
  types, stale busy, hints with ellipsis/accents/Greek, invalid UTF-8,
  unreadable files), several `HOME`s and the no-tmux / no-agent paths;
- sanitized builds (`-fsanitize=address,undefined`) over the fixture and the
  live environment, a clean `gcc` build on Linux x86_64, and a warning-free
  `i686-linux-gnu-gcc -m32 -fsyntax-only` compile;
- the native snapshot diffed process by process against `ps` (0 ppid and 0
  start-time mismatches over ~900 shared pids), and the whole native path
  compared with `SL_FAST_PS=1` and with the Python reference on macOS and,
  inside a container, on Linux (real `/proc`, real `ps`, a fake `tmux` shim
  because tmux 3.4 escapes `\x1f` in `-F` output).

