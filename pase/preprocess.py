"""Deterministic transcript pre-processor.

Raw history never reaches the model. This module turns stored events into a
small, bounded digest of user prompts, assistant prose and one-line tool
summaries. It is deterministic, so it is also useful without an LLM.
"""

from __future__ import annotations

from .readers.base import ANSI_RE, clean_text

PER_KIND_LIMIT = {
    "user": 900,
    "assistant": 700,
    "tool": 180,
    "compact": 500,
    "system": 300,
}

LABELS = {
    "user": "user",
    "assistant": "assistant",
    "tool": "tool",
    "compact": "compaction",
    "system": "system",
}

BOILERPLATE_MARKERS = (
    "<local-command-stdout>",
    "<command-name>",
    "Caveat: The messages below were generated",
)


def _get(row, key: str, default=None):
    try:
        return row[key]
    except (KeyError, IndexError, TypeError):
        return getattr(row, key, default)


def normalize_events(events, max_chars: int = 12000) -> list[tuple[str, str]]:
    """Return ``[(label, text)]`` with duplicates and payloads removed."""
    out: list[tuple[str, str]] = []
    seen: set[str] = set()
    for row in events:
        kind = str(_get(row, "kind", "") or "")
        if kind not in PER_KIND_LIMIT:
            continue
        text = clean_text(_get(row, "text", "") or "", PER_KIND_LIMIT[kind])
        if not text:
            continue
        if kind in ("assistant", "system") and any(
            marker in text for marker in BOILERPLATE_MARKERS
        ):
            continue
        key = text.casefold()
        if len(key) > 40 and key in seen:
            continue
        seen.add(key)
        out.append((LABELS[kind], text))
    return out


def build_digest(events, max_chars: int = 12000) -> str:
    """Build a bounded digest, keeping the first prompt and the recent tail."""
    entries = normalize_events(events, max_chars)
    if not entries:
        return "(no transcript content available)"

    rendered = [f"[{label}] {text}" for label, text in entries]
    full = "\n".join(rendered)
    if len(full) <= max_chars:
        return full

    # Always keep the first user prompt: it carries the original intent.
    first_user = next(
        (i for i, (label, _) in enumerate(entries) if label == "user"), None
    )
    head_index = first_user if first_user is not None else 0
    head = rendered[head_index]
    head_budget = max(200, min(1500, max_chars // 3))
    if len(head) > head_budget:
        head = head[: head_budget - 1].rstrip() + "…"

    marker = "[… earlier events omitted …]"
    tail_budget = max(0, max_chars - len(head) - len(marker) - 2)
    tail: list[str] = []
    used = 0
    for index in range(len(rendered) - 1, -1, -1):
        if index == head_index:
            continue
        line = rendered[index]
        cost = len(line) + 1
        if used + cost > tail_budget:
            break
        tail.append(line)
        used += cost
    tail.reverse()

    if not tail:
        return (head + "\n" + marker)[:max_chars]
    output = head + "\n" + marker + "\n" + "\n".join(tail)
    if len(output) > max_chars:
        output = output[:max_chars]
    return output


def first_user_prompt(events) -> str:
    for row in events:
        if str(_get(row, "kind", "") or "") == "user":
            text = clean_text(_get(row, "text", "") or "", 500)
            if text:
                return text
    return ""


def latest_user_prompt(events) -> str:
    latest = ""
    for row in events:
        if str(_get(row, "kind", "") or "") == "user":
            text = clean_text(_get(row, "text", "") or "", 500)
            if text:
                latest = text
    return latest


def latest_assistant_text(events) -> str:
    latest = ""
    for row in events:
        if str(_get(row, "kind", "") or "") == "assistant":
            text = clean_text(_get(row, "text", "") or "", 500)
            if text:
                latest = text
    return latest
