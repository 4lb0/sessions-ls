#!/usr/bin/env python3
"""Verification suite for the `tlock` global test-suite lock (macOS).

Every test isolates itself with its own TLOCK_FILE inside a fresh temp dir.
The suite is deliberately dependency-free: stdlib unittest only.

Run directly:
    tlock python3 tests/test_tlock.py -v
Or via unittest discovery:
    tlock python3 -m unittest discover -s tests -v

Set TLOCK_BIN to test a different build of the tool.
"""

import errno
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TLOCK = os.path.abspath(os.environ.get("TLOCK_BIN") or os.path.join(REPO_ROOT, "tlock"))
PY = sys.executable or "python3"

HOLDER_SLEEP = 1.0          # how long a "holder" keeps the lock
WAIT_GRACE = 5.0            # generous upper bound for lock transitions


# --------------------------------------------------------------------------
# helpers
# --------------------------------------------------------------------------

def wait_until(predicate, timeout=WAIT_GRACE, interval=0.02):
    """Poll predicate() until truthy. Returns the final value."""
    deadline = time.monotonic() + timeout
    while True:
        value = predicate()
        if value:
            return value
        if time.monotonic() >= deadline:
            return value
        time.sleep(interval)


def pid_alive(pid):
    if not pid:
        return False
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


def read_text(path):
    with open(path) as fh:
        return fh.read()


def read_int(path, timeout=WAIT_GRACE):
    def _read():
        try:
            text = read_text(path).strip()
        except OSError:
            return None
        return int(text) if text.isdigit() else None
    return wait_until(_read, timeout=timeout)


def read_float(path, timeout=WAIT_GRACE):
    def _read():
        try:
            return float(read_text(path))
        except (OSError, ValueError):
            return None
    return wait_until(_read, timeout=timeout)


def read_json(path):
    with open(path) as fh:
        return json.load(fh)


def try_read_json(path):
    """Tolerant read: the writer truncates then writes, so readers can see partial JSON."""
    try:
        return read_json(path)
    except (OSError, ValueError):
        return None


SIMULATED_HOLDER = r"""
import fcntl, os, sys, time
path, content, ready, seconds = sys.argv[1], sys.argv[2], sys.argv[3], float(sys.argv[4])
fd = os.open(path, os.O_CREAT | os.O_RDWR, 0o644)
fcntl.flock(fd, fcntl.LOCK_EX)
if content != "__SKIP__":
    data = content.encode()
    os.ftruncate(fd, 0)
    os.lseek(fd, 0, os.SEEK_SET)
    os.write(fd, data)
open(ready, "w").write(str(os.getpid()))
time.sleep(seconds)
"""

_COUNTS = {"pass": 0, "fail": 0, "error": 0, "skip": 0}


class TlockTest(unittest.TestCase):
    """Base class: per-test sandbox, isolated lock file, process cleanup."""

    def setUp(self):
        self.tmp = os.path.realpath(tempfile.mkdtemp(prefix="tlock-verify-"))
        self.lock = os.path.join(self.tmp, "tlock.lock")
        self.env = dict(os.environ)
        self.env["TLOCK_FILE"] = self.lock
        self.env.pop("TLOCK_VERBOSE", None)
        self._procs = []
        self._extra_pids = []
        self.addCleanup(self._cleanup)

    # -- counting hook (works for both direct run and discovery) ----------
    def run(self, result=None):
        if result is None:
            return super().run(result)
        before = (len(result.failures), len(result.errors), len(result.skipped))
        try:
            return super().run(result)
        finally:
            after = (len(result.failures), len(result.errors), len(result.skipped))
            if after[0] > before[0]:
                _COUNTS["fail"] += 1
            elif after[1] > before[1]:
                _COUNTS["error"] += 1
            elif after[2] > before[2]:
                _COUNTS["skip"] += 1
            else:
                _COUNTS["pass"] += 1

    def _cleanup(self):
        for proc in self._procs:
            self.kill_proc(proc)
        for pid in self._extra_pids:
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        shutil.rmtree(self.tmp, ignore_errors=True)

    def kill_proc(self, proc):
        try:
            if proc.poll() is None:
                proc.kill()
            proc.wait(timeout=5)
        except Exception:
            pass
        for stream in (proc.stdin, proc.stdout, proc.stderr):
            try:
                if stream is not None:
                    stream.close()
            except Exception:
                pass

    # -- process helpers --------------------------------------------------
    def run_tlock(self, *args, timeout=20, env=None, cwd=None):
        return subprocess.run(
            [TLOCK, *args],
            capture_output=True,
            text=True,
            timeout=timeout,
            env=env or self.env,
            cwd=cwd or self.tmp,
        )

    def spawn(self, *args, env=None, cwd=None, new_session=True):
        proc = subprocess.Popen(
            [TLOCK, *args],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env or self.env,
            cwd=cwd or self.tmp,
            start_new_session=new_session,
        )
        self._procs.append(proc)
        return proc

    def finish(self, proc, timeout=15):
        out, err = proc.communicate(timeout=timeout)
        return proc.returncode, out, err

    def spawn_sh(self, body, pidfile=None, new_session=True):
        """Spawn `tlock sh -c body`, optionally recording the shell pid."""
        if pidfile:
            body = 'echo $$ > "%s"; %s' % (pidfile, body)
        return self.spawn("sh", "-c", body, new_session=new_session)

    def spawn_marker(self, enter_path, exit_path, hold):
        """Spawn a tlock-wrapped python command that records enter/exit times."""
        code = (
            "import time\n"
            "open(%r, 'w').write(repr(time.time()))\n"
            "time.sleep(%r)\n"
            "open(%r, 'w').write(repr(time.time()))\n"
        ) % (enter_path, hold, exit_path)
        return self.spawn(PY, "-c", code)

    def extra_pid(self, pid):
        self._extra_pids.append(pid)
        return pid

    # -- lock state helpers ----------------------------------------------
    def is_free(self):
        return self.run_tlock("--check").returncode == 0

    def is_locked(self):
        return self.run_tlock("--check").returncode == 1

    def wait_free(self, timeout=WAIT_GRACE):
        return wait_until(self.is_free, timeout=timeout)

    def wait_locked(self, timeout=WAIT_GRACE):
        return wait_until(self.is_locked, timeout=timeout)

    def start_holder(self, hold=HOLDER_SLEEP):
        """Start a holder and return (proc, shell_pid) once the lock is held."""
        pidfile = os.path.join(self.tmp, "holder.pid")
        proc = self.spawn_sh("sleep %s" % hold, pidfile=pidfile)
        pid = read_int(pidfile)
        self.assertTrue(pid, "holder never started")
        self.extra_pid(pid)
        self.assertTrue(self.wait_locked(), "holder never acquired the lock")
        return proc, pid

    def lock_size(self):
        try:
            return os.path.getsize(self.lock)
        except OSError:
            return -1

    def assert_lock_free_and_clean(self, msg=""):
        self.assertTrue(self.wait_free(), "lock not released %s" % msg)
        self.assertEqual(self.lock_size(), 0, "lock file not empty after release %s" % msg)


# --------------------------------------------------------------------------
# 1. invocation / usage
# --------------------------------------------------------------------------

class TestUsage(TlockTest):

    def test_no_args_usage_exit_2(self):
        res = self.run_tlock()
        self.assertEqual(res.returncode, 2, "no args must exit 2")
        self.assertEqual(res.stdout, "", "usage must go to stderr, not stdout")
        self.assertIn("Usage: tlock", res.stderr)

    def test_help_short_exit_2(self):
        res = self.run_tlock("-h")
        self.assertEqual(res.returncode, 2)
        self.assertEqual(res.stdout, "")
        self.assertIn("Usage: tlock", res.stderr)

    def test_help_long_exit_2(self):
        res = self.run_tlock("--help")
        self.assertEqual(res.returncode, 2)
        self.assertEqual(res.stdout, "")
        self.assertIn("Usage: tlock", res.stderr)

    def test_unknown_flag_is_reported_not_traced(self):
        res = self.run_tlock("--nope")
        self.assertEqual(res.returncode, 127,
                         "unknown flag should be an unrunnable command (127)")
        self.assertNotIn("Traceback", res.stderr,
                         "unknown flag must not dump a Python traceback")
        self.assert_lock_free_and_clean("after unknown flag")

    def test_check_ignores_extra_args(self):
        self.assertEqual(self.run_tlock("--check", "extra").returncode, 0)

    def test_status_ignores_extra_args(self):
        res = self.run_tlock("--status", "extra")
        self.assertEqual(res.returncode, 0)
        self.assertEqual(res.stdout.strip(), "free")


# --------------------------------------------------------------------------
# 2. exit code propagation and argv fidelity
# --------------------------------------------------------------------------

class TestExitCodes(TlockTest):

    def test_exit_0(self):
        res = self.run_tlock("sh", "-c", "exit 0")
        self.assertEqual(res.returncode, 0)

    def test_exit_1(self):
        res = self.run_tlock("sh", "-c", "exit 1")
        self.assertEqual(res.returncode, 1)

    def test_exit_42(self):
        res = self.run_tlock("sh", "-c", "exit 42")
        self.assertEqual(res.returncode, 42)

    def test_quoted_spaces_inside_sh(self):
        res = self.run_tlock("sh", "-c", 'echo "a b"')
        self.assertEqual(res.returncode, 0)
        self.assertEqual(res.stdout, "a b\n")

    def test_argv_with_spaces_and_quotes_is_not_resplit(self):
        res = self.run_tlock("printf", "%s|", "a b", "c'd", 'e"f')
        self.assertEqual(res.returncode, 0)
        self.assertEqual(res.stdout, "a b|c'd|e\"f|")

    def test_stdout_stderr_passthrough(self):
        res = self.run_tlock("sh", "-c", "echo out; echo err >&2; exit 3")
        self.assertEqual(res.returncode, 3)
        self.assertEqual(res.stdout, "out\n")
        self.assertEqual(res.stderr, "err\n")


# --------------------------------------------------------------------------
# 3. release after success / failure
# --------------------------------------------------------------------------

class TestRelease(TlockTest):

    def test_released_after_success(self):
        self.assertEqual(self.run_tlock("true").returncode, 0)
        self.assert_lock_free_and_clean("after success")

    def test_released_after_failing_command(self):
        self.assertEqual(self.run_tlock("sh", "-c", "exit 42").returncode, 42)
        self.assert_lock_free_and_clean("after exit 42")

    def test_released_after_command_signalled(self):
        res = self.run_tlock("sh", "-c", "kill -9 $$")
        self.assertTrue(self.wait_free(), "lock not released after child SIGKILL")
        self.assertEqual(self.lock_size(), 0)
        self.assertEqual(res.returncode, 137,
                         "child killed by SIGKILL should surface as 128+9")


# --------------------------------------------------------------------------
# 4. --check / --status
# --------------------------------------------------------------------------

class TestCheckStatus(TlockTest):

    def test_check_free_is_silent(self):
        res = self.run_tlock("--check")
        self.assertEqual(res.returncode, 0)
        self.assertEqual(res.stdout, "")
        self.assertEqual(res.stderr, "")

    def test_check_locked_is_silent(self):
        holder, _ = self.start_holder()
        try:
            res = self.run_tlock("--check")
            self.assertEqual(res.returncode, 1)
            self.assertEqual(res.stdout, "", "--check must not print when locked")
            self.assertEqual(res.stderr, "", "--check must not print when locked")
        finally:
            self.finish(holder)
        self.assert_lock_free_and_clean()

    def test_status_free(self):
        res = self.run_tlock("--status")
        self.assertEqual(res.returncode, 0)
        self.assertEqual(res.stdout, "free\n")
        self.assertEqual(res.stderr, "")

    def test_status_locked_reports_holder(self):
        pidfile = os.path.join(self.tmp, "holder.pid")
        holder = self.spawn_sh("sleep %s" % HOLDER_SLEEP, pidfile=pidfile)
        pid = read_int(pidfile)
        self.extra_pid(pid)
        self.assertTrue(self.wait_locked())
        try:
            res = self.run_tlock("--status")
            self.assertEqual(res.returncode, 1)
            self.assertIn("locked by pid %d" % holder.pid, res.stdout)
            self.assertIn("sleep %s" % HOLDER_SLEEP, res.stdout)
            self.assertIn(self.tmp, res.stdout)
            self.assertEqual(res.stderr, "")
        finally:
            self.finish(holder)

    def test_status_free_ignores_stale_metadata(self):
        with open(self.lock, "w") as fh:
            json.dump({"pid": 999999, "cmd": "ghost", "cwd": "/nope"}, fh)
        res = self.run_tlock("--status")
        self.assertEqual(res.returncode, 0)
        self.assertEqual(res.stdout.strip(), "free",
                         "stale metadata must not be shown when the lock is free")

    def test_check_creates_empty_lock_file(self):
        nested = os.path.join(self.tmp, "a", "b", "tlock.lock")
        env = dict(self.env, TLOCK_FILE=nested)
        self.assertEqual(self.run_tlock("--check", env=env).returncode, 0)
        self.assertTrue(os.path.exists(nested))
        self.assertEqual(os.path.getsize(nested), 0)


# --------------------------------------------------------------------------
# 5. waiting behavior / mutual exclusion
# --------------------------------------------------------------------------

class TestWaiting(TlockTest):

    def test_waiter_message_then_runs_after_holder(self):
        h_enter = os.path.join(self.tmp, "h.enter")
        h_exit = os.path.join(self.tmp, "h.exit")
        w_enter = os.path.join(self.tmp, "w.enter")
        w_exit = os.path.join(self.tmp, "w.exit")

        holder = self.spawn_marker(h_enter, h_exit, 0.9)
        self.assertTrue(wait_until(lambda: os.path.exists(h_enter)),
                        "holder never started")
        time.sleep(0.25)
        waiter = self.spawn_marker(w_enter, w_exit, 0.05)

        rc_w, out_w, err_w = self.finish(waiter)
        rc_h, out_h, err_h = self.finish(holder)

        self.assertEqual(rc_h, 0)
        self.assertEqual(rc_w, 0)
        self.assertIn("Waiting for lock held by pid %d" % holder.pid, err_w,
                      "waiter must announce the holder on stderr")
        self.assertEqual(err_h, "", "holder should never wait")

        h_end = read_float(h_exit)
        w_start = read_float(w_enter)
        self.assertGreaterEqual(w_start, h_end - 0.02,
                                "second critical section started before the first ended")
        self.assert_lock_free_and_clean()

    def test_two_waiters_queue_without_overlap(self):
        files = {}
        procs = []
        for name, hold in (("holder", 0.7), ("w1", 0.1), ("w2", 0.1)):
            files[name] = (os.path.join(self.tmp, name + ".enter"),
                           os.path.join(self.tmp, name + ".exit"))
            procs.append(self.spawn_marker(files[name][0], files[name][1], hold))
            if name == "holder":
                self.assertTrue(wait_until(lambda: os.path.exists(files["holder"][0])))
                time.sleep(0.15)

        results = [self.finish(p) for p in procs]
        for name, (rc, out, err) in zip(("holder", "w1", "w2"), results):
            self.assertEqual(rc, 0, "%s failed: %s" % (name, err))
        for name in ("w1", "w2"):
            self.assertIn("Waiting for lock held by pid", results[1][2] + results[2][2],
                          "%s did not wait" % name)

        spans = []
        for name in ("holder", "w1", "w2"):
            spans.append((read_float(files[name][0]), read_float(files[name][1]), name))
        spans.sort()
        for (s1, e1, n1), (s2, e2, n2) in zip(spans, spans[1:]):
            self.assertLessEqual(e1, s2 + 0.02,
                                 "critical sections overlap: %s [%s,%s] vs %s [%s,%s]"
                                 % (n1, s1, e1, n2, s2, e2))
        self.assert_lock_free_and_clean()

    def test_queue_repeated_rounds(self):
        for round_no in range(3):
            with self.subTest(round=round_no):
                a = self.spawn_marker(os.path.join(self.tmp, "a%d.e" % round_no),
                                      os.path.join(self.tmp, "a%d.x" % round_no), 0.25)
                self.assertTrue(wait_until(
                    lambda: os.path.exists(os.path.join(self.tmp, "a%d.e" % round_no))))
                b = self.spawn_marker(os.path.join(self.tmp, "b%d.e" % round_no),
                                      os.path.join(self.tmp, "b%d.x" % round_no), 0.05)
                rc_a, _, err_a = self.finish(a)
                rc_b, _, err_b = self.finish(b)
                self.assertEqual((rc_a, rc_b), (0, 0), err_a + err_b)
                a_end = read_float(os.path.join(self.tmp, "a%d.x" % round_no))
                b_start = read_float(os.path.join(self.tmp, "b%d.e" % round_no))
                self.assertGreaterEqual(b_start, a_end - 0.02,
                                        "round %d overlapped" % round_no)


# --------------------------------------------------------------------------
# 6. metadata
# --------------------------------------------------------------------------

class TestMetadata(TlockTest):

    def test_metadata_while_held(self):
        pidfile = os.path.join(self.tmp, "holder.pid")
        holder = self.spawn_sh("sleep 1.0", pidfile=pidfile)
        shell_pid = read_int(pidfile)
        self.extra_pid(shell_pid)
        self.assertTrue(self.wait_locked())
        try:
            meta = wait_until(lambda: try_read_json(self.lock))
            self.assertIsNotNone(meta, "metadata was never written")
            self.assertEqual(meta["pid"], holder.pid)
            self.assertIsInstance(meta["started_at"], int)
            self.assertLessEqual(abs(meta["started_at"] - int(time.time())), 10)
            self.assertEqual(os.path.realpath(meta["cwd"]), self.tmp)
            self.assertEqual(meta["cmd"], "sh -c echo $$ > \"%s\"; sleep 1.0" % pidfile)
            self.assertEqual(set(meta), {"pid", "started_at", "cwd", "cmd"})
        finally:
            self.finish(holder)
        self.assert_lock_free_and_clean()

    def test_metadata_overwritten_by_next_holder(self):
        first = self.spawn("sh", "-c", "sleep 0.5")
        self.assertTrue(self.wait_locked())
        meta1 = wait_until(lambda: try_read_json(self.lock))
        self.assertIsNotNone(meta1, "first holder never wrote metadata")
        self.finish(first)

        second = self.spawn("sh", "-c", "sleep 0.5; true")
        self.assertTrue(self.wait_locked())
        meta2 = wait_until(
            lambda: (lambda m: m if m and m.get("pid") == second.pid else None)(
                try_read_json(self.lock)))
        self.assertIsNotNone(meta2, "second holder did not overwrite the metadata")
        self.assertNotEqual(meta1["pid"], meta2["pid"])
        self.assertEqual(meta2["cmd"], "sh -c sleep 0.5; true")
        self.finish(second)
        self.assert_lock_free_and_clean()

    def test_metadata_empty_after_release(self):
        self.assertEqual(self.run_tlock("sh", "-c", "exit 0").returncode, 0)
        self.assertTrue(self.wait_free())
        self.assertEqual(self.lock_size(), 0)

    def test_metadata_cleaned_when_command_cannot_start(self):
        self.run_tlock("definitely-not-a-real-command-xyz")
        self.assertTrue(self.wait_free())
        self.assertEqual(self.lock_size(), 0,
                         "stale metadata left behind after a failed exec")


# --------------------------------------------------------------------------
# 7. signals
# --------------------------------------------------------------------------

class TestSignals(TlockTest):

    def _signal_test(self, sig, script, expected_rc, label):
        pidfile = os.path.join(self.tmp, "child.pid")
        proc = self.spawn_sh(script, pidfile=pidfile)
        child = read_int(pidfile)
        self.assertTrue(child, "%s: child never started" % label)
        self.extra_pid(child)
        self.assertTrue(self.wait_locked())
        time.sleep(0.5)
        proc.send_signal(sig)
        rc, out, err = self.finish(proc, timeout=10)

        problems = []
        if rc != expected_rc:
            problems.append("exit code %r, expected %r" % (rc, expected_rc))
        if not wait_until(lambda: not pid_alive(child), 2.0):
            problems.append("wrapped child (pid %d) survived the signal" % child)
        if problems:
            self.fail("%s: %s; stderr=%r" % (label, "; ".join(problems), err[-400:]))
        self.assert_lock_free_and_clean("after " + label)
        return out, err

    def test_sigterm_forwarded_child_handles_it(self):
        marker = os.path.join(self.tmp, "term.marker")
        self._signal_test(
            signal.SIGTERM,
            'trap "echo TERM > %s; exit 9" TERM; sleep 3' % marker,
            9,
            "SIGTERM handled")
        self.assertTrue(os.path.exists(marker), "child never received SIGTERM")

    def test_sigint_forwarded_child_handles_it(self):
        marker = os.path.join(self.tmp, "int.marker")
        self._signal_test(
            signal.SIGINT,
            'trap "echo INT > %s; exit 8" INT; sleep 3' % marker,
            8,
            "SIGINT handled")
        self.assertTrue(os.path.exists(marker), "child never received SIGINT")

    def test_sigterm_unescaped_child_exit_143(self):
        self._signal_test(signal.SIGTERM, "exec sleep 3", 143, "SIGTERM default")

    def test_sigint_unescaped_child_exit_130(self):
        self._signal_test(signal.SIGINT, "exec sleep 3", 130, "SIGINT default")

    def test_sigterm_does_not_leave_grandchildren_running(self):
        gpidfile = os.path.join(self.tmp, "grand.pid")
        proc = self.spawn_sh("sleep 30 & echo $! > %s; wait" % gpidfile)
        grand = read_int(gpidfile)
        self.assertTrue(grand, "grandchild never started")
        self.extra_pid(grand)
        self.assertTrue(self.wait_locked())
        time.sleep(0.4)
        proc.send_signal(signal.SIGTERM)

        # The whole point of the lock is one heavy suite at a time; if the
        # signal only reaches the direct child, the real work keeps running.
        self.assertTrue(
            wait_until(lambda: not pid_alive(grand), 3.0),
            "SIGTERM to tlock left the real work (pid %d) running: the signal "
            "never reached the process group" % grand)
        self.assertTrue(wait_until(lambda: proc.poll() is not None, 3.0),
                        "tlock did not exit after SIGTERM")
        rc, out, err = self.finish(proc, timeout=5)
        self.assertEqual(rc, 143, "tlock exit code %r, expected 143" % rc)
        self.assert_lock_free_and_clean("after SIGTERM with grandchild")

    def test_sigint_during_child_start_is_clean(self):
        pidfile = os.path.join(self.tmp, "early.pid")
        problems = []
        for delay in (0.0, 0.01, 0.02, 0.03, 0.05):
            proc = self.spawn_sh("sleep 2", pidfile=pidfile)
            child = read_int(pidfile, timeout=1.5)
            if child:
                self.extra_pid(child)
            try:
                os.remove(pidfile)
            except OSError:
                pass
            time.sleep(delay)
            proc.send_signal(signal.SIGINT)
            rc, out, err = self.finish(proc, timeout=8)
            if child and not wait_until(lambda: not pid_alive(child), 1.5):
                problems.append((delay, rc, "orphaned child %d" % child))
                try:
                    os.kill(child, signal.SIGKILL)
                except OSError:
                    pass
            if "Traceback" in err:
                problems.append((delay, rc,
                                 "traceback: " + err.strip().splitlines()[-1]))
        self.assertEqual(problems, [],
                         "SIGINT during startup is not clean: %r" % (problems,))


# --------------------------------------------------------------------------
# 8. missing / unrunnable command
# --------------------------------------------------------------------------

class TestMissingCommand(TlockTest):

    def test_missing_command_exit_127_no_traceback(self):
        res = self.run_tlock("definitely-not-a-real-command-xyz")
        self.assertEqual(res.returncode, 127,
                         "command not found should exit 127, got %r" % res.returncode)
        self.assertNotIn("Traceback", res.stderr)

    def test_missing_command_releases_lock(self):
        self.run_tlock("definitely-not-a-real-command-xyz")
        self.assertTrue(self.wait_free())
        self.assertEqual(self.lock_size(), 0)

    def test_non_executable_file(self):
        path = os.path.join(self.tmp, "not-exec.sh")
        with open(path, "w") as fh:
            fh.write("#!/bin/sh\nexit 0\n")
        os.chmod(path, 0o644)
        res = self.run_tlock(path)
        self.assertEqual(res.returncode, 126,
                         "non-executable command should exit 126, got %r" % res.returncode)
        self.assertNotIn("Traceback", res.stderr)
        self.assertTrue(self.wait_free())


# --------------------------------------------------------------------------
# 9. TLOCK_FILE handling
# --------------------------------------------------------------------------

class TestLockPath(TlockTest):

    def test_nested_dir_is_created(self):
        nested = os.path.join(self.tmp, "x", "y", "z", "tlock.lock")
        env = dict(self.env, TLOCK_FILE=nested)
        res = self.run_tlock("sh", "-c", "exit 0", env=env)
        self.assertEqual(res.returncode, 0)
        self.assertTrue(os.path.isfile(nested))
        self.assertEqual(os.path.getsize(nested), 0)

    def test_env_override_does_not_touch_home_cache(self):
        home = os.path.join(self.tmp, "home")
        os.makedirs(home)
        env = dict(self.env, HOME=home)
        self.assertEqual(self.run_tlock("true", env=env).returncode, 0)
        self.assertFalse(os.path.exists(os.path.join(home, ".cache", "tlock.lock")),
                         "TLOCK_FILE was ignored in favour of ~/.cache/tlock.lock")

    def test_lock_file_permissions_are_not_group_or_world_writable(self):
        self.run_tlock("true")
        mode = os.stat(self.lock).st_mode & 0o777
        self.assertEqual(mode & 0o022, 0, "lock file is group/world writable: %o" % mode)
        self.assertEqual(mode & 0o600, 0o600)

    @unittest.skipUnless(os.path.exists("/Users/albo/.local/bin/tlock"),
                         "symlinked install not present")
    def test_symlinked_entrypoint_works(self):
        env = dict(self.env)
        res = subprocess.run(["/Users/albo/.local/bin/tlock", "--status"],
                             capture_output=True, text=True, env=env)
        self.assertEqual(res.returncode, 0)
        self.assertEqual(res.stdout.strip(), "free")


# --------------------------------------------------------------------------
# 10. corrupt / foreign lock files
# --------------------------------------------------------------------------

class TestCorruptMetadata(TlockTest):

    def _simulated_holder(self, content, seconds=2.0):
        ready = os.path.join(self.tmp, "ready")
        proc = subprocess.Popen(
            [PY, "-c", SIMULATED_HOLDER, self.lock, content, ready, str(seconds)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self._procs.append(proc)
        self.assertTrue(wait_until(lambda: os.path.exists(ready)),
                        "simulated holder failed: %s" % proc.stderr.read() if proc.poll() is not None else "timeout")
        self.assertTrue(self.wait_locked())
        return proc

    def test_status_with_garbage_metadata(self):
        proc = self._simulated_holder("not json at all {{{")
        try:
            res = self.run_tlock("--status")
            self.assertEqual(res.returncode, 1)
            self.assertIn("locked by pid ?", res.stdout)
            self.assertNotIn("Traceback", res.stderr)
        finally:
            proc.kill()
            proc.wait()

    def test_status_with_empty_metadata(self):
        proc = self._simulated_holder("")
        try:
            res = self.run_tlock("--status")
            self.assertEqual(res.returncode, 1)
            self.assertIn("locked by pid ?", res.stdout)
            self.assertNotIn("Traceback", res.stderr)
        finally:
            proc.kill()
            proc.wait()

    def test_waiting_message_with_garbage_metadata(self):
        proc = self._simulated_holder("[[[")
        try:
            waiter = self.spawn("true")
            rc, out, err = self.finish(waiter)
            self.assertEqual(rc, 0)
            self.assertIn("Waiting for lock held by pid ?", err)
            self.assertNotIn("Traceback", err)
        finally:
            proc.kill()
            proc.wait()


# --------------------------------------------------------------------------
# 11. lock lifetime vs child lifetime  (the important one)
# --------------------------------------------------------------------------

class TestLockLifetime(TlockTest):

    def test_lock_outlives_child_after_parent_sigkill(self):
        pidfile = os.path.join(self.tmp, "child.pid")
        proc = self.spawn_sh("exec sleep 4", pidfile=pidfile)
        child = read_int(pidfile)
        self.assertTrue(child, "child never started")
        self.extra_pid(child)
        self.assertTrue(self.wait_locked())
        time.sleep(0.3)

        proc.kill()          # SIGKILL the tlock parent
        proc.wait()

        self.assertTrue(pid_alive(child),
                        "the wrapped child should still be running (test setup)")
        check = self.run_tlock("--check").returncode
        status = self.run_tlock("--status")

        fd_info = subprocess.run(["lsof", "-p", str(child), "-Fn"],
                                 capture_output=True, text=True).stdout
        inherited = [line for line in fd_info.splitlines()
                     if line.startswith("n") and self.lock in line]

        self.assertEqual(
            check, 1,
            "lock was released while the wrapped child (pid %d) is still running: "
            "another suite can now start concurrently. child open fds on lock: %r"
            % (child, inherited))
        self.assertEqual(status.returncode, 1)


# --------------------------------------------------------------------------
# 12. concurrent start race on the waiting message
# --------------------------------------------------------------------------

class TestStartRace(TlockTest):

    def test_simultaneous_holder_and_waiter(self):
        unknown = 0
        for _ in range(6):
            h = self.spawn("sh", "-c", "sleep 0.35")
            w = self.spawn("sh", "-c", "true")
            rc_h, _, _ = self.finish(h)
            rc_w, _, err_w = self.finish(w)
            self.assertEqual((rc_h, rc_w), (0, 0))
            if "Waiting for lock held by pid" in err_w:
                self.assertNotIn("Traceback", err_w)
                if "Waiting for lock held by pid ?" in err_w:
                    unknown += 1
            self.assertTrue(self.wait_free())
        # Not a failure either way; the count is diagnostic (see report).
        self.assertLessEqual(unknown, 6)


# --------------------------------------------------------------------------

def tearDownModule():
    total = sum(_COUNTS.values())
    verdict = "PASS" if (_COUNTS["fail"] == 0 and _COUNTS["error"] == 0) else "FAIL"
    print("\n" + "=" * 68)
    print("TLOCK VERIFICATION SUMMARY: %s" % verdict)
    print("  passed: %d   failed: %d   errors: %d   skipped: %d   (total %d)"
          % (_COUNTS["pass"], _COUNTS["fail"], _COUNTS["error"], _COUNTS["skip"], total))
    print("  tool under test: %s" % TLOCK)
    print("=" * 68)


if __name__ == "__main__":
    unittest.main(verbosity=2)
