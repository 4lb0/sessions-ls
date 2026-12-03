"""Explicit analysis of currently open sessions (``pase analyze``).

This is deliberately separate from the checkpoint path and from ``sync``:
nothing here runs automatically, nothing here touches checkpointed items, and
the model is only called once a session has actually been selected.

Selection is read from the state DB (which the pre-command sync keeps fresh),
never from a live ``sessions-ls`` call of its own.
"""

from __future__ import annotations

import os

from . import analysis, db
from .models import ATTENTION_STATUSES, SOURCE_LLM

ANALYSIS_ORIGIN = "analysis"
CHECKPOINT_ORIGIN = "checkpoint"
LEGACY_ORIGIN = "session"


class SessionNotFound(LookupError):
    """``--session`` did not resolve to a tracked session."""


def _project(session) -> str:
    project = (session["project"] or "").strip()
    if project:
        return project
    cwd = (session["cwd"] or "").rstrip("/")
    return os.path.basename(cwd) if cwd else ""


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


def save_snapshot(conn, session, snapshot, now_ts: int | None = None
                  ) -> tuple[str | None, str | None]:
    """Persist a live-analysis snapshot.

    Returns ``(item_id, note)``. A checkpointed item is never overwritten: its
    snapshot is the user's authoritative intent. An existing analysis item is
    appended to; any other (or no) attachment gets a fresh ``analysis`` item.
    """
    snapshot.source = SOURCE_LLM

    item = None
    if session["work_item_id"]:
        item = conn.execute(
            "SELECT * FROM work_items WHERE id=?", (session["work_item_id"],)
        ).fetchone()

    if item is not None and (item["origin"] or "") == CHECKPOINT_ORIGIN:
        return None, (
            f"attached to checkpointed item {item['id']}; "
            "not overwriting (checkpoints are authoritative)"
        )

    if (item is not None
            and (item["origin"] or "") == ANALYSIS_ORIGIN
            and item["status"] == "active"
            and not item["merged_into"]):
        analysis.insert_snapshot(
            conn, item["id"], session["key"], snapshot, now_ts
        )
        return item["id"], None

    item_id = db.create_work_item(
        conn,
        why_goal=snapshot.why_goal[:500],
        now_ts=now_ts,
        origin=ANALYSIS_ORIGIN,
        cwd=session["cwd"] or None,
        project=_project(session) or None,
    )
    conn.execute(
        "UPDATE sessions SET work_item_id=?, updated_at=? WHERE key=?",
        (item_id, db.now(), session["key"]),
    )
    conn.commit()
    analysis.insert_snapshot(conn, item_id, session["key"], snapshot, now_ts)
    return item_id, None


def report_payload(session, snapshot=None, saved_item: str | None = None,
                   error: str | None = None) -> dict:
    """The stable plain/JSON shape for one analyzed session."""
    payload = {
        "key": session["key"],
        "project": _project(session),
        "status": session["status"] or "unknown",
        "why": "",
        "done": "",
        "decisions": "",
        "remaining": "",
        "next_action": "",
        "classification": "",
        "unclear": False,
        "saved_item": saved_item,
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
    if payload.get("saved_item"):
        lines.append(f"  saved: {payload['saved_item']}")
    return "\n".join(lines)
