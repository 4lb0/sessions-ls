"""The live expanded view (``pase``) and explicit analysis of open sessions.

``sl`` (sessions-ls) remains the navigator: it owns discovery, order and status.
This module is the reading layer over *exactly* that list. The default ``pase``
view is built from a fresh ``sessions-ls --json`` call (falling back to the
DB's non-detached sessions when discovery fails) and adds the deterministic
why/last/next expansion plus cached briefs and checkpoints.

``pase analyze`` is deliberately separate from the checkpoint path: nothing here
runs automatically, nothing creates work items, and the model is only called once
a session has actually been selected.
"""

from __future__ import annotations

import os
import re
import sys
import threading
import time
from pathlib import Path

from . import analysis, db, gitinfo, sessions_ls, sync
from .models import ATTENTION_STATUSES, SOURCE_LLM
from .readers.base import clean_text

CHECKPOINT_ORIGIN = "checkpoint"

RECENT_EVENTS = 8
WHY_LIMIT = 220
LAST_LIMIT = 220

# ANSI used by the live detail view (``pase show`` and the TUI detail).
BOLD = "\x1b[1m"
DIM = "\x1b[2m"
RESET = "\x1b[0m"
TITLE_COLOR = "\x1b[1;36m"
KIND_COLORS = {
    "opencode": "\x1b[1;36m",
    "claude": "\x1b[1;35m",
}
STATUS_COLORS = {
    "working": "\x1b[32m",
    "awaiting": "\x1b[33m",
    "question": "\x1b[36m",
    "approval": "\x1b[1;31m",
    "unknown": DIM,
}
EVENT_COLORS = {
    "assistant": "\x1b[32m",
    "tool": "\x1b[36m",
    "you": "\x1b[33m",
    "user": "\x1b[33m",
}
BADGE_COLORS = {
    "[analyzed]": "\x1b[36m",
    "[unanalyzed]": "\x1b[33m",
    "[checkpoint]": "\x1b[32m",
    "[stale]": DIM,
    "[legacy]": DIM,
} 


def stdout_color() -> bool:
    return sys.stdout.isatty() and os.environ.get("NO_COLOR") is None


def _paint(text: str, code: str, color: bool = True) -> str:
    return f"{code}{text}{RESET}" if color else text


def _kind_color(kind: str) -> str:
    return KIND_COLORS.get((kind or "").lower(), TITLE_COLOR)


def _header_line(line: str, color: bool) -> str:
    parts = re.split(r"\s{2,}", line.strip())
    if len(parts) < 3:
        return _paint(line.strip(), TITLE_COLOR, color)
    key, kind, status = parts[0], parts[1], parts[2]
    out = _paint(key, _kind_color(kind), color)
    out += "  " + _paint(kind, DIM, color)
    out += "  " + _paint(status, STATUS_COLORS.get(status, ""), color)
    for part in parts[3:]:
        if part.startswith("["):
            out += "  " + _paint(part, BADGE_COLORS.get(part, DIM), color)
        else:
            out += "  " + _paint(part, DIM, color)
    return out


def colour_session_document(text: str, color: bool = True) -> str:
    """Colour the live detail document (``pase show <session>``).

    The title header, session name, section headings, snapshot labels and
    event kinds get colours; event text stays readable. Disabled under
    ``NO_COLOR`` or when stdout is not a TTY.
    """
    if not color:
        return text
    lines = text.splitlines()
    out: list[str] = []
    kind = ""
    for index, line in enumerate(lines):
        stripped = line.strip()
        if not stripped:
            out.append(line)
            continue
        if index == 0:
            parts = re.split(r"\s{2,}", stripped)
            kind = parts[1] if len(parts) > 1 else ""
            out.append(_header_line(line, True))
            continue
        if index == 1 and line.startswith("  "):
            out.append(
                line[: len(line) - len(line.lstrip())]
                + _paint(stripped, _kind_color(kind), True)
            )
            continue
        base = stripped
        tail = ""
        if base.startswith("Brief  ["):
            base, tail = base[:5], base[5:]
        if base in {"Why", "Last events", "Checkpoint", "Brief", "Git",
                    "Session"}:
            painted = _paint(base, BOLD + TITLE_COLOR, True)
            if tail:
                painted += "  " + _paint(
                    tail.strip(), BADGE_COLORS.get(tail.strip(), DIM), True
                )
            out.append(painted)
            continue
        match = re.match(
            r"^(\s*)(why|done|decisions|remaining|next|class|key|"
            r"transcript|tmux|pane):\s?(.*)$",
            line,
        )
        if match:
            indent, label, value = match.groups()
            out.append(
                indent + _paint(label + ":", DIM, True) + " " + value
            )
            continue
        match = re.match(
            r"^(\s*)(\d{2}:\d{2})\s+(you|assistant|tool):\s?(.*)$", line
        )
        if match:
            indent, stamp, label, value = match.groups()
            out.append(
                indent
                + _paint(stamp, DIM, True)
                + " "
                + _paint(label + ":", EVENT_COLORS.get(label, DIM), True)
                + " "
                + value
            )
            continue
        out.append(line)
    return "\n".join(out)


class SessionNotFound(LookupError):
    """``--session`` did not resolve to a tracked session."""


# --------------------------------------------------------------------------
# small formatting helpers
# --------------------------------------------------------------------------

def human_age(ts, now: float | None = None) -> str:
    """Match sessions-ls' age language (now / 12s / 3m / 2h / 4d)."""
    if not ts:
        return "?"
    now = now if now is not None else time.time()
    delta = max(0.0, float(now) - float(ts))
    if delta < 10:
        return "now"
    if delta < 60:
        return f"{int(delta)}s"
    if delta < 3600:
        return f"{int(delta / 60)}m"
    if delta < 86400:
        return f"{int(delta / 3600)}h"
    return f"{int(delta / 86400)}d"


def _truncate(text: str, width: int) -> str:
    text = " ".join((text or "").split())
    if len(text) <= width:
        return text
    return text[: max(0, width - 1)].rstrip() + "…"


def _clean(text, limit: int = LAST_LIMIT) -> str:
    return clean_text(text or "", limit)


def _project(cwd: str, project: str | None = None) -> str:
    project = (project or "").strip()
    if project:
        return project
    cwd = (cwd or "").rstrip("/")
    return os.path.basename(cwd) if cwd else ""


def _basename(cwd: str) -> str:
    return os.path.basename((cwd or "").rstrip("/"))


# --------------------------------------------------------------------------
# row assembly
# --------------------------------------------------------------------------

def _events(conn, key: str) -> dict:
    first = conn.execute(
        "SELECT * FROM events WHERE session_key=? AND kind='user' "
        "AND text<>'' ORDER BY id LIMIT 1",
        (key,),
    ).fetchone()
    last_assistant = conn.execute(
        "SELECT * FROM events WHERE session_key=? AND kind='assistant' "
        "AND text<>'' ORDER BY id DESC LIMIT 1",
        (key,),
    ).fetchone()
    last_tool = conn.execute(
        "SELECT * FROM events WHERE session_key=? AND kind='tool' "
        "AND text<>'' ORDER BY id DESC LIMIT 1",
        (key,),
    ).fetchone()
    recent = conn.execute(
        "SELECT * FROM events WHERE session_key=? "
        "AND kind IN ('user', 'assistant', 'tool') AND text<>'' "
        "ORDER BY id DESC LIMIT ?",
        (key, RECENT_EVENTS),
    ).fetchall()
    return {
        "first_user": first,
        "last_assistant": last_assistant,
        "last_tool": last_tool,
        "recent": list(reversed(recent)),
    }


def _event_age(event, fallback) -> str:
    ts = event["ts"] if event is not None else None
    return human_age(ts if ts else fallback)


def _checkpoint_snapshot(conn, work_item_id: str | None):
    if not work_item_id:
        return None
    item = conn.execute(
        "SELECT * FROM work_items WHERE id=?", (work_item_id,)
    ).fetchone()
    if item is None or (item["origin"] or "") != CHECKPOINT_ORIGIN:
        return None
    return db.latest_user_snapshot(conn, item["id"])


def _session_view(
    conn,
    now: float,
    *,
    key: str,
    kind: str,
    session_id: str,
    status: str,
    name: str,
    cwd: str,
    project: str,
    last_activity,
    tmux_target: str,
    tmux_pane: str,
    transcript_kind: str | None,
    transcript_path: str | None,
    work_item_id: str | None,
    git_cache: dict,
) -> dict:
    events = _events(conn, key)
    first_user = events["first_user"]
    last_assistant = events["last_assistant"]
    last_tool = events["last_tool"]

    checkpoint = _checkpoint_snapshot(conn, work_item_id)
    brief = db.get_brief(conn, key)
    checkpoint_next = (checkpoint["next_action"] or "").strip() if checkpoint else ""
    brief_next = (brief["next_action"] or "").strip() if brief is not None else ""

    why = _clean(first_user["text"], WHY_LIMIT) if first_user is not None else ""
    if not why and checkpoint is not None:
        why = _clean(checkpoint["why_goal"], WHY_LIMIT)
    if not why and brief is not None:
        why = _clean(brief["why_goal"], WHY_LIMIT)

    if status == "working":
        # During a turn, the most recent action is more useful than an older
        # assistant message: that is what is happening *now*.
        candidates = [e for e in (last_assistant, last_tool) if e is not None]
        last_event = max(
            candidates, key=lambda e: (e["id"], e["ts"] or 0)
        ) if candidates else None
    elif last_assistant is not None:
        # Awaiting/question/approval: the final assistant text is the summary.
        last_event = last_assistant
    else:
        last_event = last_tool
    if last_event is not None:
        last_label = (
            "assistant" if last_event["kind"] == "assistant" else "tool"
        )
        last_text = _clean(last_event["text"], LAST_LIMIT)
    else:
        last_label = ""
        last_text = ""
    last_age = _event_age(last_event, last_activity) if last_event else ""

    if checkpoint_next:
        next_action, next_source = checkpoint_next, "checkpoint"
    elif brief_next:
        next_action, next_source = brief_next, "brief"
    else:
        next_action, next_source = "", None

    latest_event = db.latest_event_id(conn, key)
    stale = bool(
        brief is not None and latest_event > int(brief["upto_event_id"] or 0)
    )
    badges: list[str] = []
    if checkpoint_next:
        badges.append("[checkpoint]")
    if brief is None:
        badges.append("[unanalyzed]")
    elif stale:
        badges.append("[stale]")
    else:
        badges.append("[analyzed]")

    cache_key = cwd or ""
    if cache_key not in git_cache:
        git_cache[cache_key] = gitinfo.collect(cwd or None)
    git = git_cache[cache_key]

    recent = []
    for event in events["recent"]:
        recent.append({
            "kind": event["kind"],
            "text": _clean(event["text"], 200),
            "age": _event_age(event, last_activity),
        })

    title = (name or "").strip() or _basename(cwd) or key
    return {
        "key": key,
        "kind": kind,
        "session_id": session_id,
        "status": status or "unknown",
        "name": (name or "").strip(),
        "title": title,
        "project": _project(cwd, project),
        "cwd": cwd or "",
        "age": human_age(last_activity, now),
        "last_activity": last_activity,
        "why": why,
        "last": {
            "label": last_label,
            "text": last_text,
            "age": last_age,
        },
        "next_action": next_action,
        "next_source": next_source,
        "git": git,
        "git_label": gitinfo.summary_line(git),
        "badges": badges,
        "checkpoint": bool(checkpoint_next),
        "analyzed": brief is not None,
        "stale": stale,
        "recent": recent,
        "tmux_target": tmux_target or "",
        "tmux_pane": tmux_pane or "",
        "transcript_kind": transcript_kind,
        "transcript_path": transcript_path,
        # Reuse the TUI selection/filter machinery without a second id scheme.
        "item": {"id": key},
    }


def _view_from_discovered(conn, ds, row, now: float, git_cache: dict) -> dict:
    return _session_view(
        conn, now,
        key=ds.key,
        kind=ds.kind,
        session_id=ds.session_id,
        status=ds.status,
        name=ds.name,
        cwd=ds.cwd or (row["cwd"] if row is not None else ""),
        project=(row["project"] if row is not None else "") or ds.project,
        last_activity=(
            ds.last_activity
            if ds.last_activity is not None
            else (row["last_activity"] if row is not None else None)
        ),
        tmux_target=ds.tmux_target or (row["tmux_target"] if row is not None else ""),
        tmux_pane=ds.tmux_pane or (row["tmux_pane"] if row is not None else ""),
        transcript_kind=(
            ds.transcript_kind
            if ds.transcript_kind is not None
            else (row["transcript_kind"] if row is not None else None)
        ),
        transcript_path=(
            ds.transcript_path
            if ds.transcript_path is not None
            else (row["transcript_path"] if row is not None else None)
        ),
        work_item_id=row["work_item_id"] if row is not None else None,
        git_cache=git_cache,
    )


def _view_from_row(conn, row, now: float, git_cache: dict) -> dict:
    return _session_view(
        conn, now,
        key=row["key"],
        kind=row["kind"],
        session_id=row["session_id"],
        status=row["status"],
        name=row["name"],
        cwd=row["cwd"] or "",
        project=row["project"] or "",
        last_activity=(
            row["last_activity"] if row["last_activity"] is not None
            else row["last_seen"]
        ),
        tmux_target=row["tmux_target"],
        tmux_pane=row["tmux_pane"],
        transcript_kind=row["transcript_kind"],
        transcript_path=row["transcript_path"],
        work_item_id=row["work_item_id"],
        git_cache=git_cache,
    )


def build(conn, cfg, now: float | None = None) -> dict:
    """The live list exactly as ``sessions-ls`` reports it.

    Discovery is authoritative (order, status, name, age). On failure, the DB's
    non-detached sessions are used so the view degrades instead of disappearing.
    """
    now = time.time() if now is None else now
    git_cache: dict = {}
    source = "sessions-ls"
    try:
        discovered = sessions_ls.discover(cfg)
    except Exception:
        discovered = None

    views: list[dict] = []
    if discovered is not None:
        for ds in discovered:
            row = conn.execute(
                "SELECT * FROM sessions WHERE key=?", (ds.key,)
            ).fetchone()
            views.append(_view_from_discovered(conn, ds, row, now, git_cache))
    else:
        source = "db"
        rows = conn.execute(
            "SELECT * FROM sessions WHERE detached=0 "
            "ORDER BY COALESCE(last_activity, last_seen, 0) DESC, key ASC"
        ).fetchall()
        for row in rows:
            views.append(_view_from_row(conn, row, now, git_cache))

    return {
        "generated_at": int(now),
        "source": source,
        "count": len(views),
        "sessions": views,
    }


def find(conn, cfg, ref: str, now: float | None = None) -> dict | None:
    """Return the live view for ``ref`` when it resolves to a session."""
    row = db.resolve_session(conn, ref)
    if row is None:
        return None
    now = time.time() if now is None else now
    return _view_from_row(conn, row, now, {})


# --------------------------------------------------------------------------
# rendering
# --------------------------------------------------------------------------

def render(views: dict) -> str:
    sessions = views.get("sessions") or []
    if not sessions:
        return (
            "No live sessions. Start an agent, then run `pase` again "
            "(or `pase sync`)."
        )

    kind_w = max(6, min(10, max(len(s["kind"]) for s in sessions)))
    project_w = max(
        6, min(16, max(len(s["project"] or "-") for s in sessions))
    )
    status_w = max(8, min(10, max(len(s["status"]) for s in sessions)))
    lines: list[str] = []
    for view in sessions:
        head = (
            f"{view['kind']:<{kind_w}}  "
            f"{(view['project'] or '-'):<{project_w}}  "
            f"{view['status']:<{status_w}}  "
            f"{view['age']:>4}  {view['title']}"
        )
        lines.append(head.rstrip())
        lines.append("  why: " + (_truncate(view["why"], 110) or "-"))
        last = view["last"]
        if last["label"]:
            last_line = f"{last['label']}: {_truncate(last['text'], 100)}"
            if last["age"]:
                last_line += f" ({last['age']})"
        else:
            last_line = "-"
        lines.append("  last: " + last_line)
        next_line = _truncate(view["next_action"], 100) or "-"
        if view["badges"]:
            next_line += "  " + " ".join(view["badges"])
        lines.append("  next: " + next_line)
        if view["git"].get("available"):
            lines.append("  git: " + view["git_label"])
    if any("[unanalyzed]" in v["badges"] for v in sessions):
        lines.append("")
        lines.append(
            "  fill next actions: open `pase tui` (automatic), run "
            "`pase analyze --pending`, or press r on a session"
        )
    return "\n".join(lines)


def public_view(view: dict) -> dict:
    out = dict(view)
    out.pop("item", None)
    return out


def views_json(views: dict) -> dict:
    return {
        "generated_at": views["generated_at"],
        "source": views["source"],
        "count": views["count"],
        "sessions": [public_view(view) for view in views["sessions"]],
    }


def render_session_show(
    conn, cfg, session, now: float | None = None, limit: int = 12
) -> str:
    """Full expansion for one tracked session (``pase show <session>``)."""
    now = time.time() if now is None else now
    row = session
    view = _view_from_row(conn, row, now, {})
    checkpoint = _checkpoint_snapshot(conn, row["work_item_id"])
    brief = db.get_brief(conn, row["key"])

    lines = [
        f"{view['key']}  {view['kind']}  {view['status']}  {view['age']}"
        f"  {view['project'] or '-'}"
    ]
    if view["badges"]:
        lines[0] += "  " + " ".join(view["badges"])
    lines.append(f"  {view['title']}")
    lines.append("")
    lines.append("Why")
    lines.append(f"  {view['why'] or '(unknown)'}")
    lines.append("")
    lines.append("Last events")
    events = conn.execute(
        "SELECT * FROM events WHERE session_key=? "
        "AND kind IN ('user', 'assistant', 'tool') AND text<>'' "
        "ORDER BY id DESC LIMIT ?",
        (row["key"], max(1, limit)),
    ).fetchall()
    if not events:
        lines.append("  (no stored events yet — run `pase sync`)")
    for event in reversed(events):
        stamp = ""
        if event["ts"]:
            stamp = time.strftime("%H:%M", time.localtime(event["ts"])) + " "
        label = "you" if event["kind"] == "user" else event["kind"]
        lines.append(f"  {stamp}{label}: {_truncate(_clean(event['text'], 220), 160)}")

    if checkpoint is not None:
        lines.append("")
        lines.append("Checkpoint")
        lines.extend(_snapshot_lines(checkpoint))
    if brief is not None:
        lines.append("")
        lines.append("Brief" + ("  [stale]" if view["stale"] else ""))
        lines.extend(_snapshot_lines(brief))

    lines.append("")
    lines.append("Git")
    lines.append(f"  {gitinfo.summary_line(view['git'])}")
    for line in (view["git"].get("status_short") or "").splitlines()[:8]:
        lines.append(f"    {line}")

    lines.append("")
    lines.append("Session")
    lines.append(f"  key: {view['key']}")
    if view["transcript_path"]:
        lines.append(f"  transcript: {view['transcript_path']}")
    if view["tmux_target"]:
        lines.append(
            f"  tmux: tmux switch-client -t {view['tmux_target']}"
        )
    if view["tmux_pane"]:
        lines.append(f"  pane: {view['tmux_pane']}")
    return "\n".join(lines)


def _snapshot_lines(snapshot) -> list[str]:
    lines = [f"  why: {_truncate(_clean(snapshot['why_goal'], 300), 160) or '-'}"]
    for label, key in (
        ("done", "done"),
        ("decisions", "decisions"),
        ("remaining", "remaining"),
        ("next", "next_action"),
    ):
        value = _truncate(_clean(snapshot[key], 400), 160) or "-"
        lines.append(f"  {label}: {value}")
    if snapshot["classification"]:
        lines.append(f"  class: {snapshot['classification']}")
    return lines


# --------------------------------------------------------------------------
# analysis selection / brief cache
# --------------------------------------------------------------------------

def select_sessions(conn, session_ref: str | None = None,
                    include_all: bool = False) -> tuple[list, list[str]]:
    """Return ``(sessions, skipped_keys)`` for ``pase analyze``.

    Default: live (not detached) sessions whose status asks for attention.
    ``include_all`` adds ``working``. ``session_ref`` selects exactly one
    tracked session, live or detached. Rows without a ``session_id`` are
    returned as skipped so the caller can warn about them.
    """
    if session_ref:
        row = db.resolve_session(conn, session_ref)
        if row is None:
            raise SessionNotFound(session_ref)
        candidates = [row]
    elif include_all:
        candidates = conn.execute(
            "SELECT * FROM sessions WHERE detached=0 "
            "ORDER BY COALESCE(last_activity, last_seen, 0) DESC, key ASC"
        ).fetchall()
    else:
        placeholders = ",".join("?" for _ in ATTENTION_STATUSES)
        candidates = conn.execute(
            "SELECT * FROM sessions WHERE detached=0 "
            f"AND status IN ({placeholders}) "
            "ORDER BY COALESCE(last_activity, last_seen, 0) DESC, key ASC",
            ATTENTION_STATUSES,
        ).fetchall()

    selected: list = []
    skipped: list[str] = []
    for row in candidates:
        if not (row["session_id"] or "").strip():
            skipped.append(row["key"])
            continue
        selected.append(row)
    return selected, skipped


PENDING_ORDER = "ORDER BY COALESCE(s.last_activity, s.last_seen, 0) DESC, s.key ASC"


def pending_sessions(conn, cfg) -> list:
    """Live sessions that need a brief right now.

    A session is pending when it is live (``detached=0``) and either:

    * it has no ``session_briefs`` row (a ``working`` session is included only
      when ``[live] auto_analyze_working`` is true; it is analyzed once), or
    * its brief is stale (the latest stored event is newer than the brief's
      ``upto_event_id``) and the session is **not** working. A working session
      is never re-analyzed while it keeps producing events; it is picked up when
      it stops.

    Sessions without a ``session_id`` cannot be read and are skipped. Detached
    sessions are not "live" and never enter the automatic set.
    """
    include_working = getattr(cfg, "live_auto_analyze_working", True)
    rows = conn.execute(
        "SELECT s.*, b.session_key AS brief_key, "
        "b.upto_event_id AS brief_upto, "
        "COALESCE((SELECT MAX(e.id) FROM events e "
        "          WHERE e.session_key=s.key), 0) AS max_event "
        "FROM sessions s LEFT JOIN session_briefs b ON b.session_key=s.key "
        "WHERE s.detached=0 AND TRIM(COALESCE(s.session_id, ''))<>'' "
        + PENDING_ORDER
    ).fetchall()

    pending: list = []
    for row in rows:
        working = (row["status"] or "") == "working"
        if row["brief_key"] is None:
            if working and not include_working:
                continue
            pending.append(row)
            continue
        if int(row["max_event"] or 0) <= int(row["brief_upto"] or 0):
            continue
        if working:
            continue
        pending.append(row)
    return pending


class BriefLock(sync.SyncLock):
    """The shared ``<state.db>.brief.lock`` for every automatic analyzer."""

    def __init__(self, cfg):
        db_path = Path(cfg.db_path).expanduser()
        super().__init__(
            db_path.with_name(db_path.name + ".brief.lock"),
            label="analysis",
        )


def analyze_pending(
    conn,
    cfg,
    analyzer=None,
    stop_event: threading.Event | None = None,
    progress=None,
    log=None,
) -> dict:
    """Analyze the pending live sessions once, sequentially, under the lock.

    ``analyzer`` defaults to :func:`analysis.analyze_session`; tests inject a
    fake so no model is called. Each successful snapshot is written to
    ``session_briefs`` — this path never creates a work item or a snapshot row.

    Returns a small report with ``total``, ``done``, ``failed``, ``written``,
    ``results`` and, when the backend goes away mid-run, ``error`` +
    ``backend_unavailable`` (processing stops instead of retrying).
    """
    analyzer = analyzer or analysis.analyze_session
    log = log or (lambda *_: None)
    report = {
        "total": 0,
        "done": 0,
        "failed": 0,
        "written": [],
        "results": [],
        "error": None,
        "backend_unavailable": False,
        "stopped": False,
    }
    with BriefLock(cfg):
        sessions = pending_sessions(conn, cfg)
        report["total"] = len(sessions)
        if not sessions:
            return report
        try:
            analysis.preflight(cfg)
        except analysis.LLMUnavailable as exc:
            report["error"] = str(exc)
            report["backend_unavailable"] = True
            return report

        for session in sessions:
            if stop_event is not None and stop_event.is_set():
                report["stopped"] = True
                break
            key = session["key"]
            try:
                snapshot = analyzer(conn, cfg, session)
            except analysis.LLMUnavailable as exc:
                # The backend went away: leave the remaining briefs untouched
                # and stop. A later run (or the next TUI session) retries once.
                report["error"] = f"{key}: {exc}"
                report["backend_unavailable"] = True
                log(f"analysis stopped ({key}): {exc}")
                break
            except analysis.LLMInvalid as exc:
                # One session's model reply was unusable; the endpoint is still
                # there, so keep going with the rest of the batch.
                report["failed"] += 1
                report["results"].append(
                    {"key": key, "session": session, "snapshot": None,
                     "error": str(exc)}
                )
                log(f"analysis failed ({key}): {exc}")
                report["done"] += 1
                if progress is not None:
                    progress(report["done"], report["total"], key, False)
                continue
            except Exception as exc:  # one broken session never stops the rest
                report["failed"] += 1
                report["error"] = report["error"] or f"{key}: {exc}"
                report["results"].append(
                    {"key": key, "session": session, "snapshot": None,
                     "error": f"unexpected: {exc}"}
                )
                log(f"analysis failed ({key}): {exc}")
                report["done"] += 1
                if progress is not None:
                    progress(report["done"], report["total"], key, False)
                continue

            cache_brief(conn, session, snapshot)
            report["written"].append(key)
            report["results"].append(
                {"key": key, "session": session, "snapshot": snapshot,
                 "error": None}
            )
            report["done"] += 1
            if progress is not None:
                progress(report["done"], report["total"], key, True)
    return report


class BriefWorker:
    """Daemon thread that fills briefs while the TUI keeps drawing.

    It owns its SQLite connection (SQLite connections are not shared between
    threads) and takes the same ``BriefLock`` as ``pase analyze --pending``.
    The main loop polls :meth:`snapshot`; a new item in ``written`` tells it to
    refresh the live view. :meth:`stop` asks it to finish the current call and
    exit; it is a daemon, so quitting never waits on a slow backend.
    """

    def __init__(self, cfg, analyzer=None, progress=None, log=None):
        self.cfg = cfg
        self.analyzer = analyzer
        self.progress_cb = progress
        self.log = log
        self._stop = threading.Event()
        self._lock = threading.Lock()
        self.thread: threading.Thread | None = None
        self.state = "idle"       # idle | running | done | error | locked
        self.total = 0
        self.done = 0
        self.current = ""
        self.error = ""
        self.written: list[str] = []

    # -- lifecycle -----------------------------------------------------
    def start(self) -> "BriefWorker":
        if self.thread is None:
            self.thread = threading.Thread(
                target=self._run, name="pase-brief", daemon=True
            )
            self.thread.start()
        return self

    def stop(self) -> None:
        self._stop.set()

    def wait(self, timeout: float | None = None) -> None:
        if self.thread is not None:
            self.thread.join(timeout)

    def active(self) -> bool:
        return self.thread is not None and self.thread.is_alive()

    # -- shared progress ----------------------------------------------
    def snapshot(self) -> dict:
        with self._lock:
            return {
                "state": self.state,
                "total": self.total,
                "done": self.done,
                "current": self.current,
                "error": self.error,
                "written": len(self.written),
            }

    def short_status(self) -> str:
        snap = self.snapshot()
        if snap["state"] == "running":
            suffix = f" · {snap['current']}" if snap["current"] else ""
            return f"analyzing {snap['done']}/{snap['total']}{suffix}"
        if snap["state"] == "locked":
            return "analysis skipped (another analyzer is running)"
        if snap["state"] == "error":
            return f"analysis stopped: {snap['error']}"
        return ""

    def _set(self, **changes) -> None:
        with self._lock:
            for key, value in changes.items():
                setattr(self, key, value)

    def _progress(self, done: int, total: int, key: str,
                  written: bool = False) -> None:
        with self._lock:
            self.done = done
            self.total = total
            self.current = key
            if written:
                self.written.append(key)
        if self.progress_cb is not None:
            try:
                self.progress_cb(done, total, key, written)
            except Exception:
                pass

    # -- the thread ----------------------------------------------------
    def _run(self) -> None:
        conn = None
        try:
            self._set(state="running")
            try:
                conn = db.open_db(self.cfg.db_path)
            except Exception as exc:
                self._set(state="error", error=f"cannot open state DB: {exc}")
                return
            try:
                report = analyze_pending(
                    conn,
                    self.cfg,
                    analyzer=self.analyzer,
                    stop_event=self._stop,
                    progress=self._progress,
                    log=self.log,
                )
            except sync.LockHeld:
                self._set(state="locked")
                return
            except Exception as exc:
                self._set(state="error", error=str(exc))
                return
            self._set(
                total=int(report.get("total") or 0),
                done=int(report.get("done") or 0),
                current="",
            )
            if report.get("backend_unavailable"):
                self._set(state="error", error=report.get("error") or "backend unavailable")
            else:
                self._set(state="done")
        finally:
            if conn is not None:
                try:
                    conn.close()
                except Exception:
                    pass


def cache_brief(conn, session, snapshot, now_ts: int | None = None) -> str:
    """Cache the LLM brief for one session.

    This is the only persistence ``pase analyze`` performs. It never creates a
    work item and never overwrites a checkpoint snapshot: the live view simply
    prefers a user checkpoint's next action over the cached brief.
    """
    snapshot.source = SOURCE_LLM
    db.save_brief(conn, session["key"], snapshot, now_ts)
    return session["key"]


def report_payload(
    session,
    snapshot=None,
    saved_item: str | None = None,
    error: str | None = None,
    cached: bool = False,
) -> dict:
    """The stable plain/JSON shape for one analyzed session."""
    payload = {
        "key": session["key"],
        "project": _project(session["cwd"], session["project"]),
        "status": session["status"] or "unknown",
        "why": "",
        "done": "",
        "decisions": "",
        "remaining": "",
        "next_action": "",
        "classification": "",
        "unclear": False,
        "saved_item": saved_item,
        "cached": cached,
    }
    if error is not None:
        payload["error"] = error
        return payload
    if snapshot is not None:
        payload.update({
            "why": snapshot.why_goal,
            "done": snapshot.done,
            "decisions": snapshot.decisions,
            "remaining": snapshot.remaining,
            "next_action": snapshot.next_action,
            "classification": snapshot.classification,
            "unclear": bool(snapshot.unclear),
        })
    return payload


def render_result(payload: dict) -> str:
    lines = [
        f"{payload['key']}  {payload['project'] or '-'}  {payload['status']}"
    ]
    if payload.get("error"):
        lines.append(f"  error: {payload['error']}")
        return "\n".join(lines)
    lines.extend([
        f"  why: {payload['why'] or '-'}",
        f"  done: {payload['done'] or '-'}",
        f"  decisions: {payload['decisions'] or '-'}",
        f"  remaining: {payload['remaining'] or '-'}",
        f"  next: {payload['next_action'] or '-'}",
        "  class: " + (payload["classification"] or "-")
        + ("  [unclear]" if payload["unclear"] else ""),
    ])
    if payload.get("cached"):
        lines.append("  cached: session brief")
    if payload.get("saved_item"):
        lines.append(f"  saved: {payload['saved_item']}")
    return "\n".join(lines)
