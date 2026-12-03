"""The live expanded list: `pase`, `pase returns`, `show`, briefs and the TUI."""

from __future__ import annotations

import io
import json
import time
import unittest
from contextlib import redirect_stderr, redirect_stdout
from unittest import mock

from pase import checkpoint, cli, db, inbox, live, sessions_ls, tui
from pase.models import DiscoveredSession, SnapshotData

from helpers import FakeResponse, PaseTest

VALID = json.dumps({
    "why_goal": "Fix the login bug",
    "done": "Added a regression test",
    "decisions": "Kept the session format",
    "remaining": "Run the full suite",
    "next_action": "Run pytest tests/test_auth.py",
    "classification": "awaiting_validation",
    "unclear": False,
})


class LiveFixture(PaseTest):
    def add_session(self, conn, key: str, status: str = "awaiting",
                    name: str | None = None, cwd: str | None = None,
                    activity: int | None = None, detached: int = 0,
                    item: str | None = None,
                    transcript: str = "/tmp/live.jsonl") -> None:
        kind, session_id = key.split(":", 1)
        now = int(time.time())
        conn.execute(
            "INSERT INTO sessions (key, kind, session_id, work_item_id, name, "
            "cwd, project, tmux_target, tmux_pane, status, confirmed, "
            "transcript_kind, transcript_path, last_activity, last_seen, "
            "detached, analyzed_upto, created_at, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, 'dev:1.0', '%1', ?, 1, 'jsonl', "
            "?, ?, ?, ?, 0, ?, ?)",
            (
                key, kind, session_id, item,
                name if name is not None else key.split(":")[1],
                cwd or str(self.tmp / "proj"),
                (cwd or str(self.tmp / "proj")).rstrip("/").rsplit("/", 1)[-1],
                status,
                transcript,
                activity if activity is not None else now,
                now,
                detached,
                now,
                now,
            ),
        )
        conn.commit()

    def add_event(self, conn, key: str, event_id: str, kind: str,
                  text: str, ts: int | None = None) -> int:
        cur = conn.execute(
            "INSERT INTO events (session_key, event_id, ts, kind, role, text, "
            "tool, created_at) VALUES (?, ?, ?, ?, ?, ?, NULL, ?)",
            (key, event_id, ts if ts is not None else time.time(), kind,
             kind, text, int(time.time())),
        )
        conn.commit()
        return int(cur.lastrowid)

    def discovered(self, key: str, status: str = "awaiting",
                   name: str | None = None, cwd: str | None = None,
                   activity: float | None = None) -> DiscoveredSession:
        kind, session_id = key.split(":", 1)
        return DiscoveredSession(
            kind=kind,
            session_id=session_id,
            status=status,
            name=name if name is not None else key.split(":")[1],
            cwd=cwd or str(self.tmp / "proj"),
            last_activity=activity,
            tmux_target="dev:1.0",
            tmux_pane="%1",
            transcript_kind="jsonl",
            transcript_path="/tmp/live.jsonl",
        )


class LiveViewTest(LiveFixture):
    def test_order_status_name_age_and_expansion_follow_sessions_ls(self):
        conn = self.connect()
        now = int(time.time())
        self.add_session(conn, "claude:one", status="awaiting", name="Login",
                         activity=now - 30)
        self.add_session(conn, "claude:two", status="working", name="Docs",
                         activity=now - 120)
        self.add_session(conn, "claude:three", status="question", name="API",
                         activity=now - 7200)
        self.add_event(conn, "claude:one", "u1", "user",
                       "Fix the login bug and add a test", now - 50)
        self.add_event(conn, "claude:one", "a1", "assistant",
                       "Found it: the check is inverted.", now - 20)
        self.add_event(conn, "claude:one", "t1", "tool",
                       "Bash: pytest -q", now - 10)

        discovered = [
            self.discovered("claude:three", "question", "API", activity=now - 7200),
            self.discovered("claude:one", "awaiting", "Login", activity=now - 30),
            self.discovered("claude:two", "working", "Docs", activity=now - 120),
        ]
        with mock.patch("pase.sessions_ls.discover", return_value=discovered):
            views = live.build(conn, self.cfg, now=now)

        self.assertEqual(views["source"], "sessions-ls")
        self.assertEqual(
            [v["key"] for v in views["sessions"]],
            ["claude:three", "claude:one", "claude:two"],
        )
        three, one, two = views["sessions"]
        self.assertEqual(three["status"], "question")
        self.assertEqual(two["status"], "working")
        self.assertEqual(one["title"], "Login")
        self.assertEqual(one["age"], "30s")
        self.assertEqual(two["age"], "2m")
        self.assertEqual(three["age"], "2h")
        self.assertEqual(one["why"], "Fix the login bug and add a test")
        self.assertEqual(one["last"]["label"], "assistant")
        self.assertIn("check is inverted", one["last"]["text"])
        self.assertEqual(one["last"]["age"], "20s")
        self.assertEqual(one["next_action"], "")
        self.assertEqual(one["next_source"], None)
        self.assertEqual(one["badges"], ["[unanalyzed]"])
        self.assertEqual(two["why"], "")
        self.assertEqual(two["last"]["label"], "")

        text = live.render(views)
        self.assertIn("claude", text)
        self.assertIn("Login", text)
        self.assertIn("why: Fix the login bug", text)
        self.assertIn("last: assistant:", text)
        self.assertIn("next: -  [unanalyzed]", text)

    def test_working_session_shows_the_latest_tool_action(self):
        conn = self.connect()
        now = int(time.time())
        self.add_session(conn, "claude:busy", status="working", name="Audit",
                         activity=now - 5)
        self.add_event(conn, "claude:busy", "u1", "user",
                       "audit this repo", now - 60)
        self.add_event(conn, "claude:busy", "a1", "assistant",
                       "Starting the audit.", now - 30)
        self.add_event(conn, "claude:busy", "t1", "tool",
                       "Bash: rg secret", now - 5)
        discovered = [
            self.discovered("claude:busy", "working", "Audit",
                            activity=now - 5)
        ]
        with mock.patch("pase.sessions_ls.discover", return_value=discovered):
            views = live.build(conn, self.cfg, now=now)
        view = views["sessions"][0]
        self.assertEqual(view["last"]["label"], "tool")
        self.assertIn("rg secret", view["last"]["text"])

    def test_checkpoint_owns_next_and_the_live_and_return_views(self):
        conn = self.connect()
        project = self.tmp / "proj"
        project.mkdir()
        self.add_session(conn, "claude:cp", cwd=str(project))
        item = checkpoint.record(
            conn, self.cfg, "finish sw.ar and curl https://sw.ar/",
            why="ship the landing pages", session_ref="claude:cp",
            project_path=str(project),
        )["id"]

        with mock.patch("pase.sessions_ls.discover", return_value=[
            self.discovered("claude:cp", cwd=str(project)),
        ]):
            view = live.build(conn, self.cfg)["sessions"][0]

        self.assertEqual(
            view["next_action"], "finish sw.ar and curl https://sw.ar/"
        )
        self.assertEqual(view["next_source"], "checkpoint")
        self.assertIn("[checkpoint]", view["badges"])
        self.assertIn("[unanalyzed]", view["badges"])
        self.assertEqual(view["why"], "ship the landing pages")

        # The checkpoint return list is unrelated and still shows the item.
        returns = inbox.list_views(conn, self.cfg)
        self.assertEqual([v["item"]["id"] for v in returns], [item])
        text = inbox.render_inbox(conn, self.cfg)
        self.assertIn("finish sw.ar", text)

    def test_brief_supplies_next_then_turns_stale_on_a_newer_event(self):
        conn = self.connect()
        now = int(time.time())
        self.add_session(conn, "claude:brief", activity=now)
        latest = self.add_event(conn, "claude:brief", "u1", "user",
                                "Add the cache", now - 30)
        db.save_brief(
            conn, "claude:brief",
            SnapshotData(
                why_goal="Add the cache", next_action="write the cache test",
                classification="incomplete", source="llm",
                upto_event_id=latest,
            ),
            now_ts=now,
        )
        discovered = [self.discovered("claude:brief", activity=now)]
        with mock.patch("pase.sessions_ls.discover", return_value=discovered):
            view = live.build(conn, self.cfg, now=now)["sessions"][0]
        self.assertEqual(view["next_action"], "write the cache test")
        self.assertEqual(view["next_source"], "brief")
        self.assertEqual(view["badges"], ["[analyzed]"])
        self.assertFalse(view["stale"])

        self.add_event(conn, "claude:brief", "a1", "assistant",
                       "Cache written.", now)
        with mock.patch("pase.sessions_ls.discover", return_value=discovered):
            stale = live.build(conn, self.cfg, now=now)["sessions"][0]
        self.assertTrue(stale["stale"])
        self.assertEqual(stale["badges"], ["[stale]"])

    def test_discovery_failure_falls_back_to_non_detached_db_sessions(self):
        conn = self.connect()
        now = int(time.time())
        self.add_session(conn, "claude:live1", activity=now, name="live one")
        self.add_session(conn, "claude:live2", activity=now - 60,
                         name="live two")
        self.add_session(conn, "claude:gone", activity=now - 10, detached=1)
        with mock.patch(
            "pase.sessions_ls.discover",
            side_effect=sessions_ls.DiscoveryError("sessions-ls exploded"),
        ):
            views = live.build(conn, self.cfg, now=now)
        self.assertEqual(views["source"], "db")
        self.assertEqual(
            [v["key"] for v in views["sessions"]],
            ["claude:live1", "claude:live2"],
        )
        self.assertIn("no live session", live.render(
            {"sessions": []}
        ).lower())

    def test_git_marker_uses_the_cwd(self):
        conn = self.connect()
        self.add_session(conn, "claude:git", cwd=str(self.tmp))
        info = {
            "available": True, "branch": "main", "dirty": True,
            "status_short": " M app.py", "ahead": 0, "behind": 0,
            "reason": "",
        }
        with mock.patch("pase.sessions_ls.discover", return_value=[
            self.discovered("claude:git", cwd=str(self.tmp)),
        ]), mock.patch("pase.live.gitinfo.collect", return_value=info):
            views = live.build(conn, self.cfg)
        text = live.render(views)
        self.assertIn("git: main 1 changed", text)
        self.assertTrue(views["sessions"][0]["git"]["dirty"])


class LiveCliTest(LiveFixture):
    def run_cli(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with mock.patch("pase.cli.load_config", return_value=self.cfg):
            with redirect_stdout(out), redirect_stderr(err):
                code = cli.main([*args, "--no-sync"])
        return code, out.getvalue(), err.getvalue()

    def test_pase_default_and_json_are_the_live_list(self):
        conn = self.connect()
        now = int(time.time())
        self.add_session(conn, "claude:one", name="Login", activity=now - 40)
        self.add_event(conn, "claude:one", "u1", "user", "Fix the login bug",
                       now - 30)
        discovered = [self.discovered("claude:one", "awaiting", "Login",
                                      activity=now - 40)]
        with mock.patch("pase.sessions_ls.discover", return_value=discovered):
            code, out, err = self.run_cli()
            self.assertEqual(code, 0, err)
            self.assertIn("why: Fix the login bug", out)
            self.assertIn("Login", out)
            self.assertIn("[unanalyzed]", out)

            code, out, err = self.run_cli("--json")
            self.assertEqual(code, 0, err)
            payload = json.loads(out)
        self.assertEqual(payload["source"], "sessions-ls")
        self.assertEqual(payload["count"], 1)
        session = payload["sessions"][0]
        self.assertEqual(session["key"], "claude:one")
        self.assertEqual(session["why"], "Fix the login bug")
        self.assertEqual(session["last"]["label"], "")
        self.assertEqual(session["next_action"], "")
        self.assertNotIn("item", session)
        self.assertEqual(
            conn.execute("SELECT COUNT(*) FROM work_items").fetchone()[0], 0
        )

    def test_returns_keeps_the_checkpoint_view_and_all(self):
        conn = self.connect()
        project = self.tmp / "returns"
        project.mkdir()
        visible = checkpoint.record(
            conn, self.cfg, "visible next", why="visible why",
            project_path=str(project),
        )["id"]
        legacy = db.create_work_item(conn, why_goal="hidden legacy")
        now = int(time.time())
        conn.execute(
            "INSERT INTO sessions (key, kind, session_id, work_item_id, name, "
            "cwd, project, status, confirmed, last_activity, last_seen, "
            "detached, analyzed_upto, created_at, updated_at) "
            "VALUES ('claude:hid', 'claude', 'hid', ?, 'test', '/tmp/hid', "
            "'hid', 'awaiting', 1, ?, ?, 0, 0, ?, ?)",
            (legacy, now, now, now, now),
        )
        from pase import analysis
        analysis.insert_snapshot(
            conn, legacy, "claude:hid",
            SnapshotData(why_goal="hidden legacy", next_action="legacy next",
                         classification="incomplete", source="deterministic"),
        )
        conn.commit()

        with mock.patch("pase.sessions_ls.discover", return_value=[]):
            code, out, _ = self.run_cli("returns")
            self.assertEqual(code, 0)
            self.assertIn("visible why", out)
            self.assertNotIn("hidden legacy", out)

            code, out, _ = self.run_cli("returns", "--json")
            payload = json.loads(out)
            self.assertEqual(payload["count"], 1)
            self.assertEqual(payload["items"][0]["id"], visible)

            code, out, _ = self.run_cli("returns", "--all", "--json")
            payload = json.loads(out)
        self.assertEqual(payload["count"], 2)
        self.assertTrue(any(item["legacy"] for item in payload["items"]))

        # Compatibility door: `pase --all` still means the old return view.
        with mock.patch("pase.sessions_ls.discover", return_value=[]):
            code, out, _ = self.run_cli("--all")
        self.assertEqual(code, 0)
        self.assertIn("hidden legacy", out)
        self.assertIn("[legacy]", out)

    def test_show_session_prints_the_full_expansion(self):
        conn = self.connect()
        now = int(time.time())
        self.add_session(conn, "claude:show", name="Show me",
                         activity=now - 20)
        self.add_event(conn, "claude:show", "u1", "user",
                       "Explain the expansion", now - 19)
        self.add_event(conn, "claude:show", "a1", "assistant",
                       "Here is the expansion.", now - 18)
        self.add_event(conn, "claude:show", "t1", "tool",
                       "Read: pase/live.py", now - 17)
        code, out, err = self.run_cli("show", "claude:show")
        self.assertEqual(code, 0, err)
        for expected in ("claude:show", "Why", "Explain the expansion",
                         "Last events", "you:", "assistant:",
                         "tool:", "Git", "key:", "transcript:"):
            self.assertIn(expected, out)

    def test_show_work_item_keeps_the_existing_behavior(self):
        conn = self.connect()
        project = self.tmp / "item"
        project.mkdir()
        item = checkpoint.record(
            conn, self.cfg, "next step", why="item why",
            project_path=str(project),
        )["id"]
        code, out, err = self.run_cli("show", item)
        self.assertEqual(code, 0, err)
        self.assertIn("Why & Goal", out)
        self.assertIn("item why", out)
        self.assertIn(f"pase resume {item}", out)


class SchemaBriefTest(LiveFixture):
    def test_v2_database_gains_session_briefs_in_place(self):
        import sqlite3

        path = self.tmp / "v2.db"
        conn = sqlite3.connect(path)
        conn.execute("CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT)")
        conn.execute("INSERT INTO meta VALUES ('schema_version', '2')")
        conn.commit()
        conn.close()

        opened = db.open_db(path)
        try:
            version = opened.execute(
                "SELECT value FROM meta WHERE key='schema_version'"
            ).fetchone()["value"]
            self.assertEqual(int(version), db.SCHEMA_VERSION)
            table = opened.execute(
                "SELECT name FROM sqlite_master WHERE type='table' "
                "AND name='session_briefs'"
            ).fetchone()
            self.assertIsNotNone(table)
        finally:
            opened.close()


class AnalyzeBriefTest(LiveFixture):
    def setUp(self):
        super().setUp()
        self.cfg.no_llm = False
        self.cfg.llm_backend = "ollama"
        self.cfg.llm_base_url = "http://127.0.0.1:9/v1"
        self.cfg.llm_model = "test-model"
        self.cfg.llm_api_key = "ollama"
        self.cfg.llm_timeout = 2

    def run_analyze(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with mock.patch("pase.cli.load_config", return_value=self.cfg):
            with redirect_stdout(out), redirect_stderr(err):
                code = cli.main(["analyze", *args, "--no-sync"])
        return code, out.getvalue(), err.getvalue()

    def test_session_writes_a_brief_no_item_and_the_live_view_shows_it(self):
        conn = self.connect()
        now = int(time.time())
        self.add_session(conn, "claude:analyze", activity=now - 30)
        self.add_event(conn, "claude:analyze", "u1", "user",
                       "Fix the login bug", now - 20)
        with mock.patch("urllib.request.urlopen",
                        return_value=FakeResponse(VALID)):
            code, out, err = self.run_analyze(
                "--session", "claude:analyze", "--json"
            )
        self.assertEqual(code, 0, err)
        payload = json.loads(out)["sessions"][0]
        self.assertTrue(payload["cached"])
        self.assertIsNone(payload["saved_item"])
        self.assertEqual(payload["next_action"], "Run pytest tests/test_auth.py")

        self.assertEqual(
            conn.execute("SELECT COUNT(*) FROM work_items").fetchone()[0], 0
        )
        self.assertEqual(
            conn.execute("SELECT COUNT(*) FROM snapshots").fetchone()[0], 0
        )
        brief = conn.execute(
            "SELECT * FROM session_briefs WHERE session_key='claude:analyze'"
        ).fetchone()
        self.assertIsNotNone(brief)
        self.assertEqual(brief["next_action"], "Run pytest tests/test_auth.py")

        discovered = [self.discovered("claude:analyze", activity=now - 30)]
        with mock.patch("pase.sessions_ls.discover", return_value=discovered):
            view = live.build(conn, self.cfg, now=now)["sessions"][0]
        self.assertEqual(view["next_action"], "Run pytest tests/test_auth.py")
        self.assertEqual(view["badges"], ["[analyzed]"])
        self.assertFalse(view["stale"])

        self.add_event(conn, "claude:analyze", "a2", "assistant",
                       "New work after the brief.", now)
        with mock.patch("pase.sessions_ls.discover", return_value=discovered):
            stale = live.build(conn, self.cfg, now=now)["sessions"][0]
        self.assertTrue(stale["stale"])
        self.assertEqual(stale["badges"], ["[stale]"])


class LiveTuiTest(LiveFixture):
    def seed(self):
        conn = self.connect()
        now = int(time.time())
        self.add_session(conn, "claude:tui", name="TUI live", activity=now - 30)
        self.add_event(conn, "claude:tui", "u1", "user",
                       "Show the live expansion", now - 20)
        self.add_event(conn, "claude:tui", "a1", "assistant",
                       "Expansion ready.", now - 10)
        discovered = [self.discovered("claude:tui", "awaiting", "TUI live",
                                      activity=now - 30)]
        return conn, discovered

    def test_default_tab_is_live_with_preview_and_tab_toggles(self):
        conn, discovered = self.seed()
        app = tui.PaseTui(conn, self.cfg)
        app.terminal = mock.Mock()
        with mock.patch("pase.sessions_ls.discover", return_value=discovered):
            app.refresh_all()
            self.assertEqual(app.tab, "live")
            self.assertEqual(
                [v["key"] for v in app.live.views], ["claude:tui"]
            )
            preview = "\n".join(app.live.preview(
                app.live.selected_view(), 100, False, 14
            ))
            for expected in ("claude:tui", "why", "Show the live expansion",
                             "last", "Expansion ready", "next", "git",
                             "key", "transcript", "events"):
                self.assertIn(expected, preview)

            app.handle("tab")
            self.assertEqual(app.tab, "returns")
            app.handle("v")
            self.assertEqual(app.tab, "live")

    def test_r_analyzes_the_selected_live_session_and_refreshes(self):
        conn, discovered = self.seed()
        app = tui.PaseTui(conn, self.cfg)
        app.terminal = mock.Mock()
        latest = db.latest_event_id(conn, "claude:tui")
        snapshot = SnapshotData(
            why_goal="From the TUI", next_action="run the TUI test",
            classification="awaiting_validation", source="llm",
            upto_event_id=latest,
        )
        with mock.patch("pase.sessions_ls.discover", return_value=discovered):
            app.refresh_all()
            with mock.patch("pase.tui.analysis.preflight"), \
                    mock.patch("pase.tui.analysis.analyze_session",
                               return_value=snapshot) as analyze, \
                    mock.patch.object(app, "draw"):
                app.handle("r")
        analyze.assert_called_once()
        brief = conn.execute(
            "SELECT * FROM session_briefs WHERE session_key='claude:tui'"
        ).fetchone()
        self.assertIsNotNone(brief)
        self.assertEqual(brief["next_action"], "run the TUI test")
        self.assertEqual(app.live.selected_view()["next_action"],
                         "run the TUI test")
        self.assertIn("analyzed claude:tui", app.state.message)

    def test_live_draw_is_width_safe_and_plain_without_color(self):
        conn, discovered = self.seed()
        app = tui.PaseTui(conn, self.cfg)
        app.terminal = mock.Mock()
        app.color = False
        with mock.patch("pase.sessions_ls.discover", return_value=discovered):
            app.refresh_all()
            with mock.patch("pase.tui.terminal_size", return_value=(100, 24)):
                app.draw()
        text = app.terminal.write.call_args.args[0]
        self.assertIn("live", text)
        self.assertIn("TUI live", text)
        self.assertIn("Show the live expansion", text)
        self.assertNotIn("\x1b[7m", text)
        rows = [
            tui.render_live_row(view, 100, color=False)
            for view in app.live.views
        ]
        for row in rows:
            self.assertNotIn("\x1b", row)
            self.assertLessEqual(tui.cell_width(row), 99)

    def test_no_color_and_narrow_live_row_drops_columns(self):
        view = self.discovered("claude:narrow", "awaiting", "Narrow title")
        row = tui.render_live_row({
            "key": "claude:narrow", "kind": "claude", "status": "awaiting",
            "project": "proj", "title": "Narrow title", "name": "Narrow title",
            "age": "2m", "badges": ["[unanalyzed]"],
            "item": {"id": "claude:narrow"},
        }, 50)
        self.assertIn("Narrow title", row)
        self.assertNotIn("[unanalyzed]", row)
        self.assertLessEqual(tui.cell_width(row), 49)

        view = {
            "key": "claude:wide", "kind": "claude", "status": "awaiting",
            "project": "proj", "title": "Wide title", "name": "Wide title",
            "age": "2m", "badges": ["[unanalyzed]"],
            "item": {"id": "claude:wide"},
        }
        coloured = tui.render_live_row(view, 100, selected=True, color=True)
        self.assertIn(tui.REVERSE, coloured)
        self.assertLessEqual(tui.cell_width(tui.strip_ansi(coloured)), 99)
        with mock.patch.dict("os.environ", {"NO_COLOR": "1"}, clear=False):
            self.assertFalse(tui.color_enabled(self.cfg))


class DetailColourTest(unittest.TestCase):
    def test_live_detail_colours_and_plain_mode(self):
        text = (
            "opencode:ses_x  opencode  awaiting  2h  bialet  [analyzed]\n"
            "  Full security audit\n"
            "\n"
            "Why\n"
            "  @security-audit full\n"
            "\n"
            "Last events\n"
            "  08:39 tool: shell: sleep 120\n"
            "  08:43 assistant: Full audit complete.\n"
            "\n"
            "Brief  [stale]\n"
            "  why: @security-audit full\n"
            "  done: four waves\n"
        )
        self.assertEqual(live.colour_session_document(text, False), text)
        coloured = live.colour_session_document(text, True)
        self.assertIn("\x1b[", coloured)
        self.assertIn(live.KIND_COLORS["opencode"], coloured)
        self.assertIn(live.STATUS_COLORS["awaiting"], coloured)
        self.assertIn(live.EVENT_COLORS["tool"], coloured)
        self.assertIn(live.EVENT_COLORS["assistant"], coloured)
        self.assertIn("Full security audit", coloured)
        self.assertIn("Why", coloured)
