"""Inbox prioritization, rendering, and the resume briefing."""

from __future__ import annotations

import json
import shutil
import subprocess
import time

from . import db, gitinfo
from .models import (
    ATTENTION_STATUSES,
    CLASSIFICATION_RANK,
    DEFAULT_CLASSIFICATION,
    ITEM_ACTIVE,
    SOURCE_LLM,
)

MAX_ROWS = 30


def human_age(ts, now: float | None = None) -> str:
    if not ts:
        return "?"
    now = now if now is not None else time.time()
    seconds = max(0, int(now - float(ts)))
    if seconds < 60:
        return "now"
    if seconds < 3600:
        return f"{seconds // 60}m"
    if seconds < 86400:
        return f"{seconds // 3600}h"
    return f"{seconds // 86400}d"


def parse_duration(text: str) -> int:
    """Parse ``30m``, ``2h``, ``1d``, ``1d2h`` or a bare number of hours."""
    import re

    text = (text or "").strip().lower()
    if not text:
        raise ValueError("empty duration")
    if text.isdigit():
        return int(text) * 3600
    total = 0
    consumed = 0
    for match in re.finditer(r"(\d+)\s*([smhdw])", text):
        value = int(match.group(1))
        unit = match.group(2)
        total += value * {"s": 1, "m": 60, "h": 3600, "d": 86400, "w": 604800}[unit]
        consumed += match.end() - match.start()
    if total <= 0 or consumed < len(text.replace(" ", "")):
        raise ValueError(f"invalid duration: {text!r} (use 30m, 2h or 1d)")
    return total


def effective_why(item, snapshot) -> str:
    if item is not None and (item["why_goal"] or "").strip():
        return item["why_goal"].strip()
    if snapshot is not None:
        return (snapshot["why_goal"] or "").strip()
    return ""


def _git_of(snapshot) -> dict:
    if snapshot is None:
        return {}
    try:
        data = json.loads(snapshot["git_json"] or "{}")
    except (TypeError, ValueError):
        return {}
    return data if isinstance(data, dict) else {}


def build_view(conn, item, now: float) -> dict | None:
    sessions = db.item_sessions(conn, item["id"])
    if not sessions:
        return None
    snapshot = db.latest_snapshot(conn, item["id"])
    why = effective_why(item, snapshot)
    git = _git_of(snapshot)
    last_activity = max(
        int(s["last_activity"] or s["last_seen"] or 0) for s in sessions
    )
    statuses = [s["status"] or "unknown" for s in sessions]
    detached = [bool(s["detached"]) for s in sessions]
    project = next((s["project"] for s in sessions if s["project"]), "")
    classification = (
        snapshot["classification"] if snapshot is not None else DEFAULT_CLASSIFICATION
    )
    return {
        "item": item,
        "sessions": sessions,
        "snapshot": snapshot,
        "why": why,
        "classification": classification,
        "rank": CLASSIFICATION_RANK.get(classification, 3),
        "source": snapshot["source"] if snapshot is not None else None,
        "unanalyzed": snapshot is None or snapshot["source"] != SOURCE_LLM,
        "project": project,
        "last_activity": last_activity,
        "age": human_age(last_activity, now),
        "statuses": statuses,
        "detached": detached,
        "dirty": bool(git.get("dirty")),
        "git": git,
        "next_action": (snapshot["next_action"] if snapshot is not None else ""),
        "unclear": bool(snapshot["unclear"]) if snapshot is not None else False,
        "note": item["note"] or "",
    }


def list_views(conn, cfg, now: float | None = None, include_closed: bool = False) -> list[dict]:
    now = now if now is not None else time.time()
    sql = "SELECT * FROM work_items"
    rows = conn.execute(sql).fetchall()
    views: list[dict] = []
    for item in rows:
        if not include_closed:
            if item["status"] != ITEM_ACTIVE or item["merged_into"]:
                continue
            if item["snoozed_until"] and int(item["snoozed_until"]) > int(now):
                continue
        view = build_view(conn, item, now)
        if view is None:
            continue
        if not include_closed:
            # Never render a blank row: without a snapshot an item is only
            # interesting when it is actually awaiting the user.
            if view["snapshot"] is None and not any(
                status in ATTENTION_STATUSES for status in view["statuses"]
            ):
                continue
            live = [s for s, det in zip(view["sessions"], view["detached"]) if not det]
            if cfg.hide_working and live and all(
                s["status"] == "working" for s in live
            ):
                continue
        views.append(view)

    views.sort(key=lambda v: (v["rank"], 0 if v["dirty"] else 1,
                              -v["last_activity"]))
    return views


def _truncate(text: str, width: int) -> str:
    text = " ".join((text or "").split())
    if len(text) <= width:
        return text
    return text[: max(0, width - 1)].rstrip() + "…"


def render_inbox(conn, cfg, now: float | None = None) -> str:
    now = now if now is not None else time.time()
    views = list_views(conn, cfg, now)
    lines: list[str] = []
    if not views:
        lines.append("Nothing needs attention.")
        lines.append("")
        lines.append("PASE keeps tracking sessions in the background;")
        lines.append("`pase sync` reconciles now, `pase --help` lists commands.")
        return "\n".join(lines)

    width_id = max(len(v["item"]["id"]) for v in views)
    for view in views[:MAX_ROWS]:
        badge = "  [unanalyzed]" if view["unanalyzed"] else ""
        head = (
            f"{view['item']['id']:<{width_id}}  {view['project'] or '-':<18}  "
            f"{view['age']:>4}{badge}"
        )
        lines.append(head)
        why = view["why"] or "(no goal captured yet)"
        if view["unclear"]:
            why += "  [unclear]"
        lines.append(f"  why:  {_truncate(why, 88)}")
        if view["next_action"]:
            lines.append(f"  next: {_truncate(view['next_action'], 88)}")
    if len(views) > MAX_ROWS:
        lines.append(f"… {len(views) - MAX_ROWS} more items")
    return "\n".join(lines)


def render_show(conn, item_id: str, cfg, now: float | None = None,
                live_git: bool = True) -> str:
    item = db.resolve_item(conn, item_id)
    if item is None:
        return f"no such work item: {item_id}"
    now = now if now is not None else time.time()
    view = build_view(conn, item, now)
    if view is None:
        return f"{item['id']}: no sessions attached"

    lines = [f"{item['id']}  {item['status']}"
             + (f"  → merged into {item['merged_into']}" if item["merged_into"] else "")]
    if item["snoozed_until"]:
        lines.append(f"snoozed until {time.strftime('%Y-%m-%d %H:%M', time.localtime(item['snoozed_until']))}")
    lines.append("")
    lines.append("Why & Goal")
    lines.append(
        f"  {view['why'] or '(unknown)'}"
        + ("  [unclear]" if view["unclear"] else "")
    )
    lines.append("")
    lines.append("Status")
    lines.append(
        f"  {_status_line(view)} · {view['classification']}"
        f" · {view['source'] or 'no snapshot'}"
        + (" · [unanalyzed]" if view["unanalyzed"] else "")
    )
    snap = view["snapshot"]
    lines.extend(_snapshot_lines(snap))
    if view["note"]:
        lines.append("")
        lines.append("Notes")
        for line in view["note"].splitlines():
            lines.append(f"  {line}")

    lines.append("")
    lines.append("Sessions")
    for session in view["sessions"]:
        flag = " (detached)" if session["detached"] else ""
        lines.append(
            f"  {session['key']}  {session['status'] or 'unknown'}{flag}"
            f"  {session['tmux_target'] or ''}".rstrip()
        )
        if session["transcript_path"]:
            lines.append(f"    transcript: {session['transcript_path']}")
        if session["issue"]:
            lines.append(f"    issue: {session['issue']}")

    lines.append("")
    lines.append("Git")
    if live_git:
        seen_cwds: set[str] = set()
        for session in view["sessions"][:3]:
            cwd = session["cwd"] or ""
            if not cwd or cwd in seen_cwds:
                continue
            seen_cwds.add(cwd)
            info = gitinfo.collect(cwd)
            lines.append(f"  {cwd}: {gitinfo.summary_line(info)}")
            for line in (info.get("status_short") or "").splitlines()[:8]:
                lines.append(f"    {line}")
        if not seen_cwds:
            lines.append("  (no working directory)")
    else:
        lines.append(f"  {gitinfo.summary_line(view['git'])}")
    return "\n".join(lines)


def _snapshot_lines(snapshot) -> list[str]:
    if snapshot is None:
        return ["", "Done", "  (not analyzed yet)", "", "Next action", "  (unknown)"]
    lines = ["", "Done"]
    lines.extend(_bullets(snapshot["done"]))
    lines.append("")
    lines.append("Decisions")
    lines.extend(_bullets(snapshot["decisions"]))
    lines.append("")
    lines.append("Remaining")
    lines.extend(_bullets(snapshot["remaining"]))
    lines.append("")
    lines.append("Next action")
    lines.append(f"  {snapshot['next_action'] or '(unknown)'}")
    return lines


def _bullets(text: str) -> list[str]:
    text = (text or "").strip()
    if not text:
        return ["  (none recorded)"]
    return [f"  {line.strip()}" for line in text.splitlines() if line.strip()]


def _status_line(view: dict) -> str:
    statuses = view["statuses"]
    if not statuses:
        return "unknown"
    parts = []
    for status in dict.fromkeys(statuses):
        count = statuses.count(status)
        parts.append(status if count == 1 else f"{status}×{count}")
    if any(view["detached"]):
        parts.append("detached")
    return " + ".join(parts)


def continuation_prompt(view: dict) -> str:
    snap = view["snapshot"]
    fields = {
        "why_goal": view["why"],
        "done": snap["done"] if snap else "",
        "decisions": snap["decisions"] if snap else "",
        "remaining": snap["remaining"] if snap else "",
        "next_action": snap["next_action"] if snap else "",
    }
    session = view["sessions"][0] if view["sessions"] else None
    lines = [
        "We are resuming a coding session captured by PASE.",
        "",
        f"Project: {view['project'] or '(unknown)'}",
        f"Why & goal: {fields['why_goal'] or '(unknown)'}",
        f"Done: {fields['done'] or '(unknown)'}",
        f"Decisions: {fields['decisions'] or '(none recorded)'}",
        f"Remaining: {fields['remaining'] or '(unknown)'}",
        f"Next action: {fields['next_action'] or '(decide from the repo state)'}",
    ]
    if session is not None:
        lines.append(f"Previous session: {session['key']}")
    lines.extend([
        "",
        "Continue from the next action. Verify the repository state first; do "
        "not redo work listed as done and do not commit or push without asking.",
    ])
    return "\n".join(lines)


def render_resume(conn, item_id: str, cfg, now: float | None = None) -> str:
    item = db.resolve_item(conn, item_id)
    if item is None:
        return f"no such work item: {item_id}"
    now = now if now is not None else time.time()
    view = build_view(conn, item, now)
    if view is None:
        return f"{item['id']}: no sessions attached"

    lines = [f"PASE resume · {item['id']} · {view['project'] or '-'}", ""]
    lines.append("Why & Goal")
    lines.append(
        f"  {view['why'] or '(unknown)'}"
        + ("  [unclear]" if view["unclear"] else "")
    )
    lines.append("")
    lines.append("Status")
    lines.append(
        f"  {_status_line(view)} · {view['classification']}"
        + (" · [unanalyzed]" if view["unanalyzed"] else "")
    )
    snap = view["snapshot"]
    for label, key in (("Done", "done"), ("Decisions", "decisions"),
                       ("Remaining", "remaining")):
        lines.append("")
        lines.append(label)
        lines.extend(_bullets(snap[key] if snap is not None else ""))
    lines.append("")
    lines.append("Next action")
    lines.append(f"  {snap['next_action'] if snap is not None and snap['next_action'] else '(unknown)'}")
    lines.append("")
    lines.append("Sessions")
    for session in view["sessions"]:
        flag = " (detached)" if session["detached"] else ""
        lines.append(f"  {session['key']}  {session['status'] or 'unknown'}{flag}")
        if session["transcript_path"]:
            lines.append(f"    {session['transcript_path']}")
        if session["tmux_target"] and not session["detached"]:
            lines.append(f"    tmux switch-client -t {session['tmux_target']}")
    lines.append("")
    lines.append("Continuation prompt")
    lines.append("  " + "-" * 60)
    for line in continuation_prompt(view).splitlines():
        lines.append(f"  {line}")
    lines.append("  " + "-" * 60)
    return "\n".join(lines)


def copy_text(text: str) -> tuple[bool, str]:
    candidates = [
        ("pbcopy",),
        ("wl-copy",),
        ("xclip", "-selection", "clipboard"),
        ("xsel", "--clipboard", "--input"),
    ]
    for command in candidates:
        if shutil.which(command[0]) is None:
            continue
        try:
            proc = subprocess.run(
                list(command), input=text.encode("utf-8"),
                capture_output=True, timeout=5,
            )
        except (OSError, subprocess.SubprocessError):
            continue
        if proc.returncode == 0:
            return True, f"copied with {command[0]}"
    return False, "no clipboard tool found (pbcopy/wl-copy/xclip/xsel)"
