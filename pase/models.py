"""Small data types shared by every PASE module."""

from __future__ import annotations

from dataclasses import dataclass, field

# Statuses reported by sessions-ls.
LIVE_STATUSES = ("working", "awaiting", "question", "approval", "unknown")
# Statuses that mean "the agent is not busy, look at this".
ATTENTION_STATUSES = ("awaiting", "question", "approval", "unknown")

# The six classifications from the spec.
CLASSIFICATIONS = (
    "awaiting_validation",
    "incomplete",
    "needs_decision",
    "exploratory",
    "no_clear_next_step",
    "likely_complete",
)
DEFAULT_CLASSIFICATION = "no_clear_next_step"

# Lower is more urgent.
CLASSIFICATION_RANK = {
    "incomplete": 0,
    "needs_decision": 0,
    "awaiting_validation": 1,
    "exploratory": 2,
    "no_clear_next_step": 3,
    "likely_complete": 4,
}

# Snapshot sources.
SOURCE_LLM = "llm"
SOURCE_DETERMINISTIC = "deterministic"
SOURCE_USER = "user"

# Work item lifecycle.
ITEM_ACTIVE = "active"
ITEM_DONE = "done"
ITEM_DISMISSED = "dismissed"


@dataclass
class DiscoveredSession:
    """A row produced by the sessions-ls adapter."""

    kind: str
    session_id: str
    status: str = "unknown"
    name: str = ""
    cwd: str = ""
    last_activity: float | None = None
    confirmed: bool = True
    tmux_target: str = ""
    tmux_pane: str = ""
    transcript_kind: str | None = None
    transcript_path: str | None = None

    @property
    def key(self) -> str:
        return f"{self.kind}:{self.session_id}"

    @property
    def project(self) -> str:
        path = self.cwd.rstrip("/")
        return path.rsplit("/", 1)[-1] if path else ""


@dataclass
class TranscriptEvent:
    """One normalized, payload-free transcript event.

    ``kind`` is one of ``user``, ``assistant``, ``tool``, ``compact`` or
    ``system``. Tool events keep only a one-line summary in ``text``.
    """

    event_id: str
    kind: str
    text: str = ""
    ts: float | None = None
    role: str | None = None
    tool: str | None = None

    def as_row(self) -> dict:
        return {
            "event_id": self.event_id,
            "kind": self.kind,
            "text": self.text,
            "ts": self.ts,
            "role": self.role or self.kind,
            "tool": self.tool,
        }


@dataclass
class SnapshotData:
    """The five-field snapshot plus classification metadata."""

    why_goal: str = ""
    done: str = ""
    decisions: str = ""
    remaining: str = ""
    next_action: str = ""
    classification: str = DEFAULT_CLASSIFICATION
    unclear: bool = False
    source: str = SOURCE_DETERMINISTIC
    upto_event_id: int = 0
    git: dict = field(default_factory=dict)

    def fields(self) -> dict:
        return {
            "why_goal": self.why_goal,
            "done": self.done,
            "decisions": self.decisions,
            "remaining": self.remaining,
            "next_action": self.next_action,
        }
