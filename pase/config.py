"""Configuration loading.

Precedence: environment variables > ``~/.config/pase/config.toml`` > defaults.
No config file is required: PASE works out of the box without an LLM.
"""

from __future__ import annotations

import os
import tomllib
from dataclasses import dataclass, field
from pathlib import Path

DEFAULT_DB = "~/.local/share/pase/state.db"
DEFAULT_CONFIG = "~/.config/pase/config.toml"

_TRUTHY = {"1", "true", "yes", "on"}


class ConfigError(ValueError):
    """The config file exists but a value has the wrong type/shape."""


def _env_bool(name: str) -> bool | None:
    raw = os.environ.get(name)
    if raw is None or not raw.strip():
        return None
    return raw.strip().lower() in _TRUTHY


def _env_int(name: str) -> int | None:
    raw = os.environ.get(name)
    if raw is None or not raw.strip():
        return None
    try:
        return int(raw)
    except ValueError:
        return None


def _env_float(name: str) -> float | None:
    raw = os.environ.get(name)
    if raw is None or not raw.strip():
        return None
    try:
        return float(raw)
    except ValueError:
        return None


@dataclass
class Config:
    db_path: Path = Path(DEFAULT_DB).expanduser()
    config_path: Path = Path(DEFAULT_CONFIG).expanduser()

    # LLM
    llm_base_url: str = "http://127.0.0.1:11434/v1"
    llm_model: str = "gemma3:1b"
    llm_api_key: str = "ollama"
    llm_timeout: float = 60.0
    no_llm: bool = False
    llm_retry_seconds: int = 300
    llm_max_attempts: int = 5

    # Discovery
    sessions_ls: str | None = None
    claude_dir: str = "~/.claude/projects"
    opencode_db: str = "~/.local/share/opencode/opencode.db"

    # Behaviour
    watch_interval: int = 120
    max_digest_chars: int = 6000
    hide_working: bool = True
    only_checkpointed: bool = True
    max_rows: int = 5
    sync_auto_items: bool = False
    sync_auto_analyze: bool = False
    sync_analyze_on_invocation: bool = False
    color: bool = True

    planner_prompt: str = ""
    extra: dict = field(default_factory=dict)


def config_path() -> Path:
    raw = os.environ.get("PASE_CONFIG")
    return Path(raw).expanduser() if raw else Path(DEFAULT_CONFIG).expanduser()


def _load_toml(path: Path) -> dict:
    if not path.exists():
        return {}
    try:
        with path.open("rb") as fh:
            data = tomllib.load(fh)
    except (OSError, tomllib.TOMLDecodeError):
        return {}
    return data if isinstance(data, dict) else {}


def load_config(path: str | Path | None = None) -> Config:
    path = Path(path).expanduser() if path else config_path()
    data = _load_toml(path)

    try:
        llm = data.get("llm") or {}
        discovery = data.get("discovery") or {}
        sync = data.get("sync") or {}
        digest = data.get("digest") or {}
        inbox = data.get("inbox") or {}
        ui = data.get("ui") or {}

        cfg = Config(
            db_path=Path(data.get("db") or DEFAULT_DB).expanduser(),
            config_path=path,
            llm_base_url=str(llm.get("base_url", Config.llm_base_url)),
            llm_model=str(llm.get("model", Config.llm_model)),
            llm_api_key=str(llm.get("api_key", Config.llm_api_key) or ""),
            llm_timeout=float(llm.get("timeout", Config.llm_timeout)),
            no_llm=llm.get("enabled", True) is False,
            llm_retry_seconds=int(
                llm.get("retry_seconds", Config.llm_retry_seconds)
            ),
            llm_max_attempts=int(
                llm.get("max_attempts", Config.llm_max_attempts)
            ),
            sessions_ls=(str(discovery["sessions_ls"])
                         if discovery.get("sessions_ls") else None),
            claude_dir=str(discovery.get("claude_dir", Config.claude_dir)),
            opencode_db=str(discovery.get("opencode_db", Config.opencode_db)),
            watch_interval=int(sync.get("watch_interval", Config.watch_interval)),
            sync_analyze_on_invocation=bool(
                sync.get("analyze_on_invocation", Config.sync_analyze_on_invocation)
            ),
            sync_auto_items=bool(
                sync.get("auto_items", Config.sync_auto_items)
            ),
            sync_auto_analyze=bool(
                sync.get("auto_analyze", Config.sync_auto_analyze)
            ),
            max_digest_chars=int(
                llm.get("max_digest_chars",
                        digest.get("max_chars", Config.max_digest_chars))
            ),
            hide_working=bool(inbox.get("hide_working", Config.hide_working)),
            only_checkpointed=bool(
                inbox.get("only_checkpointed", Config.only_checkpointed)
            ),
            max_rows=int(inbox.get("max_rows", Config.max_rows)),
        )
    except (AttributeError, TypeError, ValueError) as exc:
        raise ConfigError(f"{path}: invalid configuration ({exc})") from None
    if ui.get("color") is False:
        cfg.color = False

    # --- environment overrides -------------------------------------------
    if os.environ.get("PASE_DB"):
        cfg.db_path = Path(os.environ["PASE_DB"]).expanduser()
    if os.environ.get("PASE_SESSIONS_LS"):
        cfg.sessions_ls = os.environ["PASE_SESSIONS_LS"]
    if os.environ.get("PASE_LLM_BASE_URL"):
        cfg.llm_base_url = os.environ["PASE_LLM_BASE_URL"]
    if os.environ.get("PASE_LLM_MODEL"):
        cfg.llm_model = os.environ["PASE_LLM_MODEL"]
    if os.environ.get("PASE_LLM_API_KEY"):
        cfg.llm_api_key = os.environ["PASE_LLM_API_KEY"]
    if os.environ.get("PASE_LLM_TIMEOUT"):
        value = _env_float("PASE_LLM_TIMEOUT")
        if value is not None:
            cfg.llm_timeout = value
    if os.environ.get("PASE_LLM_RETRY_SECONDS"):
        value = _env_int("PASE_LLM_RETRY_SECONDS")
        if value is not None:
            cfg.llm_retry_seconds = value
    if os.environ.get("PASE_LLM_MAX_ATTEMPTS"):
        value = _env_int("PASE_LLM_MAX_ATTEMPTS")
        if value is not None:
            cfg.llm_max_attempts = value
    if _env_bool("PASE_NO_LLM") is not None:
        cfg.no_llm = _env_bool("PASE_NO_LLM")  # type: ignore[assignment]
    if os.environ.get("PASE_CLAUDE_DIR"):
        cfg.claude_dir = os.environ["PASE_CLAUDE_DIR"]
    if os.environ.get("PASE_OPENCODE_DB"):
        cfg.opencode_db = os.environ["PASE_OPENCODE_DB"]
    if os.environ.get("PASE_WATCH_INTERVAL"):
        value = _env_int("PASE_WATCH_INTERVAL")
        if value is not None:
            cfg.watch_interval = value
    if os.environ.get("PASE_MAX_DIGEST_CHARS"):
        value = _env_int("PASE_MAX_DIGEST_CHARS")
        if value is not None:
            cfg.max_digest_chars = value
    if _env_bool("PASE_HIDE_WORKING") is not None:
        cfg.hide_working = _env_bool("PASE_HIDE_WORKING")  # type: ignore[assignment]
    if _env_bool("PASE_ONLY_CHECKPOINTED") is not None:
        cfg.only_checkpointed = _env_bool("PASE_ONLY_CHECKPOINTED")  # type: ignore[assignment]
    if os.environ.get("PASE_MAX_ROWS"):
        value = _env_int("PASE_MAX_ROWS")
        if value is not None:
            cfg.max_rows = value
    if _env_bool("PASE_SYNC_AUTO_ITEMS") is not None:
        cfg.sync_auto_items = _env_bool("PASE_SYNC_AUTO_ITEMS")  # type: ignore[assignment]
    if _env_bool("PASE_SYNC_AUTO_ANALYZE") is not None:
        cfg.sync_auto_analyze = _env_bool("PASE_SYNC_AUTO_ANALYZE")  # type: ignore[assignment]
    if _env_bool("PASE_SYNC_ANALYZE") is not None:
        cfg.sync_analyze_on_invocation = _env_bool("PASE_SYNC_ANALYZE")  # type: ignore[assignment]
    if os.environ.get("NO_COLOR") is not None or _env_bool("PASE_COLOR") is False:
        cfg.color = False

    cfg.max_digest_chars = max(200, cfg.max_digest_chars)
    cfg.max_rows = max(1, cfg.max_rows)
    cfg.llm_timeout = max(1.0, cfg.llm_timeout)
    cfg.llm_retry_seconds = max(0, cfg.llm_retry_seconds)
    cfg.llm_max_attempts = max(1, cfg.llm_max_attempts)
    return cfg
