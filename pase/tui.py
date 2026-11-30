"""Optional interactive, full-screen inbox for PASE.

The plain CLI remains the scriptable interface; this module is imported only by
``pase tui``.  It is deliberately standard-library only: ``termios``/``tty`` for
raw mode, ``select`` for key input and a small ANSI renderer (no curses).

The TUI is read-only with respect to work-item state.  It can copy the
continuation prompt and run a deterministic ``sync`` (no LLM) on explicit
request; ``done``/``dismiss``/``snooze`` stay in the CLI.
"""

from __future__ import annotations

import os
import re
import select
import shutil
import signal
import sys
import termios
import time
import tty
import unicodedata

from . import db, inbox, sync

MIN_WIDTH = 40
MIN_HEIGHT = 10
ROW_HEIGHT = 2

TTY_MESSAGE = (
    "tui requires an interactive terminal (stdin and stdout must be a TTY); "
    "run `pase` for the plain inbox"
)

# ANSI building blocks.  Color is optional and applied sparingly.
ALT_ON = "\x1b[?1049h"
ALT_OFF = "\x1b[?1049l"
CURSOR_HIDE = "\x1b[?25l"
CURSOR_SHOW = "\x1b[?25h"
WRAP_OFF = "\x1b[?7l"
WRAP_ON = "\x1b[?7h"
CLEAR = "\x1b[2J"
HOME = "\x1b[H"
CLEAR_BELOW = "\x1b[J"
CLEAR_LINE_END = "\x1b[K"
BOLD = "\x1b[1m"
DIM = "\x1b[2m"
REVERSE = "\x1b[7m"
RESET = "\x1b[0m"

ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[ -/]*[@-~]")

CLASS_BADGES = {
    "awaiting_validation": "[validate]",
    "incomplete": "[incomplete]",
    "needs_decision": "[decision]",
    "exploratory": "[explore]",
    "no_clear_next_step": "[next?]",
    "likely_complete": "[likely done]",
}

# Escape sequences mapped to logical keys.  Order matters only in that longer
# sequences must not be shadowed by shorter ones; none are prefixes here.
SEQUENCES = {
    "[A": "up",
    "[B": "down",
    "[C": "right",
    "[D": "left",
    "OA": "up",
    "OB": "down",
    "OC": "right",
    "OD": "left",
    "[H": "home",
    "[F": "end",
    "OH": "home",
    "OF": "end",
    "[1~": "home",
    "[4~": "end",
    "[5~": "pgup",
    "[6~": "pgdown",
    "[2~": "insert",
    "[3~": "delete",
}


class TTYError(RuntimeError):
    """The terminal cannot host the TUI."""


# ---------------------------------------------------------------------------
# display width (CJK counts 2, combining marks 0, accents 1)
# ---------------------------------------------------------------------------

def char_width(ch: str) -> int:
    if unicodedata.combining(ch):
        return 0
    return 2 if unicodedata.east_asian_width(ch) in ("W", "F") else 1


def cell_width(text: str) -> int:
    """Display width in terminal cells."""
    return sum(char_width(ch) for ch in text)


def strip_ansi(text: str) -> str:
    return ANSI_RE.sub("", text)


def one_line(text: str) -> str:
    return " ".join((text or "").split())


def truncate(text: str, width: int) -> str:
    """Truncate to *width* cells without splitting a wide glyph; adds ``…``."""
    if width <= 0:
        return ""
    if cell_width(text) <= width:
        return text
    if width == 1:
        return "…"
    out: list[str] = []
    used = 0
    for ch in text:
        w = char_width(ch)
        if used + w > width - 1:
            break
        out.append(ch)
        used += w
    return "".join(out) + "…"


def truncate_left(text: str, width: int) -> str:
    """Keep the tail of *text*, prefixing an ellipsis when needed."""
    if width <= 0:
        return ""
    if cell_width(text) <= width:
        return text
    if width == 1:
        return "…"
    out: list[str] = []
    used = 0
    for ch in reversed(text):
        w = char_width(ch)
        if used + w > width - 1:
            break
        out.append(ch)
        used += w
    return "…" + "".join(reversed(out))


def pad(text: str, width: int) -> str:
    """Pad ANSI-free *text* with spaces up to *width* cells."""
    return text + " " * max(0, width - cell_width(text))


def wrap_text(text: str, width: int) -> list[str]:
    """Hard-wrap *text* to *width* cells, keeping wide glyphs intact.

    Used for the scrollable detail/resume documents (inbox rows never wrap).
    """
    width = max(1, width)
    if not text:
        return [""]
    lines: list[str] = []
    for raw in text.split("\n"):
        if cell_width(raw) <= width:
            lines.append(raw)
            continue
        current = ""
        used = 0
        for ch in raw:
            w = char_width(ch)
            if used + w > width:
                lines.append(current)
                current = ""
                used = 0
            current += ch
            used += w
        lines.append(current)
    return lines


def _value(mapping, key: str, default=None):
    try:
        return mapping[key]
    except (KeyError, IndexError, TypeError):
        return default


# ---------------------------------------------------------------------------
# filtering and badges
# ---------------------------------------------------------------------------

def fold_text(text: str) -> str:
    """Lowercase and strip diacritics, so ``sincronizacion`` finds
    ``Sincronización``."""
    decomposed = unicodedata.normalize("NFKD", text or "")
    plain = "".join(ch for ch in decomposed if not unicodedata.combining(ch))
    return plain.casefold()


def view_search_text(view: dict) -> str:
    item = _value(view, "item", {}) or {}
    statuses = _value(view, "statuses", []) or []
    return fold_text(" ".join([
        str(_value(item, "id", "")),
        str(_value(view, "project", "")),
        str(_value(view, "why", "")),
        str(_value(view, "next_action", "")),
        str(_value(view, "classification", "")),
        " ".join(str(status) for status in statuses),
    ]))


def view_matches(view: dict, query: str) -> bool:
    """Every whitespace-separated term must appear somewhere in the row."""
    terms = fold_text(query).split()
    haystack = view_search_text(view)
    return all(term in haystack for term in terms)


def filter_views(views: list[dict], query: str) -> list[dict]:
    query = (query or "").strip()
    if not query:
        return list(views)
    return [view for view in views if view_matches(view, query)]


def badge_text(view: dict) -> str:
    if _value(view, "unanalyzed", False):
        badge = "[unanalyzed]"
    else:
        classification = str(_value(view, "classification", "") or "")
        badge = CLASS_BADGES.get(classification, f"[{classification}]"
                                if classification else "")
    if _value(view, "unclear", False):
        badge = f"{badge} [unclear]" if badge else "[unclear]"
    return badge


# ---------------------------------------------------------------------------
# one inbox row (two physical lines: identity + goal/next)
# ---------------------------------------------------------------------------

def render_row(view: dict, width: int, selected: bool = False,
               color: bool = False, now: float | None = None) -> list[str]:
    """Render one work item as two non-wrapping, width-aware lines.

    Columns are dropped before the goal is over-truncated: classification and
    age disappear first on narrow terminals, then the project shrinks, then the
    next action, and only then the Why & Goal.  The last terminal column is
    never used (``width - 1``), which keeps full-width rows from wrapping.
    """
    budget = max(1, int(width) - 1)
    now = time.time() if now is None else now
    item = _value(view, "item", {}) or {}
    item_id = str(_value(item, "id", ""))
    project = one_line(str(_value(view, "project", "") or "")) or "-"

    last_activity = _value(view, "last_activity", None)
    if last_activity:
        age = inbox.human_age(last_activity, now)
    else:
        age = str(_value(view, "age", "?") or "?")
    badge = badge_text(view)

    show_age = budget >= 56
    show_badge = budget >= 44

    marker = ">" if selected else " "
    head = f"{marker} {pad(truncate(item_id, 8), 8)}"
    tail = ""
    if show_age:
        tail += f"  {age:>4}"
    if show_badge and badge:
        tail += f"  {badge}"

    room = budget - cell_width(head) - 2 - cell_width(tail)
    if room < 6:
        # Not enough for both a project and the metadata: keep the identity.
        tail = ""
        room = budget - cell_width(head) - 2
    project_w = max(0, room)
    if project_w:
        head += "  " + pad(truncate(project, project_w), project_w)
    head += tail
    head = truncate(head, budget).rstrip()

    why = one_line(str(_value(view, "why", "") or "")) or "(no goal captured yet)"
    next_action = one_line(str(_value(view, "next_action", "") or ""))
    if next_action and budget >= 64:
        next_w = max(12, min(34, budget // 3))
        why_w = budget - next_w - 7  # indent + "  →  "
        if why_w >= 20:
            detail = (
                "  " + pad(truncate(why, why_w), why_w)
                + "  →  " + truncate(next_action, next_w)
            )
        else:
            detail = "  " + truncate(why, budget - 2)
    else:
        detail = "  " + truncate(why, budget - 2)
    detail = truncate(detail, budget).rstrip()

    lines = [head, detail]
    if color and selected:
        lines = [REVERSE + pad(line, budget) + RESET for line in lines]
    return lines


# ---------------------------------------------------------------------------
# key parsing
# ---------------------------------------------------------------------------

def parse_keys(data: str) -> list[str]:
    """Turn decoded terminal input into logical key names."""
    keys: list[str] = []
    i = 0
    while i < len(data):
        ch = data[i]
        if ch == "\x1b":
            rest = data[i + 1:]
            matched = None
            for sequence, key in SEQUENCES.items():
                if rest.startswith(sequence):
                    matched = (sequence, key)
                    break
            if matched is not None:
                keys.append(matched[1])
                i += 1 + len(matched[0])
            elif rest.startswith("["):
                # Unknown CSI (shift-tab, focus, bracketed paste…): consume the
                # whole sequence so its bytes are not mistaken for keys.
                end = i + 2
                while end < len(data) and not ("@" <= data[end] <= "~"):
                    end += 1
                keys.append("unknown")
                i = end + 1 if end < len(data) else len(data)
            elif rest.startswith("O") and len(rest) >= 2:
                keys.append("unknown")
                i += 3
            else:
                keys.append("esc")
                i += 1
            continue
        if ch in "\r\n":
            keys.append("enter")
        elif ch == "\x03":
            keys.append("quit")
        elif ch in ("\x7f", "\x08"):
            keys.append("backspace")
        elif ch == "\x15":
            keys.append("clear")
        elif ch == "\t":
            keys.append("tab")
        else:
            keys.append(ch)
        i += 1
    return keys


def read_keys(fd: int, timeout: float) -> list[str]:
    """Read and decode available keys.  A lone ESC waits briefly for the rest
    of a split escape sequence."""
    try:
        ready, _, _ = select.select([fd], [], [], timeout)
    except (OSError, ValueError):
        return []
    if not ready:
        return []
    try:
        data = os.read(fd, 1024)
    except OSError:
        return []
    if not data:
        return []
    text = data.decode("utf-8", "replace")
    if text == "\x1b":
        try:
            ready, _, _ = select.select([fd], [], [], 0.02)
        except (OSError, ValueError):
            ready = []
        if ready:
            try:
                text += os.read(fd, 1024).decode("utf-8", "replace")
            except OSError:
                pass
    return parse_keys(text)


# ---------------------------------------------------------------------------
# state machine (no terminal I/O; unit-testable)
# ---------------------------------------------------------------------------

def _view_id(view: dict | None) -> str:
    if not view:
        return ""
    return str(_value(_value(view, "item", {}) or {}, "id", ""))


class TuiState:
    """Selection, filter and document cache for the TUI."""

    def __init__(self) -> None:
        self.all_views: list[dict] = []
        self.views: list[dict] = []
        self.query = ""
        self.cursor = 0
        self.mode = "list"          # list | detail | resume | help
        self.scroll = 0
        self.message = ""
        self.editing_filter = False
        self.filter_before = ""
        self.detail_cache: dict[tuple[str, str], str] = {}

    # -- selection -----------------------------------------------------
    def selected_view(self) -> dict | None:
        if 0 <= self.cursor < len(self.views):
            return self.views[self.cursor]
        return None

    def selected_id(self) -> str:
        return _view_id(self.selected_view())

    def _restore(self, keep_id: str) -> None:
        if keep_id:
            for index, view in enumerate(self.views):
                if _view_id(view) == keep_id:
                    self.cursor = index
                    return
        if not self.views:
            self.cursor = 0
        else:
            self.cursor = max(0, min(self.cursor, len(self.views) - 1))

    def _apply(self, query: str, keep_id: str) -> None:
        self.views = filter_views(self.all_views, query)
        self._restore(keep_id)

    def set_views(self, views: list[dict]) -> None:
        keep = self.selected_id()
        self.all_views = list(views)
        self._apply(self.query, keep)

    def set_query(self, query: str) -> None:
        keep = self.selected_id()
        self.query = query
        self._apply(query, keep)

    def move(self, delta: int) -> None:
        if not self.views:
            return
        self.cursor = max(0, min(len(self.views) - 1, self.cursor + delta))

    def top(self) -> None:
        self.cursor = 0

    def bottom(self) -> None:
        self.cursor = max(0, len(self.views) - 1)

    def jump(self, index: int) -> None:
        if 0 <= index < len(self.views):
            self.cursor = index

    # -- filter editing ------------------------------------------------
    def start_filter(self) -> None:
        self.filter_before = self.query
        self.editing_filter = True

    def cancel_filter(self) -> None:
        self.editing_filter = False
        keep = self.selected_id()
        self.query = self.filter_before
        self._apply(self.query, keep)

    def accept_filter(self) -> None:
        self.editing_filter = False

    def clear_filter(self) -> None:
        self.set_query("")

    # -- data ----------------------------------------------------------
    def refresh(self, conn, cfg, now: float | None = None) -> bool:
        keep = self.selected_id()
        try:
            views = inbox.list_views(
                conn, cfg, time.time() if now is None else now
            )
        except Exception as exc:  # a bad row must not kill the screen
            self.message = f"refresh failed: {exc}"
            return False
        self.all_views = views
        self._apply(self.query, keep)
        return True

    def clear_cache(self) -> None:
        self.detail_cache.clear()

    # -- detail / resume ----------------------------------------------
    def document(self, conn, cfg, item_id: str, kind: str) -> str:
        """Cached ``render_show``/``render_resume`` text.

        Live git is collected once when the view is opened (or after R), never
        on every keypress.  A render failure is cached as text and surfaced in
        the status line, so the TUI keeps running.
        """
        key = (kind, item_id)
        if key in self.detail_cache:
            return self.detail_cache[key]
        try:
            if kind == "detail":
                text = inbox.render_show(conn, item_id, cfg, live_git=True)
            else:
                text = inbox.render_resume(conn, item_id, cfg)
        except Exception as exc:  # a broken item must not kill the TUI
            text = f"{kind} render failed: {exc}"
            self.message = f"render failed: {exc}"
        self.detail_cache[key] = text
        return text

    def current_document(self, conn, cfg) -> str:
        if self.mode not in ("detail", "resume"):
            return ""
        item_id = self.selected_id()
        if not item_id:
            return ""
        return self.document(conn, cfg, item_id, self.mode)

    def open_detail(self, conn, cfg) -> None:
        view = self.selected_view()
        if view is None:
            self.message = "nothing selected"
            return
        self.mode = "detail"
        self.scroll = 0
        self.document(conn, cfg, _view_id(view), "detail")

    def open_resume(self, conn, cfg) -> None:
        view = self.selected_view()
        if view is None:
            self.message = "nothing selected"
            return
        self.mode = "resume"
        self.scroll = 0
        self.document(conn, cfg, _view_id(view), "resume")

    def back_to_list(self) -> None:
        self.mode = "list"
        self.scroll = 0

    # -- actions -------------------------------------------------------
    def copy_selected(self) -> bool:
        view = self.selected_view()
        if view is None:
            self.message = "nothing to copy"
            return False
        try:
            ok, message = inbox.copy_text(inbox.continuation_prompt(view))
        except Exception as exc:
            self.message = f"copy failed: {exc}"
            return False
        self.message = message if ok else f"copy failed: {message}"
        return ok


# ---------------------------------------------------------------------------
# terminal handling
# ---------------------------------------------------------------------------

def is_interactive() -> bool:
    try:
        return bool(sys.stdin.isatty() and sys.stdout.isatty())
    except (AttributeError, ValueError):
        return False


def color_enabled(cfg) -> bool:
    if os.environ.get("NO_COLOR") is not None:
        return False
    if os.environ.get("TERM") == "dumb":
        return False
    if not bool(getattr(cfg, "color", True)):
        return False
    try:
        return bool(sys.stdout.isatty())
    except (AttributeError, ValueError):
        return False


def terminal_size() -> tuple[int, int]:
    try:
        size = shutil.get_terminal_size((100, 30))
    except (OSError, ValueError):
        return 100, 30
    return max(1, size.columns), max(1, size.lines)


class Terminal:
    """Raw mode + alternate screen, restored on every exit path."""

    def __init__(self) -> None:
        self.infd: int | None = None
        self.saved: list | None = None
        self.active = False

    def enter(self) -> None:
        if not is_interactive():
            raise TTYError(TTY_MESSAGE)
        try:
            self.infd = sys.stdin.fileno()
            self.saved = termios.tcgetattr(self.infd)
            tty.setraw(self.infd)
        except (OSError, ValueError, termios.error) as exc:
            raise TTYError(f"cannot put the terminal in raw mode: {exc}") from None
        self.active = True
        self.write(ALT_ON + CURSOR_HIDE + WRAP_OFF + CLEAR)

    def write(self, text: str) -> None:
        try:
            sys.stdout.write(text)
            sys.stdout.flush()
        except (OSError, ValueError):
            # The terminal went away; leave() still gets a chance to restore.
            pass

    def leave(self) -> None:
        if not self.active:
            return
        self.active = False
        self.write(WRAP_ON + CURSOR_SHOW + ALT_OFF)
        if self.infd is not None and self.saved is not None:
            try:
                termios.tcsetattr(self.infd, termios.TCSADRAIN, self.saved)
            except (OSError, ValueError, termios.error):
                pass


# ---------------------------------------------------------------------------
# application
# ---------------------------------------------------------------------------

LIST_HINTS = (
    "↑↓/jk move  ⏎ open  r resume  c copy  / filter  g/G  R refresh  "
    "S sync  ? help  q quit",
    "↑↓ move  ⏎ open  r resume  c copy  / filter  R refresh  S sync  "
    "? help  q quit",
    "↑↓  ⏎ open  r resume  c copy  / filter  R sync  ?  q quit",
    "↑↓  ⏎  r  c  /  R  S  ?  q",
)
DETAIL_HINTS = (
    "↑↓ scroll  PgUp/PgDn  g/G  r resume  c copy  R refresh  esc back  q quit",
    "↑↓ scroll  PgUp/PgDn  g/G  r resume  c copy  esc back  q quit",
    "↑↓  PgUp/PgDn  g/G  r resume  c  esc  q",
    "↑↓  g/G  c  esc  q",
)
RESUME_HINTS = (
    "↑↓ scroll  PgUp/PgDn  g/G  c copy  esc back  q quit",
    "↑↓  PgUp/PgDn  g/G  c  esc  q",
    "↑↓  g/G  c  esc  q",
)
HELP_HINTS = ("esc/⏎ close   q quit",)

HELP_LINES = (
    "PASE · keys",
    "",
    "  ↑ ↓ / j k      move the cursor",
    "  g / G          first / last item",
    "  1-9, 0         jump to the first ten visible rows",
    "  /              filter (terms are ANDed, accents ignored)",
    "  Enter          open the full snapshot + git state",
    "  r              resume briefing (cached)",
    "  c              copy the continuation prompt",
    "  R              re-read the database and git",
    "  S              run a deterministic sync (never the LLM)",
    "  ?              this help",
    "  q / Esc        quit",
    "",
    "Read-only: done / dismiss / snooze stay in the plain CLI.",
)


class PaseTui:
    def __init__(self, conn, cfg, state: TuiState | None = None,
                 tick: float = 0.25) -> None:
        self.conn = conn
        self.cfg = cfg
        self.state = state or TuiState()
        self.terminal = Terminal()
        self.color = color_enabled(cfg)
        self.running = True
        self.resized = False
        self.tick = tick
        self._handlers: dict[int, object] = {}

    # -- lifecycle -----------------------------------------------------
    def run(self) -> int:
        self.terminal.enter()
        try:
            self._install_signals()
            self.state.refresh(self.conn, self.cfg)
            self.draw()
            while self.running:
                keys = read_keys(self.terminal.infd, self.tick)
                if not keys:
                    if self.resized:
                        self.resized = False
                        self.draw()
                    continue
                for key in keys:
                    self.handle(key)
                    if not self.running:
                        break
                if self.running:
                    self.draw()
        finally:
            self._restore_signals()
            self.terminal.leave()
        return 0

    def _install_signals(self) -> None:
        def stop(signum, frame):
            self.running = False

        def resize(signum, frame):
            self.resized = True

        for sig in (signal.SIGINT, signal.SIGTERM):
            try:
                self._handlers[sig] = signal.getsignal(sig)
                signal.signal(sig, stop)
            except (ValueError, OSError):
                pass
        winch = getattr(signal, "SIGWINCH", None)
        if winch is not None:
            try:
                self._handlers[winch] = signal.getsignal(winch)
                signal.signal(winch, resize)
            except (ValueError, OSError):
                pass

    def _restore_signals(self) -> None:
        for sig, handler in self._handlers.items():
            try:
                signal.signal(sig, handler)
            except (ValueError, OSError):
                pass
        self._handlers.clear()

    # -- key handling --------------------------------------------------
    def handle(self, key: str) -> None:
        try:
            self._handle(key)
        except Exception as exc:  # never let one key kill the screen
            self.state.message = f"{type(exc).__name__}: {exc}"

    def _handle(self, key: str) -> None:
        state = self.state
        if state.mode == "help":
            if key in ("esc", "enter", "?"):
                state.mode = "list"
            elif key in ("q", "quit"):
                self.running = False
            return
        if state.mode == "detail":
            self._handle_document(key, pause_key="r")
            return
        if state.mode == "resume":
            self._handle_document(key, pause_key=None)
            return

        if state.editing_filter:
            self._handle_filter(key)
            return

        if key in ("q", "esc", "quit"):
            self.running = False
            return
        if key == "?":
            state.mode = "help"
            return
        if key == "/":
            state.start_filter()
            return
        if key in ("up", "k"):
            state.move(-1)
        elif key in ("down", "j"):
            state.move(1)
        elif key in ("home", "g"):
            state.top()
        elif key == "end" or key == "G":
            state.bottom()
        elif key == "pgup":
            state.move(-10)
        elif key == "pgdown":
            state.move(10)
        elif len(key) == 1 and key.isdigit():
            state.jump(9 if key == "0" else int(key) - 1)
        elif key == "enter":
            state.open_detail(self.conn, self.cfg)
        elif key == "r":
            state.open_resume(self.conn, self.cfg)
        elif key == "c":
            state.copy_selected()
        elif key == "R":
            self.refresh(clear_cache=True)
        elif key == "S":
            self.sync_now()

    def _handle_filter(self, key: str) -> None:
        state = self.state
        if key == "esc":
            state.cancel_filter()
        elif key == "enter":
            state.accept_filter()
        elif key == "backspace":
            state.set_query(state.query[:-1])
        elif key == "clear":
            state.clear_filter()
        elif key in ("up", "down"):
            state.move(-1 if key == "up" else 1)
        elif key == "pgup":
            state.move(-10)
        elif key == "pgdown":
            state.move(10)
        elif key == "quit":
            self.running = False
        elif len(key) == 1 and key >= " ":
            state.set_query(state.query + key)

    def _handle_document(self, key: str, pause_key: str | None) -> None:
        state = self.state
        if key in ("q", "quit"):
            self.running = False
        elif key in ("esc", "backspace"):
            state.back_to_list()
        elif key in ("up", "k"):
            self.scroll_by(-1)
        elif key in ("down", "j"):
            self.scroll_by(1)
        elif key in ("home", "g"):
            state.scroll = 0
        elif key == "end" or key == "G":
            state.scroll = self.max_scroll()
        elif key == "pgup":
            self.scroll_by(-self.page())
        elif key == "pgdown":
            self.scroll_by(self.page())
        elif key == "c":
            state.copy_selected()
        elif key == "R":
            self.refresh(clear_cache=True)
        elif pause_key is not None and key == pause_key:
            state.open_resume(self.conn, self.cfg)

    # -- actions -------------------------------------------------------
    def refresh(self, clear_cache: bool = True) -> None:
        state = self.state
        if clear_cache:
            state.clear_cache()
        before_id = state.selected_id()
        mode = state.mode
        if not state.refresh(self.conn, self.cfg):
            return
        if state.selected_id() != before_id or state.selected_view() is None:
            if mode in ("detail", "resume"):
                state.back_to_list()
                state.message = "item left the inbox"
                return
        if mode in ("detail", "resume") and state.selected_id():
            state.document(
                self.conn, self.cfg, state.selected_id(),
                "detail" if mode == "detail" else "resume",
            )
        state.message = "refreshed"

    def sync_now(self) -> None:
        state = self.state
        state.message = "syncing…"
        self.draw()
        try:
            report = sync.run(self.cfg, analyze=False, log=lambda *_: None)
        except sync.LockHeld as exc:
            state.message = f"sync skipped: {exc}"
            return
        except Exception as exc:
            state.message = f"sync failed: {exc}"
            return
        state.clear_cache()
        if not state.refresh(self.conn, self.cfg):
            return
        if report.get("discovery_failed"):
            errors = report.get("errors") or ["discovery failed"]
            state.message = f"sync: {errors[0]}"
            return
        state.message = (
            f"sync: {report.get('discovered', 0)} live, "
            f"{report.get('new', 0)} new, "
            f"{report.get('events', 0)} events, "
            f"{report.get('queued', 0)} queued"
        )

    # -- scrolling -----------------------------------------------------
    def page(self) -> int:
        return max(1, self.body_height() - 1)

    def document_lines(self) -> list[str]:
        text = self.state.current_document(self.conn, self.cfg)
        width, _ = terminal_size()
        return wrap_text(text, max(1, width - 1))

    def max_scroll(self) -> int:
        return max(0, len(self.document_lines()) - self.body_height())

    def scroll_by(self, delta: int) -> None:
        self.state.scroll = max(
            0, min(self.max_scroll(), self.state.scroll + delta)
        )

    # -- drawing -------------------------------------------------------
    def body_height(self) -> int:
        _, height = terminal_size()
        extra = 1 if self.state.message and not self.state.editing_filter else 0
        return max(1, height - 4 - extra)

    def draw(self) -> None:
        width, height = terminal_size()
        budget = max(1, width - 1)
        if width < MIN_WIDTH or height < MIN_HEIGHT:
            lines = self._too_small(width, height)
        else:
            lines = self._header(budget)
            body_h = self.body_height()
            body = self._body(budget, body_h)
            body = body[:body_h]
            body += [""] * max(0, body_h - len(body))
            lines += body
            if self.state.message and not self.state.editing_filter:
                lines.append(self._status(budget))
            lines.append(self._rule(budget))
            lines.append(self._footer(budget))
        lines = lines[:max(1, height)]

        rendered: list[str] = []
        for line in lines:
            visible = strip_ansi(line)
            if cell_width(visible) > budget:
                line = truncate(visible, budget)
                visible = line
            rendered.append(
                line + " " * max(0, budget - cell_width(visible)) + CLEAR_LINE_END
            )
        self.terminal.write(HOME + "\r\n".join(rendered) + CLEAR_BELOW)

    def _paint(self, text: str, code: str) -> str:
        return f"{code}{text}{RESET}" if self.color else text

    def _header(self, budget: int) -> list[str]:
        state = self.state
        if state.query:
            summary = (
                f"{len(state.views)}/{len(state.all_views)} items"
                f"  ·  /{state.query}"
            )
        else:
            count = len(state.views)
            summary = f"{count} item" + ("" if count == 1 else "s")
        title = self._paint("PASE", BOLD)
        left = f"{title}  {summary}"
        hint = self._paint("R refresh  S sync  ? help", DIM)
        if cell_width(strip_ansi(left)) + 3 + cell_width(
                strip_ansi(hint)) <= budget:
            gap = budget - cell_width(strip_ansi(left)) - cell_width(
                strip_ansi(hint))
            line = left + " " * gap + hint
            return [line, self._rule(budget)]
        return [truncate(strip_ansi(left), budget), self._rule(budget)]

    def _rule(self, budget: int) -> str:
        return self._paint("─" * budget, DIM)

    def _status(self, budget: int) -> str:
        return truncate(f"pase: {self.state.message}", budget)

    def _footer(self, budget: int) -> str:
        state = self.state
        if state.editing_filter:
            cursor = "▏"
            label = "  /" + truncate_left(
                state.query, max(1, budget - 3)
            ) + cursor
            hint = "  ⏎ apply  esc cancel  ⌫ erase  ^U clear"
            if cell_width(label) + cell_width(hint) <= budget:
                return label + hint
            return truncate(label, budget)
        if state.mode == "detail":
            hints = DETAIL_HINTS
        elif state.mode == "resume":
            hints = RESUME_HINTS
        elif state.mode == "help":
            hints = HELP_HINTS
        else:
            hints = LIST_HINTS
        line = next((hint for hint in hints
                     if cell_width(hint) <= budget), hints[-1])
        return truncate(line, budget)

    def _body(self, budget: int, body_h: int) -> list[str]:
        if self.state.mode == "help":
            return [truncate(line, budget) for line in HELP_LINES]
        if self.state.mode in ("detail", "resume"):
            return self._document_body(budget, body_h)
        return self._list_body(budget, body_h)

    def _list_body(self, budget: int, body_h: int) -> list[str]:
        state = self.state
        if not state.views:
            if state.query:
                return [
                    "",
                    truncate(f"  no matches for /{state.query}", budget),
                    "",
                    truncate("  esc clears the filter · q quits", budget),
                ]
            return [
                "",
                truncate("  Nothing needs attention.", budget),
                "",
                truncate("  S runs a sync · R re-reads the database · q quits",
                         budget),
            ]

        visible = max(1, body_h // ROW_HEIGHT)
        total = len(state.views)
        start = 0
        if total > visible:
            start = max(0, min(state.cursor - visible // 2, total - visible))
        lines: list[str] = []
        for index in range(start, min(total, start + visible)):
            view = state.views[index]
            try:
                lines.extend(render_row(
                    view, budget, selected=index == state.cursor,
                    color=self.color,
                ))
            except Exception as exc:
                lines.append(truncate(f"  ! row error: {exc}", budget))
                lines.append("")
        return lines

    def _document_body(self, budget: int, body_h: int) -> list[str]:
        state = self.state
        lines = self.document_lines()
        max_scroll = max(0, len(lines) - body_h)
        state.scroll = max(0, min(state.scroll, max_scroll))
        window = lines[state.scroll:state.scroll + body_h]
        return [truncate(line, budget) for line in window]

    def _too_small(self, width: int, height: int) -> list[str]:
        return [
            "",
            truncate("  PASE", max(1, width - 1)),
            truncate("  terminal too small", max(1, width - 1)),
            truncate(
                f"  need at least {MIN_WIDTH}x{MIN_HEIGHT}, have {width}x{height}",
                max(1, width - 1),
            ),
            "",
            truncate("  q quits", max(1, width - 1)),
        ]


# ---------------------------------------------------------------------------
# entry point used by ``pase tui``
# ---------------------------------------------------------------------------

def run(cfg, conn=None) -> int:
    if not is_interactive():
        print(f"pase: {TTY_MESSAGE}", file=sys.stderr)
        return 2
    owned = False
    if conn is None:
        conn = db.open_db(cfg.db_path)
        owned = True
    try:
        return PaseTui(conn, cfg).run()
    except TTYError as exc:
        print(f"pase: {exc}", file=sys.stderr)
        return 2
    finally:
        if owned:
            conn.close()
