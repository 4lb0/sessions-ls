/* claude.c — Claude Code transcripts (JSONL tail scan). */
#include "common.h"

#include <stdlib.h>
#include <string.h>

#define CLAUDE_MAX_BYTES (256 * 1024)

static const char *SKIP_TYPES[] = {
    "mode",       "permission-mode", "session-owner",
    "file-history-snapshot", "summary", "queue-operation",
    "atis-latch", "attachment",      "api-request",
    "last-prompt", NULL};

static bool is_skip_type(const char *t)
{
    size_t i;
    for (i = 0; SKIP_TYPES[i]; i++)
        if (strcmp(t, SKIP_TYPES[i]) == 0)
            return true;
    return false;
}

char *sl_claude_project_dir(const char *path)
{
    const char *projects = sl_claude_projects_dir();
    char *p = sl_normpath(path);

    for (;;) {
        sbuf mun;
        char *cand;
        size_t len = strlen(p), i = 0;
        sb_init(&mun);
        while (i < len) {
            uint32_t cp = sl_utf8_next(p, len, &i);
            bool ok = (cp < 0x80) && ((cp >= 'a' && cp <= 'z') ||
                                      (cp >= 'A' && cp <= 'Z') ||
                                      (cp >= '0' && cp <= '9') || cp == '_');
            if (ok)
                sb_addc(&mun, (char)cp);
            else
                sb_addc(&mun, '-');
        }
        cand = sl_join(projects, mun.p ? mun.p : "");
        sb_free(&mun);
        if (sl_isdir(cand))
            return cand;
        free(cand);
        if (strcmp(p, "/") == 0 || !p[0]) {
            free(p);
            return NULL;
        }
        {
            char *parent = sl_dirname(p);
            free(p);
            p = parent;
        }
    }
}

static Session *claude_info(const char *path)
{
    sl_stat_t st;
    char *buf;
    size_t len = 0;
    bool truncated = false;
    SlLine *lines;
    size_t nlines = 0, k;
    char *title = NULL;
    const char *status = NULL;
    double activity, last_ts = 0.0;
    double now;

    if (!sl_stat_path(path, &st))
        return NULL;
    activity = st.mtime;
    /* An unreadable file still yields a session (Python's _tail returns []
     * on OSError and info() keeps going with the stat-derived status). */
    buf = sl_read_tail(path, CLAUDE_MAX_BYTES, &len, &truncated);
    lines = sl_split_lines(buf, len, &nlines, truncated, false);
    for (k = nlines; k-- > 0;) {
        jval *e;
        const char *etype;
        size_t elen = 0;

        json_arena_reset();
        e = json_parse(lines[k].p, lines[k].n);
        if (!e || e->t != J_OBJ)
            continue;
        etype = jstr_val(jobj_get(e, "type"), &elen);

        if (last_ts == 0.0) {
            jval *tsv = jobj_get(e, "timestamp");
            if (jtrue(tsv)) {
                size_t tl = 0;
                const char *ts = jstr_val(tsv, &tl);
                last_ts = ts ? sl_parse_iso(ts, tl) : 0.0;
                activity = last_ts ? last_ts : activity;
            }
        }
        if ((!title || !title[0]) && etype && strcmp(etype, "ai-title") == 0) {
            size_t al = 0;
            const char *ai = jstr_val(jobj_get(e, "aiTitle"), &al);
            free(title);
            title = ai ? xstrndup(ai, al) : xstrdup("");
            continue;
        }
        if (status)
            continue;
        if (etype && is_skip_type(etype))
            continue;
        if (etype && strcmp(etype, "assistant") == 0) {
            jval *msg = jobj_get(e, "message");
            jval *stop = (msg && msg->t == J_OBJ) ? jobj_get(msg, "stop_reason")
                                                 : NULL;
            bool working;
            if (!stop || stop->t == J_NULL) {
                working = true; /* stop_reason None */
            } else {
                size_t sl = 0;
                const char *sv = jstr_val(stop, &sl);
                working = (sv && sl == 8 && memcmp(sv, "tool_use", 8) == 0);
            }
            status = working ? "working" : "awaiting";
        } else if (etype && strcmp(etype, "user") == 0) {
            status = "working";
        } else if (etype && strcmp(etype, "system") == 0) {
            size_t sl = 0;
            const char *sub = jstr_val(jobj_get(e, "subtype"), &sl);
            status = (sub && sl == 16 && memcmp(sub, "compact_boundary", 16) == 0)
                         ? "working"
                         : "awaiting";
        } else if (etype && (strcmp(etype, "progress") == 0 ||
                             strcmp(etype, "tool_result") == 0 ||
                             strcmp(etype, "tool_use") == 0)) {
            status = "working";
        }
    }
    json_arena_reset();

    now = sl_now();
    if (!status) {
        status = (now - st.mtime < 90.0) ? "working" : "awaiting";
    } else if (strcmp(status, "working") == 0 && now - activity > 2 * 3600.0) {
        status = "awaiting";
    }

    {
        Session *s = xcalloc(1, sizeof *s);
        char *base = sl_basename(path);
        s->id = sl_remove_suffix(base, ".jsonl");
        free(base);
        s->title = title ? title : xstrdup("");
        s->status = status;
        s->activity = activity;
        s->created = st.birthtime ? st.birthtime : st.mtime;
        s->path = NULL;
        free(lines);
        free(buf);
        return s;
    }
}

SessList *sl_claude_candidates(const char *project_dir)
{
    SessList *list = xcalloc(1, sizeof *list);
    size_t n = 0, i;
    char **paths = sl_recent_jsonl(project_dir, 12, &n);

    for (i = 0; i < n; i++) {
        Session *s = claude_info(paths[i]);
        if (s)
            sesslist_push(list, s);
        free(paths[i]);
    }
    free(paths);
    return list;
}
