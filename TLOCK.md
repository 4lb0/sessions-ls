# tlock

Global exclusive lock so only one heavy test suite runs at a time on this
laptop. Advisory: only commands launched through `tlock` respect it.

## Usage

```bash
tlock pytest tests/auth
tlock npm test -- --run
tlock --check     # 0 = free, 1 = locked, silent
tlock --status    # "free" or "locked by pid …: <cmd> (<cwd>)"
```

`tlock` waits if another suite holds the lock, prints who it is waiting for to
stderr, then runs the command in the foreground.

## Guarantees

- The lock is held for the lifetime of the wrapped process tree, including
  after a `SIGKILL` of the `tlock` wrapper: the child inherits the lock fd.
- `SIGINT`/`SIGTERM` are forwarded to the wrapped process group, not just the
  direct child, so grandchildren (the real test runner) stop too.
- Exit codes are preserved; signal deaths use shell conventions (`130` for
  SIGINT, `143` for SIGTERM, `137` for SIGKILL).
- Missing command → `127`, non-executable → `126`, both without a traceback.
- The lock file is per-user (`0600`, `~/.cache/tlock.lock`); override with
  `TLOCK_FILE`.

Known limitation: a child that deliberately closes the inherited fd (or a
daemon that detaches) stops holding the lock. Use `tlock` for the test runner
itself, not for a launcher that daemonizes.

## Monitor

`tlock-monitor` samples the process table and reports suites that bypass
`tlock`, concurrent suites, and a lock held by a dead/non-tlock process.

```bash
tlock-monitor                 # follow, status every 10 s
tlock-monitor --once          # one sample, exit 1 on a violation
tlock-monitor --once --json   # machine-readable
tail -f ~/.cache/tlock-monitor.log
cat ~/.cache/tlock-monitor.status
```

It is read-only and never takes the lock. Alerts look like:

```
[2026-11-30T09:40:01] ALERT  test runner without tlock: pid 12345  pytest tests/
[2026-11-30T09:40:02] ALERT  2 test suites at once: pid 12345 … | pid 12346 …
```

## Install

```bash
ln -sf "$PWD/tlock" ~/bin/tlock
ln -sf "$PWD/tlock-monitor" ~/bin/tlock-monitor
```

## Tests

```bash
tlock python3 tests/test_tlock.py -v
tlock python3 -m unittest discover -s tests -v
```

The suite covers exit codes, locking and waiting, metadata, signals, missing
commands, `TLOCK_FILE`, and lock lifetime after a parent `SIGKILL`.
