"""`pase analyze`: selection, reporting, saving and failure isolation."""

import io
import json
import os
import time
import urllib.error
from contextlib import redirect_stderr, redirect_stdout
from unittest import mock

from pase import analysis, cli, db, inbox
from pase.models import SnapshotData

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


class AnalyzeCommandTest(PaseTest):
    def setUp(self):
        super().setUp()
        self.cfg.no_llm = False
        self.cfg.llm_backend = "ollama"
        self.cfg.llm_base_url = "http://127.0.0.1:9/v1"
        self.cfg.llm_model = "test-model"
        self.cfg.llm_api_key = "ollama"
        self.cfg.llm_timeout = 2

    def synced(self, *specs):
        sessions = [
            self.claude_session(sid=sid, status=status)
            for sid, status in specs
        ]
        self.run_sync(sessions, analyze=False)
        return sessions

    def run_analyze(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with mock.patch("pase.cli.load_config", return_value=self.cfg):
            with redirect_stdout(out), redirect_stderr(err):
                code = cli.main(["analyze", *args, "--no-sync"])
        return code, out.getvalue(), err.getvalue()

    def test_no_open_sessions_never_calls_the_model(self):
        with mock.patch("urllib.request.urlopen") as urlopen:
            code, out, _err = self.run_analyze()
        self.assertEqual(code, 0)
        self.assertIn("No open sessions to analyze", out)
        urlopen.assert_not_called()

    def test_default_selection_is_attention_statuses_only(self):
        self.synced(("wait", "awaiting"), ("busy", "working"))
        with mock.patch("urllib.request.urlopen",
                        return_value=FakeResponse(VALID)) as urlopen:
            code, out, _err = self.run_analyze()
        self.assertEqual(code, 0)
        self.assertEqual(urlopen.call_count, 1)
        self.assertIn("claude:wait", out)
        self.assertNotIn("claude:busy", out)

    def test_all_includes_working_sessions(self):
        self.synced(("wait", "awaiting"), ("busy", "working"))
        with mock.patch("urllib.request.urlopen",
                        return_value=FakeResponse(VALID)) as urlopen:
            code, out, _err = self.run_analyze("--all")
        self.assertEqual(code, 0)
        self.assertEqual(urlopen.call_count, 2)
        self.assertIn("claude:wait", out)
        self.assertIn("claude:busy", out)

    def test_session_selects_one_by_key_or_bare_id(self):
        self.synced(("one", "awaiting"), ("two", "awaiting"))
        for ref in ("claude:two", "two"):
            with mock.patch("urllib.request.urlopen",
                            return_value=FakeResponse(VALID)) as urlopen:
                code, out, _err = self.run_analyze("--session", ref)
            self.assertEqual(code, 0)
            self.assertEqual(urlopen.call_count, 1)
            self.assertIn("claude:two", out)
            self.assertNotIn("claude:one", out)

    def test_unknown_session_is_an_error(self):
        self.synced(("one", "awaiting"))
        with mock.patch("urllib.request.urlopen") as urlopen:
            code, _out, err = self.run_analyze("--session", "nope")
        self.assertEqual(code, 1)
        self.assertIn("no such session", err)
        urlopen.assert_not_called()

    def test_missing_deepseek_key_fails_once_before_any_model_call(self):
        self.synced(("one", "awaiting"), ("two", "awaiting"))
        self.cfg.llm_backend = "deepseek"
        self.cfg.llm_base_url = "https://api.deepseek.com"
        self.cfg.llm_model = "deepseek-flash"
        self.cfg.llm_api_key = ""
        self.cfg.llm_api_key_env = "DEEPSEEK_API_KEY"
        with mock.patch.dict(os.environ, {"DEEPSEEK_API_KEY": ""},
                             clear=False), \
                mock.patch("pase.analysis._chat") as chat:
            code, _out, err = self.run_analyze()
        self.assertEqual(code, 1)
        self.assertEqual(err.count("DEEPSEEK_API_KEY is not set"), 1, err)
        chat.assert_not_called()

    def test_missing_opencode_binary_fails_once(self):
        self.synced(("one", "awaiting"), ("two", "awaiting"))
        self.cfg.llm_backend = "opencode"
        self.cfg.opencode_bin = "/nonexistent/opencode"
        with mock.patch("pase.analysis._chat") as chat:
            code, _out, err = self.run_analyze()
        self.assertEqual(code, 1)
        self.assertEqual(err.count("opencode CLI not found"), 1, err)
        chat.assert_not_called()

    def test_json_report_has_the_snapshot_fields(self):
        self.synced(("wait", "awaiting"))
        with mock.patch("urllib.request.urlopen",
                        return_value=FakeResponse(VALID)):
            code, out, _err = self.run_analyze("--json")
        self.assertEqual(code, 0)
        report = json.loads(out)
        self.assertEqual(report["count"], 1)
        self.assertEqual(report["failed"], 0)
        self.assertEqual(report["backend"], "ollama")
        item = report["sessions"][0]
        for field in ("key", "project", "status", "why", "done", "decisions",
                      "remaining", "next_action", "classification",
                      "saved_item"):
            self.assertIn(field, item)
        self.assertEqual(item["key"], "claude:wait")
        self.assertIn("Fix the login bug", item["why"])
        self.assertEqual(item["next_action"], "Run pytest tests/test_auth.py")
        self.assertIsNone(item["saved_item"])

    def test_analysis_caches_a_brief_and_creates_no_work_items(self):
        self.synced(("wait", "awaiting"))
        with mock.patch("urllib.request.urlopen",
                        return_value=FakeResponse(VALID)):
            code, out, _err = self.run_analyze("--save", "--json")
            self.assertEqual(code, 0)
            payload = json.loads(out)["sessions"][0]
            self.assertTrue(payload["cached"])
            self.assertIsNone(payload["saved_item"])

            code, out, _err = self.run_analyze("--save", "--json")
            self.assertEqual(code, 0)

        conn = self.connect()
        self.assertEqual(
            conn.execute("SELECT COUNT(*) FROM work_items").fetchone()[0], 0
        )
        self.assertEqual(
            conn.execute("SELECT COUNT(*) FROM snapshots").fetchone()[0], 0
        )
        briefs = conn.execute(
            "SELECT * FROM session_briefs WHERE session_key='claude:wait'"
        ).fetchall()
        self.assertEqual(len(briefs), 1)
        self.assertEqual(briefs[0]["source"], "llm")
        self.assertEqual(briefs[0]["next_action"], "Run pytest tests/test_auth.py")
        self.assertGreater(briefs[0]["upto_event_id"], 0)

    def test_analysis_caches_a_brief_without_overwriting_a_checkpoint(self):
        ds = self.synced(("cp", "awaiting"))[0]
        conn = self.connect()
        now = int(time.time())
        item = db.create_work_item(
            conn, why_goal="user checkpoint", now_ts=now,
            origin="checkpoint", cwd=ds.cwd, project="proj",
            checkpoint_at=now,
        )
        conn.execute(
            "UPDATE sessions SET work_item_id=? WHERE key=?", (item, ds.key)
        )
        conn.commit()
        analysis.insert_snapshot(
            conn, item, ds.key,
            SnapshotData(
                why_goal="user checkpoint", done="", decisions="",
                remaining="keep going", next_action="keep the checkpoint",
                classification="incomplete", source="user",
            ),
        )

        with mock.patch("urllib.request.urlopen",
                        return_value=FakeResponse(VALID)):
            code, out, _err = self.run_analyze("--save", "--json")
        self.assertEqual(code, 0)
        payload = json.loads(out)["sessions"][0]
        self.assertTrue(payload["cached"])
        self.assertIsNone(payload["saved_item"])

        rows = conn.execute(
            "SELECT * FROM snapshots WHERE work_item_id=?", (item,)
        ).fetchall()
        self.assertEqual(len(rows), 1)
        self.assertEqual(rows[0]["source"], "user")
        self.assertEqual(rows[0]["why_goal"], "user checkpoint")
        self.assertEqual(rows[0]["next_action"], "keep the checkpoint")
        brief = conn.execute(
            "SELECT * FROM session_briefs WHERE session_key=?", (ds.key,)
        ).fetchone()
        self.assertIsNotNone(brief)

        # The live view prefers the checkpoint's next action over the brief.
        from pase import live
        from pase.models import DiscoveredSession
        discovered = DiscoveredSession(
            kind="claude", session_id="cp", status="awaiting",
            name="cp", cwd=ds.cwd, last_activity=ds.last_activity,
            transcript_kind="jsonl", transcript_path=ds.transcript_path,
        )
        with mock.patch("pase.sessions_ls.discover",
                        return_value=[discovered]):
            view = live.build(conn, self.cfg)["sessions"][0]
        self.assertEqual(view["next_action"], "keep the checkpoint")
        self.assertIn("[checkpoint]", view["badges"])

    def test_analysis_leaves_a_legacy_session_item_alone(self):
        ds = self.synced(("legacy", "awaiting"))[0]
        conn = self.connect()
        legacy = db.create_work_item(conn, now_ts=int(time.time()))
        conn.execute(
            "UPDATE sessions SET work_item_id=? WHERE key=?", (legacy, ds.key)
        )
        conn.commit()

        with mock.patch("urllib.request.urlopen",
                        return_value=FakeResponse(VALID)):
            code, out, _err = self.run_analyze("--save", "--json")
        self.assertEqual(code, 0)
        self.assertIsNone(json.loads(out)["sessions"][0]["saved_item"])
        self.assertEqual(
            conn.execute(
                "SELECT COUNT(*) FROM snapshots WHERE work_item_id=?",
                (legacy,),
            ).fetchone()[0],
            0,
        )
        self.assertEqual(
            conn.execute(
                "SELECT COUNT(*) FROM session_briefs WHERE session_key=?",
                (ds.key,),
            ).fetchone()[0],
            1,
        )

    def test_failure_is_isolated_to_one_session(self):
        self.synced(("one", "awaiting"), ("two", "awaiting"))
        with mock.patch("urllib.request.urlopen", side_effect=[
            urllib.error.URLError("connection refused"),
            FakeResponse(VALID),
        ]):
            code, out, err = self.run_analyze()
        self.assertEqual(code, 0)
        self.assertIn("claude:one", err)
        self.assertIn("claude:two", out)
        self.assertIn("Fix the login bug", out)

    def test_all_sessions_failing_exits_one(self):
        self.synced(("one", "awaiting"), ("two", "awaiting"))
        with mock.patch("urllib.request.urlopen",
                        side_effect=urllib.error.URLError("down")):
            code, out, _err = self.run_analyze()
        self.assertEqual(code, 1)
        self.assertEqual(out.count("error:"), 2)

    def test_backend_and_model_flags_override_the_config(self):
        self.synced(("wait", "awaiting"))
        captured = {}

        def fake_urlopen(request, timeout=None):
            captured["url"] = request.full_url
            captured["body"] = json.loads(request.data.decode("utf-8"))
            captured["auth"] = request.headers.get("Authorization")
            return FakeResponse(VALID)

        with mock.patch.dict(os.environ, {"DEEPSEEK_API_KEY": "sk-test"}):
            with mock.patch("urllib.request.urlopen",
                            side_effect=fake_urlopen):
                code, _out, _err = self.run_analyze(
                    "--backend", "deepseek", "--model", "deepseek-v4-pro"
                )
        self.assertEqual(code, 0)
        self.assertEqual(captured["url"],
                         "https://api.deepseek.com/chat/completions")
        self.assertEqual(captured["body"]["model"], "deepseek-v4-pro")
        self.assertEqual(captured["auth"], "Bearer sk-test")

    def test_disabled_llm_fails_clearly_without_a_request(self):
        self.synced(("wait", "awaiting"))
        self.cfg.no_llm = True
        with mock.patch("urllib.request.urlopen") as urlopen:
            code, _out, err = self.run_analyze()
        self.assertEqual(code, 1)
        self.assertIn("LLM is disabled", err)
        urlopen.assert_not_called()

    def test_sessions_without_a_session_id_are_skipped_with_a_warning(self):
        self.synced(("good", "awaiting"))
        conn = self.connect()
        now = int(time.time())
        conn.execute(
            "INSERT INTO sessions (key, kind, session_id, name, cwd, project, "
            "status, confirmed, detached, analyzed_upto, created_at, "
            "updated_at) VALUES ('claude:blank', 'claude', '', 'blank', "
            "'/tmp/proj', 'proj', 'awaiting', 1, 0, 0, ?, ?)",
            (now, now),
        )
        conn.commit()
        with mock.patch("urllib.request.urlopen",
                        return_value=FakeResponse(VALID)) as urlopen:
            code, _out, err = self.run_analyze()
        self.assertEqual(code, 0)
        self.assertEqual(urlopen.call_count, 1)
        self.assertIn("no session_id", err)
