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
- `ps -eo pid=,ppid=,lstart=,command=` (one whitespace split, `command` as the
  tail), the 20-step ancestor walk, the `TMUX_PANE` fallback via
  `ps eww -o pid=,command= -p …`, and the `(score, argc == 1)` preference when
  two processes claim the same pane.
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

Interleaved medians of 7 runs, load average ~11 on 8 cores:

| | `--count`, median wall |
|---|---|
| `ps -eo …` alone | 62 ms |
| `build/sl-fast --count` | **101 ms** (min 97) |
| `python3 sessions-ls count` | **218 ms** (min 202) |

~2.2x faster in wall clock (117 ms saved per invocation). Inside those 101 ms:
`ps` + `tmux list-panes` 63 ms, parsing both 5 ms, SQLite 6 ms, the
concurrent `capture-pane` batch 24 ms, process start-up and exec ~5 ms.

The surviving cost is the `ps` subprocess, kept for behavioural parity.
Reading `/proc/<pid>/{stat,cmdline}` on Linux or `sysctl(KERN_PROCARGS2)` on
macOS is the next step (~3 ms on Linux per `docs/python-to-c.md`); cache the
`fold_text`/`pane_hint` results and the transcript tails if this ever becomes
hot inside `pase`.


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
  `i686-linux-gnu-gcc -m32 -fsyntax-only` compile.

