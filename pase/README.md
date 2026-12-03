# PASE — Pending Agent Session Evaluation

PASE answers one question: **what unfinished agent work needs me, and what was I
trying to do?** It is a cache of intent, not a session monitor and not a task
manager.

PASE v2 is **checkpoint-first**. You write a checkpoint when you stop working:

```bash
pase checkpoint "arreglar el mock de auth" \
  --why "correr los tests del front" \
  --done "vitest instalado" --remaining "mock roto"
```

That deliberate checkpoint is the only thing that creates a work item. The
default `pase` view is a short return list (at most five items) with the one
next action, so coming back after hours or days costs one glance, not a
transcript read.

Sessions are evidence, never the source of an item. `pase sync` discovers
Claude Code / OpenCode sessions and ingests transcript deltas so `resume` has
real refs; it does not create items and does not call the model by default.
Git is ground truth for done/dirty. The LLM remains available as optional
polish (`pase sync --analyze`, `analyze_on_invocation`), never on the
checkpoint path.

The five-field snapshot is still what `show` and `resume` render:

1. **Why & Goal** — original intent + objective
2. **Done** — verified progress (git, not the agent's claim)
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
  (ground truth), and a backend for opt-in LLM snapshots: Ollama or any
  OpenAI-compatible endpoint, the DeepSeek API, or the OpenCode CLI.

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
pase checkpoint "<next action>" [--why TEXT] [--done TEXT] [--remaining TEXT]
                                [--blocked] [--session REF] [--project PATH]
pase                       # return view: at most five checkpointed items
pase --all                 # every active item, including legacy sessions
pase --json                # the same view as JSON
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
pase sync [--analyze] [--watch] [--interval N]
pase analyze [--backend ollama|deepseek|opencode] [--model M] [--session REF]
             [--all] [--save] [--json] [--timeout S]
pase tui                   # optional full-screen return view (needs a TTY)
```

Global `--no-sync` skips the opportunistic reconciliation that normally runs
before a command. `--copy` copies only the continuation prompt (`pbcopy`,
`wl-copy`, `xclip`, or `xsel`; fails politely if none exists).

Session references are `kind:session_id` (`claude:uuid`,
`opencode:ses_...`). A bare session id works when unambiguous. If
`sessions-ls` is unavailable, `checkpoint` degrades to cwd/project matching.

### `checkpoint` semantics

- The next action is required. It is the primary input; PASE never guesses it
  from the agent's last message.
- Attachment order: explicit `--session`; the session in `$TMUX_PANE` via
  `sessions-ls` when it already owns an item; the most recent active
  checkpointed item with the same project/cwd; otherwise a new item.
- `--why` replaces Why & Goal. Without it the existing why is kept; a new item
  infers the session's first user prompt, else is marked `[unclear]`.
- `--done` / `--remaining` replace those fields; omitted fields keep the
  previous values. `--blocked` marks the item as needing a decision (and is not
  silently cleared by a later checkpoint).
- Every checkpoint captures read-only git state (cwd, branch, dirty, diffstat)
  and writes an append-only snapshot with `source = 'user'`. It never calls the
  LLM.

### Return view

The default `pase` prints at most `[inbox] max_rows = 5` items with a user
checkpoint, most recent first, then dirty, then activity. Each item is two
compact lines:

```
w_ab12cd  all1*   2h  ●  why: correr los tests del front
                         next: arreglar el mock de auth y volver a correr vitest
```

Badges (`[blocked]`, `[unclear]`, `[legacy]`, `[stale]`) appear only when true;
`*` marks a dirty repo. With no checkpoints it prints exactly:

```
No checkpoints yet. Run `pase checkpoint '<next action>'` when you stop working.
```

It never falls back to session-created items. `pase --all` shows every active
item (legacy ones carry `[legacy]`); `pase --json` emits the same two views as
structured JSON.

### Semantics worth knowing

- **`note <id> "text"`** appends a timestamped line to the item's notes.
  **`note <id> --why "..."`** replaces the Why & Goal shown for the item (stored
  on the work item, so it survives later analyses). Both can be combined.
- **`unlink <session>`** detaches the session (`work_item_id = NULL`). It
  disappears from the return view until `link`ed to another item.
- **`merge`** moves sessions, snapshots and queued work into the target and sets
  the source's `merged_into`; the source is hidden but kept.
- **`split`** requires at least two sessions on the item and creates a new item
  from one session.
- **`done`/`dismiss`/`snooze`** are user actions and are the only way work leaves
  the return view. The model can suggest `likely_complete`; it can never mark
  done.
- **Only a checkpoint creates an item** under the v2 defaults. Use `link`,
  `merge` and `split` to correct grouping; automatic LLM grouping is deferred.

## Interactive return view (`pase tui`)

`pase tui` is a full-screen browser for the same short list, styled like
`sessions-ls`: alternate screen, raw mode, hidden cursor, a header with counts
and a clock, a dim rule, one-line rows, a preview pane for the selected item,
and a footer of hints. It requires a terminal on stdin and stdout; otherwise it
prints a clear message and exits 2. It does **not** run the opportunistic sync
on entry, so it opens instantly — press `S` for a deterministic pass.

The layout is:

```
pase   3 items · 1 dirty · 1 blocked                  updated 12:03:04
────────────────────────────────────────────────────────────────────
 1 ❯ ● w_ab12cd  all1    correr los tests del front       2h  [blocked]
 2   ● w_cd34ef  pase    …
────────────────────────────────────────────────────────────────────
  w_ab12cd  all1  [blocked]
  why     correr los tests del front
  done    vitest instalado
  git     main · 2 changed
  remain  mock roto
  next    arreglar el mock de auth
  sess    claude:abc awaiting dev:1.0
  resume  pase resume w_ab12cd
────────────────────────────────────────────────────────────────────
  ↑↓/jk move   ⏎ resume   r detail   c copy   / filter   1-0   a all …
```

Glyphs: `●` active with a next action, `!` blocked/needs a decision, `○` stale
(>3 days since the checkpoint), `?` no checkpoint/legacy, `✓` done (only in an
explicit closed-item view). Narrow terminals drop badge/age columns first and
then the preview; rows never wrap and the last terminal column is never written.
With `NO_COLOR` there is no ANSI colour and `>` marks the selection.

The TUI is read-only with respect to work-item state: `done`, `dismiss` and
`snooze` stay in the plain CLI. It can copy the continuation prompt and run a
deterministic `sync` (never the LLM).

| Key | Action |
| --- | --- |
| `↑`/`↓`, `j`/`k` | move the cursor |
| `g` / `G` | first / last item |
| `1`-`9`, `0` | jump to the first ten visible rows |
| `/` | filter: terms are ANDed and matched against id, project, why, next action and status; accents and case are ignored (`Enter` applies, `Esc` cancels, `⌫` erases, `Ctrl-U` clears) |
| `Enter` | open the resume briefing (cached) |
| `r` | open the full detail view (snapshot, sessions, live git) |
| `c` | copy the continuation prompt (`pbcopy`/`wl-copy`/`xclip`/`xsel`) |
| `a` | toggle `--all` (legacy items included) |
| `R` | re-read the database and git |
| `S` | run `sync` with `analyze=False`, then refresh, showing a status line |
| `?` | help overlay (`Esc`/`Enter` closes) |
| `q` / `Esc` | quit (from the list) |

In detail and resume views, `↑`/`↓` scroll one line, `PgUp`/`PgDn` scroll a
page, `g`/`G` jump to the top/bottom, `c` copies, `r` switches between detail
and resume, and `Esc`/`Backspace` returns to the list; `q` still quits. Long
document lines wrap at the terminal width. The preview and detail/resume
documents render once and are cached until `R`, so moving around never shells
out to git.

The screen enters the alternate buffer, hides the cursor and restores both on
every exit path (normal quit, `Ctrl-C`, exception, `SIGINT`/`SIGTERM`). Rows
never wrap or write the last terminal column, wide CJK glyphs count as two
cells, and narrow terminals degrade as described above. A broken item or render
is reported in the status line; it never takes the TUI down.

## How sync works

`sync` is the single, idempotent entry point (spec §9). Every run:

1. Takes a pid-aware lock (`<state.db>.lock`, `O_EXCL`, stale pid reclaimed).
2. Runs `sessions-ls --json` (subprocess, 20s timeout) and parses the extended
   contract: `kind`, `session_id`, `status`, `cwd`, `last_activity`, `tmux`,
   `confirmed`, `transcript`.
3. Upserts sessions. Under the v2 defaults a new session has **no work item**
   (`auto_items = false`); the transcript handle, cwd, project, pane target,
   status and `confirmed` flag are stored on the session row. Set
   `[sync] auto_items = true` only for the legacy session-created behaviour.
4. Ingests only new transcript bytes/rows (see below). Events are deduped by
   `(session_key, event_id)`, so truncation rescans are safe.
5. Detects triggers for sessions that are already attached to an open item:
   - status became `awaiting` (also `question`/`approval`, which are blocked),
   - or the session is still awaiting and new events arrived after the last
     analysis (`analyzed_upto`).
   A session that resumed (`awaiting → working`) is no longer abandoned; when it
   returns to awaiting the new delta is analyzed. On the checkpoint path there
   is nothing to analyze, so this work is skipped.
6. Opt-in only: with `--analyze` (or `auto_analyze = true`) enqueues analysis
   and writes deterministic snapshots for attached sessions. The model is never
   called by the default `pase sync`, the fast pre-command sync, or by
   `checkpoint`. Snapshots belong to the work item: Why & Goal comes from its
   earliest session (or `note --why`/the checkpoint), Remaining/Next action from
   the most recently active session, and the LLM prompt carries a bounded digest
   of every session in the item.
7. Sessions missing from `sessions-ls` are **kept** and marked `detached` with
   their last status and `last_seen`. `sync` never deletes tracked sessions.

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

## Storage, snapshots and the return view

Storage is SQLite without an ORM: `work_items`, append-only `snapshots`,
`sessions`, `session_cursors`, `analysis_queue`, `user_actions`,
`prompt_templates`, plus an `events` table for dedupe/digest input. The schema
version lives in `meta`; init is idempotent. Schema v2 adds `origin`, `cwd`,
`project`, `checkpoint_at` and `blocked` to `work_items`; an existing v1 DB is
migrated in place and its items keep `origin='session'` (legacy).

A checkpoint always writes a snapshot with `source='user'`; it is never
overwritten by the model. If opt-in analysis is enabled and no model is
configured, unavailable, slow, or returns garbage, PASE still works: a
deterministic snapshot is built from the item's first user prompt (Why & Goal),
the latest prompt (Remaining) and a resume hint (Next action). A snapshot whose
motivation could not be inferred carries a visible `[unclear]` marker. The six
classifications are `awaiting_validation`, `incomplete`, `needs_decision`,
`exploratory`, `no_clear_next_step`, `likely_complete`.

Placeholder model output is rejected rather than stored: bare affirmatives
(`yes`, `done`), template echoes (`original motivation + objective`, `verified
progress`, field-name echoes) become empty, and ANSI/C0 control characters are
stripped from every value.

Return-view exclusions: `done`, `dismissed`, items inside their snooze window,
and by default items whose live sessions are all still `working` (config
`hide_working`) unless the item is blocked. Legacy items are hidden unless
`--all`. Order: most recent user checkpoint first, then dirty git, then most
recent activity. An item with no snapshot is only shown when a session is
actually awaiting/blocked, so a blank row can never be rendered.

The state directory is created `0700` and the SQLite file `0600`, independent
of the process umask (existing shared parents such as `/tmp` are left alone).
Work item ids resolve by exact id or unique prefix only; an ambiguous prefix or
an arbitrary substring is an error, so `done`/`dismiss`/`snooze`/`merge`/
`note`/`split` never act on the wrong item.

`resume` prints Why & Goal, status + classification, verified git/done,
Decisions, Remaining, Next action, session refs (key, transcript path,
`tmux switch-client -t …`) and a plain continuation prompt. It works for a
checkpoint with no session attached. It never launches anything.

## Explicit analysis: `pase analyze`

`pase sync --analyze` works on the queued checkpoint path. `pase analyze` is
the explicit counterpart for sessions that are *open right now*:

```bash
pase analyze                          # awaiting/question/approval/unknown
pase analyze --all                    # also sessions still working
pase analyze --session claude:abc123  # exactly one tracked session
pase analyze --json                   # machine-readable report
pase analyze --save                   # persist a snapshot on an analysis item
pase analyze --backend deepseek       # per-run backend override
pase analyze --backend opencode --model deepseek/deepseek-v4-pro
```

Selection is read from the state DB after the usual opportunistic sync. The
default includes live sessions whose status is `awaiting`, `question`,
`approval` or `unknown`; `--all` adds `working`. `--session` resolves a live or
detached tracked session by key, bare id or unique prefix. Sessions without a
`session_id` are skipped with a warning. If nothing is selected the command
prints `No open sessions to analyze.` and never calls the model. Use
`--no-sync` to work only from what is already stored.

For each selected session it builds a bounded digest from the stored events,
read-only git state, and the previous snapshot when the session is attached to
an item, then runs the same analyst prompt/schema/coercion/retry path as sync.
The plain report shows key, project, status, why, done, decisions, remaining,
next action and classification. `--json` returns the same fields plus
`saved_item` (and `error` for a failed session).

`--save` is deliberately conservative:

- a session attached to a checkpointed item (`origin='checkpoint'`) is **not**
  overwritten — checkpoints are authoritative — and the command says so;
- a session already attached to an analysis item appends the snapshot;
- otherwise a new work item with `origin='analysis'` is created, the session is
  attached to it and the snapshot is stored with `source='llm'`.

Analysis items are hidden from the default `pase` view and shown by
`pase --all` with an `[analysis]` badge. Failures are isolated per session
(one broken session does not stop the rest); the exit code is 1 only when every
selected session failed or the backend is unavailable. Calls are sequential,
one session at a time. `pase analyze` never runs automatically from `pase` or
`pase tui`.

## LLM backends

`analysis._chat` is the single entry point and dispatches on
`[llm] backend`:

| Backend | Transport | Default model | Key |
| --- | --- | --- | --- |
| `ollama` (default) | `POST {base_url}/chat/completions` | `gemma3:1b` | `[llm] api_key` / `PASE_LLM_API_KEY` (optional) |
| `deepseek` | `POST https://api.deepseek.com/chat/completions` | `deepseek-flash` (or `deepseek-v4-pro`) | `[llm] api_key` or `DEEPSEEK_API_KEY` |
| `opencode` | `opencode run --format json --archived --model …` | `opencode-go/deepseek-v4.1-flash` | OpenCode's own stored auth |

`PASE_LLM_BACKEND`, `PASE_LLM_MODEL`, `PASE_LLM_BASE_URL` and
`PASE_LLM_API_KEY` override the file. `pase analyze --backend/--model` override
the config for that run only; `pase sync --analyze` always uses the configured
backend.

- **ollama** also covers llama.cpp, LM Studio and generic OpenAI-compatible
  endpoints. The request keeps the strict `json_schema` response format, with
  the existing one-shot relaxed retry for servers that reject it.
- **deepseek** is the hosted API. If no key is configured it raises
  `DEEPSEEK_API_KEY is not set (export it or set [llm] api_key)` before making
  a request. **Privacy:** the bounded digest (user prompts, assistant prose and
  one-line tool summaries) and the compact git summary are sent to
  `api.deepseek.com`.
- **opencode** shells out, no SDK: `opencode run --format json --archived
  --model <model> <prompt>` with no shell, a timeout and `stdin` closed. The
  prompt is prefixed with `Do not use tools. Return only the requested JSON.`
  and the answer is the concatenation of the JSONL `text` parts. Other models
  that work on this machine: `deepseek/deepseek-v4-pro` (uses OpenCode's stored
  DeepSeek auth) and `opencode/deepseek-v4.1-flash`. Set `[llm] opencode_bin`
  if the binary is not on `PATH`. PASE never reads OpenCode's auth files or DB;
  **each run creates an archived OpenCode session** as a side effect (archived
  so it stays out of the session lists).

If `[llm] enabled = false` (or `PASE_NO_LLM=1`), `pase analyze` fails clearly
without calling anything and sync keeps writing deterministic snapshots.

### Ollama defaults

The OpenAI-compatible call goes to `POST {base_url}/chat/completions` with a
strict `response_format: json_schema` (the five fields as strings,
`classification` as the six-value enum, `unclear` boolean, all required,
`additionalProperties: false`). Plain `json_object` is not enough: small models
then return arrays and wrong keys.

Defaults match the local Ollama setup:

```toml
[llm]
backend = "ollama"
base_url = "http://127.0.0.1:11434/v1"
model = "gemma3:1b"
api_key = "ollama"          # optional for local Ollama
timeout = 60
max_digest_chars = 6000
enabled = true
```

DeepSeek and OpenCode are one block away. Replace the whole `[llm]` block
(leaving Ollama's `base_url`/`model` while switching backend would point the new
backend at the old endpoint):

```toml
[llm]
backend = "deepseek"
base_url = "https://api.deepseek.com"
model = "deepseek-flash"
api_key_env = "DEEPSEEK_API_KEY"
```

```toml
[llm]
backend = "opencode"
model = "opencode-go/deepseek-v4.1-flash"
opencode_bin = "opencode"
# Each run creates an archived OpenCode session.
```

`pase/contrib/config.toml.example` is the full file with commented blocks for
all three backends, plus `[discovery]`, `[sync]` and `[inbox]`.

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

Environment overrides (win over the file): `PASE_LLM_BACKEND`,
`PASE_LLM_BASE_URL`, `PASE_LLM_MODEL`, `PASE_LLM_API_KEY`, `PASE_NO_LLM`,
`PASE_LLM_TIMEOUT`, `PASE_LLM_RETRY_SECONDS`, `PASE_LLM_MAX_ATTEMPTS`, `PASE_MAX_DIGEST_CHARS`,
`PASE_DB`, `PASE_CONFIG`, `PASE_SESSIONS_LS`,
`PASE_CLAUDE_DIR`, `PASE_OPENCODE_DB`, `PASE_WATCH_INTERVAL`,
`PASE_HIDE_WORKING`, `PASE_ONLY_CHECKPOINTED`, `PASE_MAX_ROWS`,
`PASE_SYNC_AUTO_ITEMS`, `PASE_SYNC_AUTO_ANALYZE`, `PASE_SYNC_ANALYZE`.
`NO_COLOR` is respected (output is plain text).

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
- Only a deliberate checkpoint creates an item under the default config. Grouping
  is manual (`link`, `merge`, `split`); automatic semantic grouping is deferred.
- Legacy items created by the old session auto-flow stay in the DB, hidden until
  `pase --all` (or a checkpoint promotes one to `origin='checkpoint'`).
- No web UI, notifications, agent orchestration, or autonomous execution.
- Git state is a read-only snapshot (branch, short status, diffstat); full diffs
  never enter prompts.

### Deliberately deferred (not in this pass)

Documented, not implemented: LLM-proposed work-item association/proposals in
the return view (SPEC §13.6), configurable inbox weights, divergent
`ahead/behind` ranking, git-state-shift-triggered analysis, full subagent
transcript stitching, and automatic LLM grouping / `tool review`.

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
PASE_DB=/tmp/pase-dev.db python3 -m pase checkpoint "next action" --why "why"
PASE_DB=/tmp/pase-dev.db python3 -m pase
PASE_DB=/tmp/pase-dev.db python3 -m pase sync --analyze
```

### Future: respect tlock

Not implemented, deliberately deferred. A future sync/analysis path should check
`tlock --check` and defer LLM work while another heavy test suite holds the lock,
so PASE never competes for memory or CPU with a test run. No config key exists
for this yet and current behavior is unchanged.
