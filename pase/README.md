# PASE — Pending Agent Session Evaluation

PASE answers one question: **what unfinished agent work needs me, and what was I
trying to do?**

It sits on top of [`sessions-ls`](../sessions-ls), which already knows which
Claude Code and OpenCode sessions are alive in tmux panes. PASE keeps its own
history, reads transcripts incrementally and read-only, and turns each session
into a five-field continuity snapshot:

1. **Why & Goal** — original intent + objective
2. **Done** — verified progress
3. **Decisions** — non-obvious choices
4. **Remaining** — unfinished or blocked work
5. **Next action** — one concrete resume step

It is local-first, CLI-only, passive, and read-only with respect to transcripts,
OpenCode databases and git repositories. It never launches agents, edits files,
commits, or marks work done on its own.

## Requirements

- Python 3.11+ (uses `tomllib`); standard library only, nothing to pip install.
- `sessions-ls` (`PASE_SESSIONS_LS`, `PATH`, or `./sessions-ls` at the repo root).
- Optional: a terminal for `pase tui`, `tmux` (for the jump command), `git`
  (ground truth), Ollama or any OpenAI-compatible endpoint (for LLM snapshots).

## Install

From the repository root:

```bash
ln -sf "$PWD/pase/bin/pase" ~/bin/pase     # direct executable
python3 -m pase --help                     # or run as a module

mkdir -p ~/.config/pase
cp pase/contrib/config.toml.example ~/.config/pase/config.toml
```

State lives in `${PASE_DB:-~/.local/share/pase/state.db}`. For development and
experiments always point `PASE_DB` at a temporary file:

```bash
PASE_DB=/tmp/pase-dev.db python3 -m pase sync
```

## Commands

```
pase                       # prioritized inbox (runs a fast sync first)
pase show <id>             # full snapshot, sessions, live git state
pase resume <id> [--copy]  # briefing + paste-ready continuation prompt
pase done <id>
pase dismiss <id>
pase snooze <id> [2h|1d|30m|1d2h]
pase note <id> "..." [--why "..."]
pase link <session> <id>
pase unlink <session>
pase merge <source> <target>
pase split <id> <session>
pase sync [--watch] [--interval N]
pase tui                   # optional full-screen inbox (needs a TTY)
```

Global `--no-sync` skips the opportunistic reconciliation that normally runs
before a command. `--copy` copies only the continuation prompt (`pbcopy`,
`wl-copy`, `xclip`, or `xsel`; fails politely if none exists).

Session references are `kind:session_id` (`claude:uuid`,
`opencode:ses_...`). A bare session id works when unambiguous.

### Semantics worth knowing

- **`note <id> "text"`** appends a timestamped line to the item's notes.
  **`note <id> --why "..."`** replaces the Why & Goal shown for the item (stored
  on the work item, so it survives later analyses). Both can be combined.
- **`unlink <session>`** detaches the session (`work_item_id = NULL`). It
  disappears from the inbox until `link`ed to another item. It is not deleted.
- **`merge`** moves sessions, snapshots and queued work into the target and sets
  the source's `merged_into`; the source is hidden but kept.
- **`split`** requires at least two sessions on the item and creates a new item
  from one session.
- **`done`/`dismiss`/`snooze`** are user actions and are the only way work leaves
  the inbox. The model can suggest `likely_complete`; it can never mark done.
- **One work item per new session** for the MVP. Use `link`, `merge` and `split`
  to correct grouping; automatic LLM grouping is deferred.

## Interactive inbox (`pase tui`)

`pase` without a command is, and remains, the scriptable plain-text inbox.
`pase tui` is an optional full-screen browser for the same data. It requires a
terminal on stdin and stdout; otherwise it prints a clear message and exits 2.
Unlike the other commands it does **not** run the opportunistic sync on entry,
so it opens instantly — press `S` when you want a fresh deterministic pass.

The TUI is read-only with respect to work-item state: `done`, `dismiss` and
`snooze` stay in the plain CLI. It can copy the continuation prompt and run a
deterministic `sync` (never the LLM).

| Key | Action |
| --- | --- |
| `↑`/`↓`, `j`/`k` | move the cursor |
| `g` / `G` | first / last item |
| `1`-`9`, `0` | jump to the first ten visible rows |
| `/` | filter: terms are ANDed and matched against id, project, Why & Goal, next action, classification and status; accents and case are ignored (`Enter` applies, `Esc` cancels, `⌫` erases, `Ctrl-U` clears) |
| `Enter` | open the full `show` view (snapshot, sessions, live git) |
| `r` | open the resume briefing |
| `c` | copy the continuation prompt (`pbcopy`/`wl-copy`/`xclip`/`xsel`) |
| `R` | re-read the database (and live git in detail/resume) |
| `S` | run `sync` with `analyze=False`, then refresh, showing a status line |
| `?` | help overlay (`Esc`/`Enter` closes) |
| `q` / `Esc` | quit (from the list) |

In detail and resume views, `↑`/`↓` scroll one line, `PgUp`/`PgDn` scroll a
page, `g`/`G` jump to the top/bottom, `c` copies, `r` switches detail → resume,
and `Esc`/`Backspace` returns to the list; `q` still quits. Long document lines
wrap at the terminal width. `render_show` runs live git once when the view opens
and is cached until `R`, so moving around never shells out to git.

The screen enters the alternate buffer, hides the cursor and restores both on
every exit path (normal quit, `Ctrl-C`, exception, `SIGINT`/`SIGTERM`). Rows
never wrap or write the last terminal column, wide CJK glyphs count as two
cells, and narrow terminals drop the age/classification columns before
truncating the goal. With `NO_COLOR` (or a non-color stdout) there is no ANSI
color and `>` marks the selection. A broken item or render is reported in the
status line; it never takes the TUI down.

## How sync works

`sync` is the single, idempotent entry point (spec §9). Every run:

1. Takes a pid-aware lock (`<state.db>.lock`, `O_EXCL`, stale pid reclaimed).
2. Runs `sessions-ls --json` (subprocess, 20s timeout) and parses the extended
   contract: `kind`, `session_id`, `status`, `cwd`, `last_activity`, `tmux`,
   `confirmed`, `transcript`.
3. Upserts sessions. New sessions get a short stable work item id (`w_ab12cd`).
   The transcript handle, cwd, project, pane target, status and `confirmed`
   flag are stored on the session row.
4. Ingests only new transcript bytes/rows (see below). Events are deduped by
   `(session_key, event_id)`, so truncation rescans are safe.
5. Detects triggers:
   - status became `awaiting` (also `question`/`approval`, which are blocked),
   - or the session is still awaiting and new events arrived after the last
     analysis (`analyzed_upto`).
   A session that resumed (`awaiting → working`) is no longer abandoned; when it
   returns to awaiting the new delta is analyzed.
6. Enqueues analysis when a session becomes awaiting/blocked or gains new
   events, and writes a deterministic snapshot for **any** session with events
   (not only awaiting ones), so a working session that later goes detached never
   turns into a blank inbox row. Snapshots belong to the work item: Why & Goal
   comes from its earliest session (or `note --why`), Remaining/Next action from
   the most recently active session, and the LLM prompt carries a bounded digest
   of every session in the item. The LLM is only called by explicit `pase sync`
   (or `analyze_on_invocation = true`), never by the fast pre-command sync.
7. Sessions missing from `sessions-ls` are **kept** and marked `detached` with
   their last status and `last_seen`. They still appear in the inbox. `sync`
   never deletes tracked sessions.

Per-session read failures are recorded in `sessions.issue`, warned to stderr and
skipped; one broken adapter never aborts a sync. Interrupted/failed analyses
stay in `analysis_queue` and are retried on later syncs (5-minute backoff by
default). The backoff filter runs in SQL, so `LIMIT` counts *eligible* rows and
a backlog cannot starve the last session. After `llm_max_attempts` (default 5)
failures a row is dead-lettered (`status='failed'`) and no longer blocks the
queue; new events enqueue a fresh row. Only meaningful deltas/transitions invoke
the model.

A discovery failure (missing `sessions-ls`, non-zero exit, invalid JSON) keeps
tracked sessions untouched and makes `pase sync` exit non-zero. Invalid config
values and a state DB written by a newer schema print a clean error and exit 2
without a traceback.

`--watch` polls in the foreground (default 120s, `--interval`/config) and exits
cleanly on Ctrl-C.

## Transcript readers

Both readers implement `iter_new_events(session, cursor) -> (events, cursor)`
and are opened read-only.

- **Claude Code JSONL** — byte-offset cursor per file in `session_cursors`.
  Inode change or size shrink resets the offset to 0; message uuids dedupe the
  rescan. Malformed lines and lines that are not valid UTF-8 are skipped with a
  warning (never stored as replacement characters). A trailing unterminated
  line is left for the next run. Extracts user text, assistant text, compact
  tool summaries (`Edit: src/auth.py`, `Bash: pytest -q`, `Read: pkg/api.py`)
  and compaction boundaries. `isMeta` harness traffic (e.g. `<agent-message>`
  injected by another session), user entries whose `origin.kind` is not
  `human` (task notifications, peer messages, auto-continuations) and
  `isSidechain` subagent entries are ignored; slash-command wrappers yield
  their `<command-args>`. Bookkeeping types
  (`mode`, `permission-mode`, `attachment`, `api-request*`,
  `file-history-snapshot`, `queue-operation`, `atis-latch`, `last-prompt`,
  `tools-used`, `cost-state`, `ai-title`, …) are ignored.
- **OpenCode SQLite** — opened as `file:...?mode=ro` with `PRAGMA query_only=1`.
  The cursor keeps the per-session message `seq` **and** the highest
  `time_updated` seen across messages and parts. Parts are written after their
  message and streamed text is updated in place, so any message whose row or
  part is newer is re-read, its events rebuilt and upserted by
  `(session_key, event_id)` — late/streamed assistant text is never lost and
  never duplicated. Supports the newest `session_part` layout (text/tool
  blocks) and older current-schema sessions with content embedded in
  `session_message.data.content`. Reasoning and idle rows are dropped. A
  missing database is recorded as a session issue. Pre-v2 `message`/`part`-only
  sessions are recorded as `skipped/unavailable`, never crash.

Raw payloads, tool results, file contents, grep dumps, base64 and ANSI are never
stored as events and never reach the model.

## Snapshots and the inbox

Storage is SQLite without an ORM: `work_items`, append-only `snapshots`,
`sessions`, `session_cursors`, `analysis_queue`, `user_actions`,
`prompt_templates`, plus an `events` table for dedupe/digest input. The schema
version lives in `meta`; init is idempotent.

If no model is configured, unavailable, slow, or returns garbage, PASE still
works: a deterministic snapshot is built from the item's first user prompt (Why
& Goal), the latest prompt (Remaining) and a resume hint (Next action). It is
shown with `[unanalyzed]`; a snapshot whose motivation could not be inferred
carries a visible `[unclear]` marker in the inbox, `show` and `resume`. The six
classifications are `awaiting_validation`, `incomplete`, `needs_decision`,
`exploratory`, `no_clear_next_step`, `likely_complete`.

Placeholder model output is rejected rather than stored: bare affirmatives
(`yes`, `done`), template echoes (`original motivation + objective`, `verified
progress`, field-name echoes) become empty, and ANSI/C0 control characters are
stripped from every value.

Inbox exclusions: `done`, `dismissed`, items inside their snooze window, and by
default items whose live sessions are all still `working` (config
`hide_working`). An item with no snapshot is only shown when a session is
actually awaiting/blocked, so a blank row can never be rendered. Order:
incomplete/needs_decision → awaiting_validation → exploratory →
no_clear_next_step → likely_complete; dirty git ranks above clean; then most
recent activity.

The state directory is created `0700` and the SQLite file `0600`, independent
of the process umask (existing shared parents such as `/tmp` are left alone).
Work item ids resolve by exact id or unique prefix only; an ambiguous prefix or
an arbitrary substring is an error, so `done`/`dismiss`/`snooze`/`merge`/
`note`/`split` never act on the wrong item.

`resume` prints Why & Goal, status + classification, Done, Decisions, Remaining,
Next action, session refs (key, transcript path, `tmux switch-client -t …`) and a
plain continuation prompt. It never launches anything.

## Local LLM (Ollama)

The OpenAI-compatible call goes to `POST {base_url}/chat/completions` with a
strict `response_format: json_schema` (the five fields as strings,
`classification` as the six-value enum, `unclear` boolean, all required,
`additionalProperties: false`). Plain `json_object` is not enough: small models
then return arrays and wrong keys.

Defaults match the local Ollama setup:

```toml
[llm]
base_url = "http://127.0.0.1:11434/v1"
model = "gemma3:1b"
api_key = "ollama"          # optional for local Ollama
timeout = 60
max_digest_chars = 6000
enabled = true
```

`pase/contrib/config.toml.example` is the full file, including `[discovery]`,
`[sync]` and `[inbox]`.

### The 2k-context constraint (important)

Ollama's default `num_ctx` is **2048 tokens**. The OpenAI-compatible endpoint
ignores `options.num_ctx`/`num_ctx`, so an oversized prompt is silently
truncated — usually losing the system prompt, after which the model returns the
wrong schema. That is why `max_digest_chars` defaults to **6000** (≈1500
tokens) and the prompt includes only a compact git summary and 150-char previous
snapshot fields.

If you want larger digests, raise Ollama's context:

```bash
OLLAMA_CONTEXT_LENGTH=8192 ollama serve
```

or create a model with a Modelfile:

```bash
cat > Modelfile <<'EOF'
FROM gemma3:1b
PARAMETER num_ctx 8192
EOF
ollama create gemma3-8k -f Modelfile
```

then set `model = "gemma3-8k"` and a larger `max_digest_chars`. PASE works with
the default 2k context; do not assume the model saw more than that.

Model output is normalized: arrays are joined with `; `, booleans and
placeholders (`None`, `N/A`, `Yes`, …) become empty, `done: "Yes"` never counts
as progress (the previous done is kept), invalid classifications fall back to
`no_clear_next_step`, and an empty next action falls back to the deterministic
resume hint. Malformed output is retried once with a stricter instruction; if it
still fails, the previous snapshot is kept and the queue row stays pending.

Environment overrides (win over the file): `PASE_LLM_BASE_URL`,
`PASE_LLM_MODEL`, `PASE_LLM_API_KEY`, `PASE_NO_LLM`, `PASE_LLM_TIMEOUT`,
`PASE_LLM_RETRY_SECONDS`, `PASE_LLM_MAX_ATTEMPTS`, `PASE_MAX_DIGEST_CHARS`,
`PASE_DB`, `PASE_CONFIG`, `PASE_SESSIONS_LS`,
`PASE_CLAUDE_DIR`, `PASE_OPENCODE_DB`, `PASE_WATCH_INTERVAL`,
`PASE_HIDE_WORKING`, `PASE_SYNC_ANALYZE`. `NO_COLOR` is respected (output is
plain text).

## Scheduling (shipped, not installed)

PASE does not install anything. Snippets live in `pase/contrib/`:

- `cron.txt` — every 2 minutes
- `com.pase.sync.plist` — launchd LaunchAgent
- `pase-sync.service` + `pase-sync.timer` — systemd user units

Edit the absolute paths for your machine. Each one runs `pase sync`, which is
safe to overlap thanks to the lock (a second run exits immediately).

## Limitations

- `sessions-ls` only reports sessions in **live tmux panes**. PASE keeps its own
  tracked sessions after panes close (detached), but it cannot discover a
  session that was never seen while alive.
- Legacy OpenCode (`message`/`part` tables) is skipped by design; those sessions
  are marked unavailable rather than parsed.
- No subagent transcript stitching: a subagent's transcript is not merged into
  its parent.
- One work item per session on first sight; grouping is manual (`link`, `merge`,
  `split`). No automatic semantic grouping in the MVP.
- No web UI, notifications, agent orchestration, or autonomous execution.
- Git state is a read-only snapshot (branch, short status, diffstat); full diffs
  never enter prompts.

### Deliberately deferred (not in this pass)

Documented, not implemented: LLM-proposed work-item association/proposals in
the inbox (SPEC §13.6), configurable inbox weights, divergent `ahead/behind`
ranking, git-state-shift-triggered analysis, full subagent transcript stitching,
and automatic LLM grouping / `tool review`.

## Tests

```bash
tlock python3 -m unittest discover -s pase/tests -v
```

`tlock` (a global exclusive lock for heavy suites) is used on this machine so
only one suite runs at a time; it is optional elsewhere:

```bash
python3 -m unittest discover -s pase/tests -v
```

The default run is offline: the LLM is mocked. An opt-in live smoke test talks to
Ollama and skips when it is unreachable:

```bash
tlock env PASE_LLM_LIVE=1 python3 -m unittest discover -s pase/tests -p 'test_llm.py' -v
```

Manual runs should always use a temporary state DB:

```bash
PASE_DB=$(mktemp) python3 -m pase --help
PASE_DB=/tmp/pase-dev.db python3 -m pase sync
```

### Future: respect tlock

Not implemented, deliberately deferred. A future sync/analysis path should check
`tlock --check` and defer LLM work while another heavy test suite holds the lock,
so PASE never competes for memory or CPU with a test run. No config key exists
for this yet and current behavior is unchanged.
