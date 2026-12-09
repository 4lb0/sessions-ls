/* sl-fast — fast non-interactive port of sessions-ls' collect() pipeline.
 *
 * This header is the shared contract between the small modules that make up
 * the binary.  Nothing here touches the terminal: only --count, --json,
 * --plain/--header, --version and --help are implemented.
 */
#ifndef SL_COMMON_H
#define SL_COMMON_H

#include <setjmp.h>
#include <stdbool.h>
#include <sys/types.h>
#include <stddef.h>
#include <stdint.h>

/* Version of the Python implementation we mirror (argparse --version).
 * Overridable so a release can pass -DSL_VERSION='"x.y.z"'. */
#ifndef SL_VERSION
#define SL_VERSION "0.8.0"
#endif

/* Field separator used by `tmux list-panes -F` (Python's SEP). */
#define SL_SEP '\x1f'

/* ------------------------------------------------------------------ */
/* allocation                                                          */
/* ------------------------------------------------------------------ */

/* Allocation failures longjmp to sl_oom_jmp when the guard is armed (main
 * arms it around the collection pipeline) so that `--count` can exit 0
 * without printing anything, exactly like print_counters() swallowing
 * every exception. */
extern jmp_buf sl_oom_jmp;
extern int sl_oom_armed;

void *xmalloc(size_t n);
void *xcalloc(size_t nmemb, size_t size);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);

/* ------------------------------------------------------------------ */
/* growable byte buffer                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    char *p;
    size_t len;
    size_t cap;
} sbuf;

void sb_init(sbuf *b);
void sb_free(sbuf *b);
void sb_reset(sbuf *b);
void sb_reserve(sbuf *b, size_t extra);
void sb_add(sbuf *b, const char *s, size_t n);
void sb_adds(sbuf *b, const char *s);
void sb_addc(sbuf *b, char c);
void sb_addf(sbuf *b, const char *fmt, ...);
/* Hands ownership of a NUL-terminated copy to the caller. */
char *sb_take(sbuf *b);

/* ------------------------------------------------------------------ */
/* small hashes                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    int64_t key;
    int val;
} IMapEnt;

typedef struct {
    IMapEnt *e;
    size_t cap, len;
} IMap;

int imap_get(IMap *m, int64_t key);   /* -1 when absent */
void imap_put(IMap *m, int64_t key, int val);

typedef struct {
    const char *key;
    int val;
} SMapEnt;

typedef struct {
    SMapEnt *e;
    size_t cap, len;
} SMap;

int smap_get(SMap *m, const char *key);     /* -1 when absent */
int smap_get_n(SMap *m, const char *key, size_t n);
void smap_put(SMap *m, const char *key, int val);
void smap_put_n(SMap *m, const char *key, size_t n, int val);

/* ------------------------------------------------------------------ */
/* text: UTF-8/whitespace/casefold                                      */
/* ------------------------------------------------------------------ */

size_t sl_utf8_len(const char *s);
/* Decodes one codepoint at *i; invalid bytes count as U+FFFD, one byte. */
uint32_t sl_utf8_next(const char *s, size_t len, size_t *i);
void sl_utf8_encode(sbuf *b, uint32_t cp);
/* Truncates to at most `max_cp` codepoints (returns a malloc'd copy). */
char *sl_utf8_truncate(const char *s, size_t max_cp);

bool sl_is_space(uint32_t cp);          /* Python str.isspace() ~= */
bool sl_is_word(uint32_t cp);           /* Python re \w ~= */
void sl_strip_bounds(const char *s, size_t *start, size_t *end);
/* Same, for a slice that is not NUL terminated (JSONL lines). */
void sl_strip_bounds_n(const char *s, size_t n, size_t *start, size_t *end);
char *sl_strip_dup(const char *s);
char *sl_ascii_lower(const char *s);    /* malloc'd, ASCII-only fold */
char *sl_casefold(const char *s);       /* Unicode-ish casefold */
/* Python norm(): re.sub(r"\s+", " ", s).strip().casefold() */
char *sl_norm(const char *s);
/* Python fold_text(): NFKD, drop combining marks, casefold. */
char *sl_fold_text(const char *s);
bool sl_ends_with(const char *s, const char *suffix);

/* ------------------------------------------------------------------ */
/* paths (posixpath semantics, no symlink resolution)                  */
/* ------------------------------------------------------------------ */

char *sl_normpath(const char *p);
char *sl_dirname(const char *p);
const char *sl_basename_ptr(const char *p); /* pointer inside p */
char *sl_basename(const char *p);
char *sl_join(const char *a, const char *b);
char *sl_remove_suffix(const char *s, const char *suffix);
bool sl_isdir(const char *p);
bool sl_exists(const char *p);
char *sl_realpath(const char *p); /* realpath(3) or normpath fallback */

typedef struct {
    int64_t mtime_ns;
    int64_t size;
    double mtime;
    double birthtime;
} sl_stat_t;

bool sl_stat_path(const char *p, sl_stat_t *st);

/* ------------------------------------------------------------------ */
/* time                                                                */
/* ------------------------------------------------------------------ */

double sl_now(void);
int64_t sl_days_from_civil(int y, unsigned m, unsigned d);
double sl_parse_iso(const char *s, size_t len);   /* 0.0 on error */
double sl_parse_ps_time(const char *s);           /* 0.0 on error */

/* ------------------------------------------------------------------ */
/* subprocesses                                                        */
/* ------------------------------------------------------------------ */

/* Runs argv, capturing stdout.  *out is always allocated (NUL terminated).
 * Returns 0 when the child exited 0, -1 otherwise. */
int sl_run(char **argv, char **out, size_t *outlen);

typedef struct {
    char **argv;
    char *out;
    size_t outlen;
    int ok;
} SlJob;

/* Runs all jobs concurrently (fork/exec, one pipe each) and waits for them,
 * killing whatever is still alive once the deadline expires. */
void sl_run_many(SlJob *jobs, size_t n, int timeout_ms);

/* Two-phase form of the same thing: begin spawns every child, end waits and
 * fills SlJob.out.  The gap is where the caller does its own work. */
typedef struct {
    SlJob *jobs;
    size_t n;
    pid_t *pids;
    int *fds;
    sbuf *bufs;
    double deadline;
} SlRun;

void sl_run_begin(SlRun *run, SlJob *jobs, size_t n, int timeout_ms);
void sl_run_end(SlRun *run);

char *sl_which(const char *name); /* malloc'd path or NULL */

/* ------------------------------------------------------------------ */
/* files                                                               */
/* ------------------------------------------------------------------ */

/* Last `limit` bytes of the file, or the whole file when smaller. */
char *sl_read_tail(const char *path, size_t limit, size_t *outlen,
                   bool *truncated);
/* First `limit` bytes of the file. */
char *sl_read_head(const char *path, size_t limit, size_t *outlen,
                   bool *truncated);

typedef struct {
    const char *p;
    size_t n;
} SlLine;

/* Python str.splitlines() (on '\n', with a trailing '\r' trimmed).  The
 * lines point into `buf`.  `drop_first` / `drop_last` mirror the [1:] and
 * [:-1] slicing the Python readers do around truncated chunks. */
SlLine *sl_split_lines(const char *buf, size_t len, size_t *nlines,
                       bool drop_first, bool drop_last);

/* ------------------------------------------------------------------ */
/* json (reading JSONL entries)                                        */
/* ------------------------------------------------------------------ */

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } jtype;

typedef struct jval jval;
struct jval {
    jtype t;
    bool b;
    double num;
    const char *str;
    size_t slen;
    jval *val;          /* single child (unused) */
    jval **items;       /* array/object values */
    const char **keys;  /* object keys */
    size_t *keylens;
    size_t n;
};

/* Arena-backed: everything allocated by json_parse is released by
 * json_arena_reset().  Returns NULL on malformed input. */
jval *json_parse(const char *s, size_t len);
void json_arena_reset(void);

jval *jobj_get(const jval *o, const char *key);
/* NULL unless v is a J_STR; *len receives the byte length. */
const char *jstr_val(const jval *v, size_t *len);
bool jtrue(const jval *v); /* truthiness of a JSON value, Python-ish */
void json_escape(sbuf *b, const char *s, size_t n);

/* ------------------------------------------------------------------ */
/* data model                                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    char *pane_id;
    char *session;
    char *command;
    char *title;
    char *path;
    int window;
    int index; /* pane index */
    int pid;
    bool active;
} Pane;

typedef struct {
    int pid;
    int ppid;
    char **argv;
    int argc;
    double started;
} Proc;

typedef struct {
    char *id;
    char *title;
    char *slug;
    char *directory;
    char *path; /* transcript path (pi only) */
    int64_t time_created;
    int64_t time_updated;
    int64_t time_busy;
    int64_t time_idle;
    int64_t time_viewed;
    const char *status;
    double activity;
    double created;
} Session;

typedef struct {
    Session **items;
    size_t len;
    size_t cap;
} SessList;

void sesslist_push(SessList *l, Session *s);
void sesslist_free(SessList *l);

typedef struct {
    Pane pane;
    const char *kind;
    char *name;
    const char *status;
    double activity;
    char *session_id;
    bool confirmed;
    char *transcript;
} Agent;

/* ------------------------------------------------------------------ */
/* modules                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    Pane *items;
    size_t n;
    char *raw; /* raw `tmux list-panes` output (may be NULL) */
} PaneList;

/* The `tmux list-panes` format string (9 SEP-joined fields). */
char *sl_panes_format(void);
/* Takes ownership of `raw` (the captured list-panes output). */
PaneList sl_parse_panes(char *raw, size_t len);
PaneList sl_list_panes(void);
char *sl_pane_prompt(const char *pane_id);
/* The "last 10 non-blank lines" filter applied to a capture-pane output. */
char *sl_pane_prompt_text(const char *out, size_t outlen);
/* APPROVAL_RE / QUESTION_RE from the Python source, on an ASCII-lowered
 * copy of the prompt. */
bool sl_is_approval(const char *lowered);
bool sl_is_question(const char *lowered);

Proc *sl_parse_processes(const char *out, size_t len, size_t *n);
Proc *sl_list_processes(size_t *n);

/* Native process enumeration (no `ps` subprocess); SL_FAST_PS=1 disables it.
 * Returns the same shape as sl_list_processes(): ppid, argv, started (epoch
 * seconds, whole seconds like `lstart`).  NULL when unavailable. */
bool sl_native_available(void);
Proc *sl_native_processes(size_t *n);
/* TMUX_PANE for each pid (NULL entries when unknown). */
char **sl_native_environ(const int *pids, size_t n);
/* re.search(r"TMUX_PANE=(%\d+)", buf) */
char *sl_scan_tmux_pane(const char *buf, size_t len);
bool sl_looks_like_tui(const Proc *p);

/* One agent candidate: the pane it runs in and the process that owns it. */
typedef struct {
    int pane;         /* index into the Pane array */
    const char *kind; /* "opencode" | "claude" | "pi" */
    const Proc *proc;
} PaneAgent;

PaneAgent *sl_agents_from(Pane *panes, size_t npanes, Proc *procs,
                         size_t nprocs, size_t *nout);
PaneAgent *sl_agents_in_panes(Pane *panes, size_t npanes, size_t *nout);

SessList *sl_opencode_sessions(void);
SessList *sl_opencode_local(const SessList *all, const char *directory);
SessList *sl_claude_candidates(const char *project_dir);
SessList *sl_pi_candidates(const char *project_dir);
char *sl_claude_project_dir(const char *path);
char *sl_pi_project_dir(const char *path);

/* Environment-derived locations (SESSION_LS_* overrides, HOME defaults). */
const char *sl_home_dir(void);
const char *sl_opencode_db_path(void);
const char *sl_claude_projects_dir(void);
const char *sl_pi_sessions_dir(void);
/* Newest `limit` *.jsonl files in a directory, by mtime descending. */
char **sl_recent_jsonl(const char *dir, size_t limit, size_t *n);

char *sl_pane_hint(const char *kind, const char *title, const char *path);
bool sl_hint_matches(const char *title, const char *hint);
char *sl_session_arg(const Proc *p, const char *kind);
bool sl_pi_continues(const Proc *p);
bool sl_session_matches(const Session *cand, const char *sid);

/* Fills `out` (indexed by pane index) for one group of panes. */
typedef struct {
    Session *session;
    bool confirmed;
} PaneMatch;

void sl_match_group(const PaneAgent *members, size_t n, const char *kind,
                    const SessList *local, const SessList *everything,
                    SMap *used, const Pane *panes, PaneMatch *out);

Agent *sl_collect(size_t *n);

void sl_render_counters(const Agent *agents, size_t n, sbuf *out);
void sl_render_plain(const Agent *agents, size_t n, bool header, sbuf *out);
void sl_render_json(const Agent *agents, size_t n, sbuf *out);

#endif /* SL_COMMON_H */
