"""Automatic brief analysis: pending selection, lock and worker."""

from __future__ import annotations

import io
import json
import threading
import time
from contextlib import redirect_stderr, redirect_stdout
from unittest import mock

from pase import analysis, cli, db, live, sync, tui
from pase.models import SnapshotData

from helpers import PaseTest


class AutoFixture(PaseTest):
    def add_session(self, conn, key: str, status: str = "awaiting",
                    detached: int = 0, activity: int | None = None,
                    name: str | None = None) -> None:
        kind, session_id = key.split(":", 1)
        now = int(time.time())
        conn.execute(
            "INSERT INTO sessions (key, kind, session_id, name, cwd, project, "
            "tmux_target, tmux_pane, status, confirmed, transcript_kind, "
            "transcript_path, last_activity, last_seen, detached, "
            "analyzed_upto, created_at, updated_at) "
            "VALUES (?, ?, ?, ?, '/tmp/proj', 'proj', 'dev:1.0', '%1', ?, 1, "
            "'jsonl', '/tmp/live.jsonl', ?, ?, ?, 0, ?, ?)",
            (
                key, kind, session_id,
                name if name is not None else session_id,
                status,
                activity if activity is not None else now,
                now, detached, now, now,
            ),
        )
        conn.commit()

    def add_event(self, conn, key: str, event_id: str, text: str = "work",
                  kind: str = "user") -> int:
        cur = conn.execute(
            "INSERT INTO events (session_key, event_id, ts, kind, role, text, "
            "tool, created_at) VALUES (?, ?, ?, ?, ?, ?, NULL, ?)",
            (key, event_id, time.time(), kind, kind, text, int(time.time())),
        )
        conn.commit()
        return int(cur.lastrowid)

    def save_brief(self, conn, key: str, upto: int,
                   next_action: str = "resume") -> None:
        db.save_brief(
            conn, key,
            SnapshotData(
                why_goal="why", next_action=next_action,
                classification="incomplete", source="llm",
                upto_event_id=upto,
            ),
        )


class PendingSelectionTest(AutoFixture):
    def test_no_brief_awaiting_is_pending_and_detached_is_not(self):
        conn = self.connect()
        self.add_session(conn, "claude:awaiting")
        self.add_session(conn, "claude:detached", detached=1)
        pending = live.pending_sessions(conn, self.cfg)
        self.assertEqual([row["key"] for row in pending], ["claude:awaiting"])

    def test_working_without_a_brief_once_then_excluded(self):
        conn = self.connect()
        self.add_session(conn, "claude:busy", status="working")
        self.assertEqual(
            [row["key"] for row in live.pending_sessions(conn, self.cfg)],
            ["claude:busy"],
        )
        # Once analyzed at the current watermark it is no longer pending while
        # the session keeps working.
        latest = self.add_event(conn, "claude:busy", "u1")
        self.save_brief(conn, "claude:busy", latest)
        self.assertEqual(live.pending_sessions(conn, self.cfg), [])

    def test_auto_analyze_working_false_skips_a_working_new_session(self):
        conn = self.connect()
        self.add_session(conn, "claude:busy", status="working")
        self.cfg.live_auto_analyze_working = False
        self.assertEqual(live.pending_sessions(conn, self.cfg), [])
        # It comes back when the session stops.
        conn.execute(
            "UPDATE sessions SET status='awaiting' WHERE key='claude:busy'"
        )
        conn.commit()
        self.assertEqual(
            [row["key"] for row in live.pending_sessions(conn, self.cfg)],
            ["claude:busy"],
        )

    def test_stale_awaiting_is_pending_but_stale_working_is_not(self):
        conn = self.connect()
        self.add_session(conn, "claude:stale")
        self.add_session(conn, "claude:stale-busy", status="working")
        for key in ("claude:stale", "claude:stale-busy"):
            old = self.add_event(conn, key, "u1")
            self.save_brief(conn, key, old)
            self.add_event(conn, key, "a1", text="newer", kind="assistant")
        pending = live.pending_sessions(conn, self.cfg)
        self.assertEqual([row["key"] for row in pending], ["claude:stale"])

    def test_fresh_brief_is_not_pending(self):
        conn = self.connect()
        self.add_session(conn, "claude:fresh")
        latest = self.add_event(conn, "claude:fresh", "u1")
        self.save_brief(conn, "claude:fresh", latest)
        self.assertEqual(live.pending_sessions(conn, self.cfg), [])

    def test_selection_is_newest_first(self):
        conn = self.connect()
        now = int(time.time())
        self.add_session(conn, "claude:old", activity=now - 500)
        self.add_session(conn, "claude:new", activity=now)
        self.assertEqual(
            [row["key"] for row in live.pending_sessions(conn, self.cfg)],
            ["claude:new", "claude:old"],
        )


class LockAndWorkerTest(AutoFixture):
    def setUp(self):
        super().setUp()
        self.cfg.no_llm = False
        self.cfg.llm_backend = "ollama"

    def analyzer(self, calls=None):
        def run(conn, cfg, session):
            if calls is not None:
                calls.append(session["key"])
            return SnapshotData(
                why_goal="auto", next_action="auto next",
                classification="incomplete", source="llm",
            )
        return run

    def test_lock_is_shared_and_skips_without_touching_briefs(self):
        conn = self.connect()
        self.add_session(conn, "claude:locked")
        self.add_event(conn, "claude:locked", "u1")
        calls = []
        with live.BriefLock(self.cfg):
            with self.assertRaises(sync.LockHeld):
                live.analyze_pending(conn, self.cfg, analyzer=self.analyzer(calls))
            worker = live.BriefWorker(self.cfg, analyzer=self.analyzer(calls))
            worker._run()
        self.assertEqual(worker.state, "locked")
        self.assertEqual(calls, [])
        self.assertIsNone(db.get_brief(conn, "claude:locked"))

    def test_lock_is_reclaimed_when_the_pid_is_gone(self):
        lock_path = live.BriefLock(self.cfg).path
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        lock_path.write_text("99999999 1")  # no live process
        with live.BriefLock(self.cfg):
            pass
        self.assertFalse(lock_path.exists())

    def test_analyze_pending_writes_briefs_and_never_items_or_snapshots(self):
        conn = self.connect()
        self.add_session(conn, "claude:one")
        self.add_session(conn, "claude:two")
        self.add_event(conn, "claude:one", "u1")
        self.add_event(conn, "claude:two", "u1")
        calls = []
        report = live.analyze_pending(
            conn, self.cfg, analyzer=self.analyzer(calls)
        )
        self.assertEqual(report["total"], 2)
        self.assertEqual(report["done"], 2)
        self.assertEqual(len(report["written"]), 2)
        self.assertEqual(sorted(calls), ["claude:one", "claude:two"])
        self.assertEqual(
            conn.execute("SELECT COUNT(*) FROM session_briefs").fetchone()[0], 2
        )
        self.assertEqual(
            conn.execute("SELECT COUNT(*) FROM work_items").fetchone()[0], 0
        )
        self.assertEqual(
            conn.execute("SELECT COUNT(*) FROM snapshots").fetchone()[0], 0
        )

    def test_backend_unavailable_stops_the_worker_and_leaves_briefs(self):
        conn = self.connect()
        self.add_session(conn, "claude:one")
        self.add_session(conn, "claude:two")
        self.add_event(conn, "claude:one", "u1")
        self.add_event(conn, "claude:two", "u1")
        calls = []

        def broken(conn, cfg, session):
            calls.append(session["key"])
            raise analysis.LLMUnavailable("endpoint down")

        worker = live.BriefWorker(self.cfg, analyzer=broken)
        worker._run()
        self.assertEqual(worker.state, "error")
        self.assertIn("endpoint down", worker.error)
        self.assertEqual(len(calls), 1)  # no retry loop across the batch
        self.assertIsNone(db.get_brief(conn, "claude:one"))
        self.assertIsNone(db.get_brief(conn, "claude:two"))

    def test_worker_progress_and_stop(self):
        conn = self.connect()
        self.add_session(conn, "claude:one")
        self.add_event(conn, "claude:one", "u1")
        progress = []

        worker = live.BriefWorker(
            self.cfg, analyzer=self.analyzer(),
            progress=lambda done, total, key, written: progress.append(
                (done, total, key, written)
            ),
        )
        worker.start()
        worker.wait(5)
        self.assertFalse(worker.active())
        self.assertEqual(worker.state, "done")
        self.assertEqual(progress, [(1, 1, "claude:one", True)])
        self.assertIn("claude:one", worker.written)
        brief = db.get_brief(conn, "claude:one")
        self.assertIsNotNone(brief)
        self.assertEqual(brief["next_action"], "auto next")

    def test_worker_exposes_each_brief_while_still_running(self):
        conn = self.connect()
        self.add_session(conn, "claude:first", activity=int(time.time()))
        self.add_session(conn, "claude:second", activity=int(time.time()) - 5)
        self.add_event(conn, "claude:first", "u1")
        self.add_event(conn, "claude:second", "u1")
        second = threading.Event()
        release = threading.Event()

        def analyzer(conn, cfg, session):
            if session["key"] == "claude:second":
                second.set()
                release.wait(2)
            return SnapshotData(
                why_goal="auto", next_action="auto next",
                classification="incomplete", source="llm",
            )

        worker = live.BriefWorker(self.cfg, analyzer=analyzer)
        worker.start()
        try:
            self.assertTrue(second.wait(2))
            snap = worker.snapshot()
            self.assertEqual(snap["state"], "running")
            self.assertEqual(snap["written"], 1)
            self.assertEqual(snap["done"], 1)
        finally:
            release.set()
            worker.wait(2)

    def test_worker_stop_is_cooperative(self):
        started = threading.Event()
        release = threading.Event()

        def slow(conn, cfg, session):
            started.set()
            release.wait(2)
            return SnapshotData(
                why_goal="auto", next_action="auto next",
                classification="incomplete", source="llm",
            )

        conn = self.connect()
        self.add_session(conn, "claude:slow")
        self.add_event(conn, "claude:slow", "u1")
        worker = live.BriefWorker(self.cfg, analyzer=slow)
        worker.start()
        self.assertTrue(started.wait(2))
        worker.stop()
        release.set()
        worker.wait(2)
        self.assertFalse(worker.active())
        # Stopping never leaves the daemon thread holding the process open.
        self.assertTrue(worker._stop.is_set())


class PendingCliTest(AutoFixture):
    def setUp(self):
        super().setUp()
        self.cfg.no_llm = False
        self.cfg.llm_backend = "ollama"

    def run_cli(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with mock.patch("pase.cli.load_config", return_value=self.cfg):
            with redirect_stdout(out), redirect_stderr(err):
                code = cli.main([*args, "--no-sync"])
        return code, out.getvalue(), err.getvalue()

    def fake_analyze(self, calls=None):
        def run(conn, cfg, session):
            if calls is not None:
                calls.append(session["key"])
            return SnapshotData(
                why_goal="pending why", next_action="pending next",
                classification="incomplete", source="llm",
            )
        return run

    def test_pending_fills_only_missing_or_stale_briefs(self):
        conn = self.connect()
        self.add_session(conn, "claude:missing")
        self.add_session(conn, "claude:fresh")
        self.add_session(conn, "claude:stale")
        self.add_event(conn, "claude:missing", "u1")
        fresh = self.add_event(conn, "claude:fresh", "u1")
        self.save_brief(conn, "claude:fresh", fresh)
        stale = self.add_event(conn, "claude:stale", "u1")
        self.save_brief(conn, "claude:stale", stale)
        self.add_event(conn, "claude:stale", "a1", kind="assistant")

        calls = []
        with mock.patch("pase.live.analysis.analyze_session",
                        side_effect=self.fake_analyze(calls)):
            code, out, err = self.run_cli("analyze", "--pending", "--json")
        self.assertEqual(code, 0, err)
        payload = json.loads(out)
        self.assertEqual(payload["pending"], 2)
        self.assertEqual(payload["count"], 2)
        self.assertEqual(sorted(calls), ["claude:missing", "claude:stale"])
        self.assertEqual(
            conn.execute("SELECT COUNT(*) FROM session_briefs").fetchone()[0], 3
        )
        self.assertEqual(
            conn.execute("SELECT COUNT(*) FROM work_items").fetchone()[0], 0
        )
        self.assertEqual(
            conn.execute("SELECT COUNT(*) FROM snapshots").fetchone()[0], 0
        )

    def test_pending_skips_silently_while_the_lock_is_held(self):
        conn = self.connect()
        self.add_session(conn, "claude:busy")
        self.add_event(conn, "claude:busy", "u1")
        calls = []
        with live.BriefLock(self.cfg):
            with mock.patch("pase.live.analysis.analyze_session",
                            side_effect=self.fake_analyze(calls)):
                code, out, err = self.run_cli("analyze", "--pending")
        self.assertEqual(code, 0, err)
        self.assertEqual(calls, [])
        self.assertIsNone(db.get_brief(conn, "claude:busy"))

    def test_pending_with_no_work_says_so(self):
        self.connect()
        code, out, err = self.run_cli("analyze", "--pending")
        self.assertEqual(code, 0, err)
        self.assertIn("No pending sessions", out)


class FakeWorker:
    def __init__(self):
        self.state = "running"
        self.total = 2
        self.done = 0
        self.current = "claude:one"
        self.error = ""
        self.written = 1
        self.stopped = False
        self.started = False

    def start(self):
        self.started = True
        return self

    def snapshot(self):
        return {
            "state": self.state, "total": self.total, "done": self.done,
            "current": self.current, "error": self.error,
            "written": self.written,
        }

    def short_status(self):
        if self.state == "running":
            return f"analyzing {self.done}/{self.total} · {self.current}"
        return ""

    def stop(self):
        self.stopped = True


class TuiAutoTest(AutoFixture):
    def test_progress_is_shown_and_a_new_brief_refreshes_the_list(self):
        conn = self.connect()
        app = tui.PaseTui(conn, self.cfg, auto_analyze=False)
        worker = FakeWorker()
        app.worker = worker
        app._worker_snapshot = worker.snapshot()
        app._worker_written = 0
        with mock.patch.object(app.live, "refresh") as refresh:
            worker.done = 1
            self.assertTrue(app._poll_worker())
            refresh.assert_called_once()
            self.assertIn("analyzing 1/2", app.analysis_note())
            self.assertIn("analyzing 1/2", app._header(100))

            worker.state = "done"
            self.assertTrue(app._poll_worker())
        self.assertIsNone(app.worker)
        self.assertIn("analyzed 1/2", app.state.message)

    def test_start_and_stop_use_the_shared_worker(self):
        conn = self.connect()
        self.add_session(conn, "claude:pending")
        self.add_event(conn, "claude:pending", "u1")
        self.cfg.no_llm = False
        app = tui.PaseTui(conn, self.cfg)
        fake = FakeWorker()
        with mock.patch("pase.tui.live.BriefWorker",
                        return_value=fake) as factory:
            self.assertIs(app.start_auto_analysis(), fake)
        factory.assert_called_once()
        app._stop_worker()
        self.assertTrue(fake.stopped)

    def test_no_llm_or_disabled_config_does_not_start_a_worker(self):
        conn = self.connect()
        self.add_session(conn, "claude:pending")
        self.add_event(conn, "claude:pending", "u1")
        self.cfg.no_llm = True
        app = tui.PaseTui(conn, self.cfg)
        with mock.patch("pase.tui.live.BriefWorker") as factory:
            self.assertIsNone(app.start_auto_analysis())
        factory.assert_not_called()

        self.cfg.no_llm = False
        app = tui.PaseTui(conn, self.cfg, auto_analyze=False)
        with mock.patch("pase.tui.live.BriefWorker") as factory:
            self.assertIsNone(app.start_auto_analysis())
        factory.assert_not_called()
