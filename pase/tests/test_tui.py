"""Tests for the optional full-screen TUI (pure logic, CLI and a pty smoke)."""

from __future__ import annotations

import io
import os
import select
import subprocess
import sys
import time
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

from pase import analysis, cli, db, inbox, tui
from pase.models import SnapshotData

from helpers import PaseTest

REPO = Path(__file__).resolve().parents[2]

try:  # pty is POSIX-only; the smoke test skips cleanly when unavailable.
    import fcntl
    import pty
    import struct
    import termios as _termios
except ImportError:  # pragma: no cover - not reached on macOS/Linux
    fcntl = pty = struct = _termios = None


def make_view(
    item_id: str = "w_ab12cd",
    project: str = "pase",
    why: str = "Fix the login bug",
    next_action: str = "run pytest -q",
    classification: str = "incomplete",
    unanalyzed: bool = False,
    unclear: bool = False,
    age: str = "5m",
    last_activity: float | None = None,
    statuses: tuple[str, ...] = ("awaiting",),
) -> dict:
    return {
        "item": {"id": item_id},
        "project": project,
        "why": why,
        "next_action": next_action,
        "classification": classification,
        "unanalyzed": unanalyzed,
        "unclear": unclear,
        "age": age,
        "last_activity": (
            last_activity if last_activity is not None else time.time() - 300
        ),
        "statuses": list(statuses),
    }


class TextTest(unittest.TestCase):
    def test_cell_width_counts_wide_cjk_and_ignores_combining(self):
        self.assertEqual(tui.cell_width("abc"), 3)
        self.assertEqual(tui.cell_width("漢字"), 4)
        self.assertEqual(tui.cell_width("e\u0301"), 1)
        self.assertEqual(tui.cell_width("é"), 1)
        self.assertEqual(tui.cell_width("→"), 1)

    def test_truncate_never_splits_a_wide_glyph(self):
        self.assertEqual(tui.truncate("漢字漢", 10), "漢字漢")
        clipped = tui.truncate("漢字漢", 4)
        self.assertLessEqual(tui.cell_width(clipped), 4)
        self.assertTrue(clipped.endswith("…"))
        self.assertEqual(tui.truncate("abcdef", 0), "")
        self.assertEqual(tui.truncate("abcdef", 1), "…")

    def test_truncate_left_keeps_the_tail(self):
        self.assertEqual(tui.truncate_left("abcdef", 3), "…ef")
        self.assertLessEqual(tui.cell_width(tui.truncate_left("漢字漢", 4)), 4)

    def test_wrap_text_keeps_wide_glyphs_whole(self):
        lines = tui.wrap_text("漢" * 5, 4)
        self.assertEqual("".join(lines), "漢" * 5)
        self.assertEqual(len(lines), 3)
        for line in lines:
            self.assertLessEqual(tui.cell_width(line), 4)
        self.assertEqual(tui.wrap_text("a\n\nb", 10), ["a", "", "b"])

    def test_fold_text_is_accent_and_case_insensitive(self):
        self.assertIn("sincronizacion", tui.fold_text("Sincronización"))
        self.assertEqual(tui.fold_text("MAYÚSCULAS"), "mayusculas")

    def test_color_is_disabled_by_no_color_and_dumb_terms(self):
        cfg = mock.Mock(color=True)
        with mock.patch.dict(os.environ, {"NO_COLOR": "1"}, clear=False):
            self.assertFalse(tui.color_enabled(cfg))
        with mock.patch.dict(os.environ, {"TERM": "dumb"}, clear=True), \
                mock.patch("pase.tui.sys.stdout.isatty", return_value=True):
            self.assertFalse(tui.color_enabled(cfg))
        with mock.patch.dict(os.environ, {"TERM": "xterm-256color"},
                             clear=True), \
                mock.patch("pase.tui.sys.stdout.isatty", return_value=True):
            self.assertTrue(tui.color_enabled(cfg))


class FilterTest(unittest.TestCase):
    def setUp(self) -> None:
        self.views = [
            make_view(
                "w_aaa111", project="pase", why="Sincronización de datos",
                next_action="correr tests", classification="incomplete",
                statuses=("awaiting",),
            ),
            make_view(
                "w_bbb222", project="otro", why="Otra cosa",
                next_action="leer docs", classification="exploratory",
                statuses=("working",),
            ),
        ]

    def ids(self, query: str) -> list[str]:
        return [view["item"]["id"] for view in tui.filter_views(self.views, query)]

    def test_accent_and_case_insensitive(self):
        self.assertEqual(self.ids("SINCRONIZACION"), ["w_aaa111"])
        self.assertEqual(self.ids("sincronización"), ["w_aaa111"])

    def test_terms_are_anded_across_fields(self):
        self.assertEqual(self.ids("pase tests"), ["w_aaa111"])
        self.assertEqual(self.ids("incomplete awaiting"), ["w_aaa111"])
        self.assertEqual(self.ids("pase nope"), [])
        self.assertEqual(self.ids("w_bbb222 docs"), ["w_bbb222"])
        self.assertEqual(self.ids("awaiting working"), [])

    def test_match_on_id_project_why_next_classification_status(self):
        for query in ("w_aaa111", "pase", "sincronizacion", "tests",
                      "incomplete", "awaiting"):
            self.assertEqual(self.ids(query), ["w_aaa111"], query)

    def test_empty_query_matches_everything(self):
        self.assertEqual(self.ids(""), ["w_aaa111", "w_bbb222"])
        self.assertEqual(self.ids("   "), ["w_aaa111", "w_bbb222"])


class KeysTest(unittest.TestCase):
    def test_arrow_sequences(self):
        self.assertEqual(tui.parse_keys("\x1b[A"), ["up"])
        self.assertEqual(tui.parse_keys("\x1b[B"), ["down"])
        self.assertEqual(tui.parse_keys("\x1bOA"), ["up"])
        self.assertEqual(tui.parse_keys("\x1bOB"), ["down"])
        self.assertEqual(tui.parse_keys("\x1b[5~"), ["pgup"])
        self.assertEqual(tui.parse_keys("\x1b[6~"), ["pgdown"])
        self.assertEqual(tui.parse_keys("\x1b[H"), ["home"])
        self.assertEqual(tui.parse_keys("\x1b[F"), ["end"])
        self.assertEqual(tui.parse_keys("\x1b[1~"), ["home"])
        self.assertEqual(tui.parse_keys("\x1b[4~"), ["end"])

    def test_plain_keys(self):
        self.assertEqual(tui.parse_keys("\r"), ["enter"])
        self.assertEqual(tui.parse_keys("\n"), ["enter"])
        self.assertEqual(tui.parse_keys("\x03"), ["quit"])
        self.assertEqual(tui.parse_keys("\x7f"), ["backspace"])
        self.assertEqual(tui.parse_keys("\x15"), ["clear"])
        self.assertEqual(tui.parse_keys("q"), ["q"])
        self.assertEqual(tui.parse_keys("S"), ["S"])

    def test_lone_escape_and_multiple_keys(self):
        self.assertEqual(tui.parse_keys("\x1b"), ["esc"])
        self.assertEqual(
            tui.parse_keys("\x1b[Bj\x1b[A"), ["down", "j", "up"]
        )

    def test_unknown_escape_sequences_are_not_stray_escapes(self):
        self.assertEqual(tui.parse_keys("\x1b[Z"), ["unknown"])
        self.assertEqual(tui.parse_keys("\x1b[200~"), ["unknown"])
        self.assertEqual(tui.parse_keys("\x1bOP"), ["unknown"])


class StateTest(unittest.TestCase):
    def setUp(self) -> None:
        self.views = [
            make_view("w_aaa111", project="uno"),
            make_view("w_bbb222", project="dos"),
            make_view("w_ccc333", project="tres"),
        ]
        self.state = tui.TuiState()
        self.state.set_views(self.views)

    def test_movement_clamps_instead_of_wrapping(self):
        self.assertEqual(self.state.cursor, 0)
        self.state.move(-1)
        self.assertEqual(self.state.cursor, 0)
        self.state.bottom()
        self.assertEqual(self.state.cursor, 2)
        self.state.move(50)
        self.assertEqual(self.state.cursor, 2)
        self.state.top()
        self.assertEqual(self.state.cursor, 0)
        self.state.move(1)
        self.assertEqual(self.state.selected_id(), "w_bbb222")

    def test_digit_jump_and_out_of_range_noop(self):
        self.state.jump(2)
        self.assertEqual(self.state.selected_id(), "w_ccc333")
        self.state.jump(9)
        self.assertEqual(self.state.selected_id(), "w_ccc333")
        self.state.jump(-1)
        self.assertEqual(self.state.selected_id(), "w_ccc333")

    def test_filter_preserves_selection_by_id(self):
        self.state.jump(1)  # w_bbb222
        self.state.set_query("dos")
        self.assertEqual(self.state.selected_id(), "w_bbb222")
        self.assertEqual(len(self.state.views), 1)
        self.state.set_query("")
        self.assertEqual(self.state.selected_id(), "w_bbb222")
        self.assertEqual(self.state.cursor, 1)

    def test_filter_without_match_clamps_cursor(self):
        self.state.jump(2)
        self.state.set_query("no-such-item")
        self.assertEqual(self.state.views, [])
        self.assertEqual(self.state.cursor, 0)
        self.assertIsNone(self.state.selected_view())

    def test_refresh_set_views_keeps_id_then_clamps(self):
        self.state.jump(1)  # w_bbb222
        self.state.set_views(self.views + [make_view("w_ddd444")])
        self.assertEqual(self.state.selected_id(), "w_bbb222")
        self.assertEqual(self.state.cursor, 1)
        # w_bbb222 disappears: the old index is clamped into the new list.
        self.state.set_views([self.views[0], self.views[2]])
        self.assertEqual(self.state.selected_id(), "w_ccc333")

    def test_cancel_filter_restores_previous_query_and_selection(self):
        self.state.jump(1)
        self.state.start_filter()
        self.state.set_query("dos")
        self.state.cancel_filter()
        self.assertEqual(self.state.query, "")
        self.assertEqual(self.state.selected_id(), "w_bbb222")
        self.assertFalse(self.state.editing_filter)

    def test_q_is_typed_into_a_filter_but_ctrl_c_still_quits(self):
        app = tui.PaseTui(None, mock.Mock(color=False))
        app.state.start_filter()
        app.handle("q")
        self.assertEqual(app.state.query, "q")
        self.assertTrue(app.running)
        app.handle("quit")
        self.assertFalse(app.running)

    def test_refresh_failure_is_a_status_message(self):
        state = self.state
        with mock.patch("pase.tui.inbox.list_views",
                        side_effect=RuntimeError("db gone")):
            self.assertFalse(state.refresh(None, None))
        self.assertIn("refresh failed", state.message)
        self.assertIn("db gone", state.message)

    def test_exception_still_restores_the_terminal(self):
        app = tui.PaseTui(None, mock.Mock(color=False))
        app.terminal = mock.Mock()
        with mock.patch.object(app.state, "refresh"), \
                mock.patch.object(app, "draw",
                                  side_effect=RuntimeError("boom")):
            with self.assertRaises(RuntimeError):
                app.run()
        app.terminal.enter.assert_called_once()
        app.terminal.leave.assert_called_once()


class RowTest(unittest.TestCase):
    def test_rows_fit_and_show_metadata_at_wide_width(self):
        view = make_view(
            why="Fix the login bug " + "漢" * 80,
            next_action="run pytest -q tests/test_auth.py",
            project="project-with-a-long-name",
        )
        lines = tui.render_row(view, 100)
        self.assertEqual(len(lines), 2)
        for line in lines:
            self.assertLessEqual(tui.cell_width(line), 99)
        self.assertTrue(lines[0].startswith(" "))
        self.assertIn("w_ab12cd", lines[0])
        self.assertIn("[incomplete]", lines[0])
        self.assertIn("5m", lines[0])
        self.assertIn("→", lines[1])
        self.assertIn("run pytest", lines[1])
        self.assertIn("…", lines[1])

    def test_narrow_width_drops_age_and_badge_before_goal(self):
        view = make_view(why="Keep this goal", project="pase")
        narrow = tui.render_row(view, 40)  # budget 39
        self.assertNotIn("[incomplete]", narrow[0])
        self.assertNotIn("5m", narrow[0])
        self.assertIn("Keep this goal", narrow[1])
        for line in narrow:
            self.assertLessEqual(tui.cell_width(line), 39)

        medium = tui.render_row(view, 50)  # budget 49: badge, no age
        self.assertIn("[incomplete]", medium[0])
        self.assertNotIn("5m", medium[0])

        wide = tui.render_row(view, 60)  # budget 59: age returns
        self.assertIn("5m", wide[0])

    def test_selection_marker_and_no_ansi_without_color(self):
        view = make_view()
        selected = tui.render_row(view, 80, selected=True, color=False)
        unselected = tui.render_row(view, 80, selected=False, color=False)
        self.assertTrue(selected[0].startswith(">"))
        self.assertTrue(unselected[0].startswith(" "))
        self.assertNotIn("\x1b", "".join(selected + unselected))

    def test_color_selection_is_width_safe(self):
        line = tui.render_row(make_view(), 80, selected=True, color=True)[0]
        self.assertIn(tui.REVERSE, line)
        self.assertLessEqual(tui.cell_width(tui.strip_ansi(line)), 79)

    def test_unanalyzed_and_unclear_badges(self):
        view = make_view(unanalyzed=True, unclear=True)
        header = tui.render_row(view, 100)[0]
        self.assertIn("[unanalyzed]", header)
        self.assertIn("[unclear]", header)

    def test_badges_do_not_overflow_a_narrow_header(self):
        view = make_view(
            item_id="w_ab12cd", project="p", unanalyzed=True, unclear=True,
        )
        for width in (44, 46, 48):
            header = tui.render_row(view, width)[0]
            self.assertLessEqual(tui.cell_width(header), width - 1)


class DrawTest(unittest.TestCase):
    def _app(self, views=None) -> tui.PaseTui:
        app = tui.PaseTui(None, mock.Mock(color=False))
        app.terminal = mock.Mock()
        app.state.set_views(views or [])
        return app

    def _lines(self, app) -> list[str]:
        text = app.terminal.write.call_args.args[0]
        return text.replace("\x1b[H", "").split("\r\n")

    def test_list_frame_fits_and_never_uses_the_last_column(self):
        app = self._app([make_view(why="Fix the login bug")])
        with mock.patch("pase.tui.terminal_size", return_value=(100, 24)):
            app.draw()
        lines = self._lines(app)
        text = "".join(lines)
        self.assertIn("PASE", text)
        self.assertIn("Fix the login bug", text)
        for line in lines:
            self.assertLessEqual(tui.cell_width(tui.strip_ansi(line)), 99)

    def test_too_small_terminal_shows_a_message_and_stays_in_bounds(self):
        app = self._app([make_view()])
        with mock.patch("pase.tui.terminal_size", return_value=(30, 20)):
            app.draw()
        lines = self._lines(app)
        self.assertTrue(any("terminal too small" in line for line in lines))
        for line in lines:
            self.assertLessEqual(tui.cell_width(tui.strip_ansi(line)), 29)

    def test_colored_frame_is_still_width_safe(self):
        app = self._app([make_view()])
        app.color = True
        with mock.patch("pase.tui.terminal_size", return_value=(100, 24)):
            app.draw()
        text = app.terminal.write.call_args.args[0]
        self.assertIn("\x1b[1m", text)   # bold title
        self.assertIn(tui.REVERSE, text)  # selected row
        for line in self._lines(app):
            self.assertLessEqual(tui.cell_width(tui.strip_ansi(line)), 99)

    def test_empty_inbox_message(self):
        app = self._app()
        with mock.patch("pase.tui.terminal_size", return_value=(100, 24)):
            app.draw()
        self.assertIn("Nothing needs attention", "".join(self._lines(app)))

    def test_help_overlay_is_drawn(self):
        app = self._app([make_view()])
        app.state.mode = "help"
        with mock.patch("pase.tui.terminal_size", return_value=(100, 30)):
            app.draw()
        text = "".join(self._lines(app))
        self.assertIn("keys", text)
        self.assertIn("copy the continuation prompt", text)


class IntegrationTest(PaseTest):
    def add_item(self, conn, key: str = "claude:tui",
                 why: str = "goal for the tui",
                 status: str = "awaiting") -> str:
        item = db.create_work_item(conn)
        kind, session_id = key.split(":", 1)
        now = int(time.time())
        conn.execute(
            "INSERT INTO sessions (key, kind, session_id, work_item_id, name, "
            "cwd, project, status, tmux_target, confirmed, last_activity, "
            "last_seen, detached, analyzed_upto, created_at, updated_at) "
            "VALUES (?, ?, ?, ?, 'test', ?, 'proj', ?, 'dev:1.0', 1, ?, ?, "
            "0, 1, ?, ?)",
            (key, kind, session_id, item, str(self.tmp), status,
             now, now, now, now),
        )
        analysis.insert_snapshot(
            conn, item, key,
            SnapshotData(
                why_goal=why, done="did things", decisions="",
                remaining="still cooking", next_action="run the tests",
                classification="incomplete", source="llm",
            ),
        )
        conn.commit()
        return item

    def test_detail_and_resume_render_from_temp_db(self):
        conn = self.connect()
        item = self.add_item(conn)
        state = tui.TuiState()
        state.refresh(conn, self.cfg)
        self.assertEqual(state.views[0]["item"]["id"], item)

        state.open_detail(conn, self.cfg)
        self.assertEqual(state.mode, "detail")
        detail = state.current_document(conn, self.cfg)
        self.assertIn("Why & Goal", detail)
        self.assertIn("goal for the tui", detail)
        self.assertIn("Git", detail)

        state.open_resume(conn, self.cfg)
        self.assertEqual(state.mode, "resume")
        resume = state.current_document(conn, self.cfg)
        self.assertIn("Continuation prompt", resume)
        self.assertIn("next action", resume.lower())

        state.back_to_list()
        self.assertEqual(state.mode, "list")
        self.assertEqual(state.scroll, 0)

    def test_live_git_runs_once_until_cache_is_cleared(self):
        conn = self.connect()
        self.add_item(conn)
        state = tui.TuiState()
        state.refresh(conn, self.cfg)
        with mock.patch("pase.tui.inbox.render_show",
                        wraps=inbox.render_show) as render:
            state.open_detail(conn, self.cfg)
            first = state.current_document(conn, self.cfg)
            second = state.current_document(conn, self.cfg)
            self.assertEqual(first, second)
            self.assertEqual(render.call_count, 1)
            self.assertTrue(render.call_args.kwargs.get("live_git"))
            state.clear_cache()
            state.current_document(conn, self.cfg)
            self.assertEqual(render.call_count, 2)

    def test_broken_render_is_reported_and_tui_keeps_going(self):
        conn = self.connect()
        self.add_item(conn)
        state = tui.TuiState()
        state.refresh(conn, self.cfg)
        with mock.patch("pase.tui.inbox.render_show",
                        side_effect=RuntimeError("boom")):
            state.open_detail(conn, self.cfg)
            text = state.current_document(conn, self.cfg)
        self.assertIn("render failed", text)
        self.assertIn("boom", text)
        self.assertIn("render failed", state.message)
        state.back_to_list()
        self.assertEqual(state.mode, "list")

    def test_copy_uses_the_continuation_prompt(self):
        conn = self.connect()
        self.add_item(conn)
        state = tui.TuiState()
        state.refresh(conn, self.cfg)
        with mock.patch("pase.tui.inbox.copy_text",
                        return_value=(True, "copied with fake")) as copy:
            self.assertTrue(state.copy_selected())
        self.assertIn("copied", state.message)
        prompt = copy.call_args.args[0]
        self.assertIn("Continue from the next action", prompt)
        self.assertIn("goal for the tui", prompt)

    def test_copy_without_selection_is_a_status_message(self):
        state = tui.TuiState()
        self.assertFalse(state.copy_selected())
        self.assertIn("nothing to copy", state.message)

    def test_sync_from_the_tui_is_deterministic_and_refreshes(self):
        conn = self.connect()
        self.add_item(conn)
        app = tui.PaseTui(conn, self.cfg)
        app.state.refresh(conn, self.cfg)
        report = {
            "discovered": 1, "new": 0, "events": 2, "queued": 0,
            "analysis": {}, "errors": [],
        }
        with mock.patch.object(app, "draw"), \
                mock.patch("pase.tui.sync.run", return_value=report) as run:
            app.handle("S")
        run.assert_called_once()
        self.assertFalse(run.call_args.kwargs.get("analyze"))
        self.assertIn("sync:", app.state.message)
        self.assertIn("1 live", app.state.message)

    def test_sync_lock_is_reported_not_raised(self):
        conn = self.connect()
        app = tui.PaseTui(conn, self.cfg)
        with mock.patch.object(app, "draw"), \
                mock.patch("pase.tui.sync.run",
                           side_effect=tui.sync.LockHeld("already running")):
            app.handle("S")
        self.assertIn("sync skipped", app.state.message)
        self.assertIn("already running", app.state.message)


class CliTest(PaseTest):
    def test_tui_is_in_the_parser(self):
        args = cli.build_parser().parse_args(["tui"])
        self.assertEqual(args.command, "tui")
        self.assertIn("tui", cli.build_parser().format_help())

    def test_tui_help_subprocess(self):
        proc = subprocess.run(
            [sys.executable, "-m", "pase", "tui", "--help"],
            cwd=REPO, capture_output=True, text=True, timeout=30,
        )
        self.assertEqual(proc.returncode, 0)
        self.assertIn("Interactive", proc.stdout)

    def test_non_tty_exits_two_with_a_clear_message(self):
        out, err = io.StringIO(), io.StringIO()
        with mock.patch("pase.tui.is_interactive", return_value=False):
            with redirect_stdout(out), redirect_stderr(err):
                code = cli.main(["tui"])
        self.assertEqual(code, 2)
        self.assertIn("interactive terminal", err.getvalue())
        self.assertIn("pase: ", err.getvalue())
        self.assertNotIn("Traceback", err.getvalue())

    def test_tui_skips_the_opportunistic_sync(self):
        with mock.patch("pase.cli._auto_sync",
                        side_effect=AssertionError("sync ran")), \
                mock.patch("pase.tui.is_interactive", return_value=True), \
                mock.patch("pase.tui.run", return_value=0) as run:
            code = cli.main(["tui"])
        self.assertEqual(code, 0)
        run.assert_called_once()
        self.assertIsNotNone(run.call_args.args[1])  # a live connection

    def test_run_directly_without_a_tty_returns_two(self):
        err = io.StringIO()
        with mock.patch("pase.tui.is_interactive", return_value=False):
            with redirect_stderr(err):
                code = tui.run(self.cfg)
        self.assertEqual(code, 2)
        self.assertIn("interactive terminal", err.getvalue())


@unittest.skipUnless(pty is not None, "pty is unavailable on this platform")
class PtySmokeTest(PaseTest):
    """One end-to-end smoke run: alt screen in, q, alt screen out."""

    def _read_until(self, master, proc, marker: bytes, deadline: float) -> bytes:
        data = b""
        while marker not in data and time.time() < deadline:
            try:
                ready, _, _ = select.select([master], [], [], 0.1)
            except OSError:
                break
            if not ready:
                if proc.poll() is not None:
                    break
                continue
            try:
                chunk = os.read(master, 4096)
            except OSError:
                break
            if not chunk:
                break
            data += chunk
        return data

    def _spawn(self):
        try:
            master, slave = pty.openpty()
        except (OSError, AttributeError):
            self.skipTest("could not allocate a pty")
        try:
            fcntl.ioctl(
                slave, _termios.TIOCSWINSZ,
                struct.pack("HHHH", 24, 100, 0, 0),
            )
        except (OSError, AttributeError):
            os.close(master)
            os.close(slave)
            self.skipTest("could not set the pty window size")
        empty_ls = self.tmp / "pty-sessions-ls"
        empty_ls.write_text("#!/usr/bin/env python3\nprint('[]')\n")
        empty_ls.chmod(0o755)
        env = dict(os.environ)
        env.update({
            "PASE_DB": str(self.tmp / "pty-state.db"),
            "PASE_CONFIG": str(self.tmp / "missing.toml"),
            "PASE_SESSIONS_LS": str(empty_ls),
            "PASE_NO_LLM": "1",
            "NO_COLOR": "1",
            "TERM": "xterm-256color",
        })
        proc = subprocess.Popen(
            [sys.executable, "-m", "pase", "tui"],
            cwd=REPO, stdin=slave, stdout=slave, stderr=slave,
            env=env, start_new_session=True,
        )
        os.close(slave)
        return master, proc

    def _run_and_read(self, key: bytes) -> tuple[int, str]:
        master, proc = self._spawn()
        output = b""
        try:
            output += self._read_until(
                master, proc, b"\x1b[?1049h", time.time() + 10
            )
            os.write(master, key)
            output += self._read_until(
                master, proc, b"\x1b[?1049l", time.time() + 10
            )
            code = proc.wait(timeout=5)
            output += self._read_until(
                master, proc, b"__never__", time.time() + 0.3
            )
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
            os.close(master)
        return code, output.decode("utf-8", "replace")

    def test_pty_opens_list_and_quits_cleanly(self):
        code, text = self._run_and_read(b"q")
        self.assertEqual(code, 0, text)
        self.assertIn("\x1b[?1049h", text)
        self.assertIn("\x1b[?1049l", text)
        self.assertIn("PASE", text)
        self.assertNotIn("Traceback", text)

    def test_pty_ctrl_c_restores_the_alt_screen(self):
        code, text = self._run_and_read(b"\x03")
        self.assertEqual(code, 0, text)
        self.assertIn("\x1b[?1049l", text)
        self.assertNotIn("Traceback", text)


if __name__ == "__main__":
    unittest.main()
