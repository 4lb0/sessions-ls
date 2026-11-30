#!/usr/bin/env python3
"""Tests for tlock-monitor's process classification and sampling."""

import importlib.machinery
import importlib.util
import os
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent


def _load():
    loader = importlib.machinery.SourceFileLoader(
        "tlock_monitor", str(REPO / "tlock-monitor"))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


mon = _load()
Proc = mon.Proc


def proc(pid, ppid, *argv):
    return Proc(pid, ppid, " ".join(argv), list(argv))


class TestDetection(unittest.TestCase):
    def assert_runner(self, expected, *argv):
        self.assertEqual(mon._is_runner(proc(1, 0, *argv)), expected, argv)

    def test_pytest(self):
        self.assert_runner(True, "pytest", "-q")
        self.assert_runner(True, "/usr/bin/python3", "-m", "pytest")
        self.assert_runner(True, "python3", "tests/test_foo.py")
        self.assert_runner(True, "/opt/.../Python", "-m", "unittest")

    def test_vitest_and_jest_via_node(self):
        self.assert_runner(
            True, "node", "/x/node_modules/vitest/vitest.mjs", "run")
        self.assert_runner(True, "node", "/x/jest.js", "--runInBand")
        self.assert_runner(True, "node", "--test")
        self.assert_runner(
            False, "node", "/x/vitest/dist/workers/forks.js")
        self.assert_runner(False, "vim", "tests/test_foo.py")

    def test_node_package_managers(self):
        self.assert_runner(True, "node", "/x/pnpm.cjs", "test")
        self.assert_runner(True, "node", "/x/pnpm.cjs", "run", "test:frontend")
        self.assert_runner(True, "node", "/x/npm-cli.js", "test")
        self.assert_runner(True, "node", "/x/corepack.cjs", "pnpm", "test")
        self.assert_runner(False, "node", "/x/pnpm.cjs", "run", "build")

    def test_other_runners(self):
        self.assert_runner(True, "npm", "test")
        self.assert_runner(True, "pnpm", "test")
        self.assert_runner(True, "yarn", "test")
        self.assert_runner(True, "bun", "test")
        self.assert_runner(True, "deno", "test")
        self.assert_runner(True, "go", "test", "./...")
        self.assert_runner(True, "cargo", "test")
        self.assert_runner(True, "make", "test")
        self.assert_runner(False, "make", "build")
        self.assert_runner(True, "vitest", "run")
        self.assert_runner(True, "playwright", "test")

    def test_tlock_wrapper_is_not_a_runner(self):
        self.assert_runner(False, "python3", "/Users/x/tlock", "pytest", "-q")
        self.assertTrue(mon._is_tlock(
            proc(1, 0, "python3", "/Users/x/tlock", "pytest")))


class TestSample(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.old_lock = mon.LOCK_FILE
        mon.LOCK_FILE = Path(self.tmp.name) / "tlock.lock"
        self.addCleanup(lambda: setattr(mon, "LOCK_FILE", self.old_lock))

    def test_one_wrapped_suite(self):
        tlock = proc(10, 1, "python3", "/Users/x/tlock", "pytest")
        runner = proc(11, 10, "pytest", "-q")
        data = mon.sample({10: tlock, 11: runner})
        self.assertEqual(data["suites"], 1)
        self.assertEqual(data["wrapped"], 1)
        self.assertEqual(data["unwrapped"], 0)
        self.assertEqual(data["alerts"], [])
        self.assertEqual(data["lock"], "free")

    def test_unwrapped_runner_alerts(self):
        runner = proc(20, 1, "pytest", "-q")
        data = mon.sample({20: runner})
        self.assertEqual(data["unwrapped"], 1)
        self.assertEqual(data["alerts"][0]["kind"], "unwrapped")

    def test_two_suites_alert(self):
        tlock = proc(10, 1, "python3", "/Users/x/tlock", "pytest")
        a = proc(11, 10, "pytest", "-q")
        b = proc(20, 1, "jest", "--runInBand")
        data = mon.sample({10: tlock, 11: a, 20: b})
        kinds = {a["kind"] for a in data["alerts"]}
        self.assertEqual(data["suites"], 2)
        self.assertIn("concurrent", kinds)
        self.assertIn("unwrapped", kinds)

    def test_workers_do_not_double_count(self):
        tlock = proc(10, 1, "python3", "/Users/x/tlock", "pytest")
        master = proc(11, 10, "pytest", "-q")
        worker = proc(12, 11, "pytest", "-q")
        data = mon.sample({10: tlock, 11: master, 12: worker})
        self.assertEqual(data["suites"], 1)
        self.assertEqual(data["wrapped"], 1)
        self.assertEqual(data["alerts"], [])


if __name__ == "__main__":
    unittest.main(verbosity=2)
