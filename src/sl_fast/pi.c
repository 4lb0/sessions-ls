/* pi.c — pi session transcripts (64 KiB head + 256 KiB tail scan). */
#include "common.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#define PI_MAX_HEAD (64 * 1024)
#define PI_MAX_TAIL (256 * 1024)

char *sl_pi_project_dir(const char *path)
{
    const char *root = sl_pi_sessions_dir();
    char *p = sl_realpath(path);

    for (;;) {
        sbuf mun;
        char *cand;
        size_t len = strlen(p), i = 0, start = 0;

        /* p.lstrip("/\\") */
        while (start < len && (p[start] == '/' || p[start] == '\\'))
            start++;
        sb_init(&mun);
        sb_adds(&mun, "--");
        i = start;
        while (i < len) {
            uint32_t cp = sl_utf8_next(p, len, &i);
            if (cp == '/' || cp == '\\' || cp == ':')
                sb_addc(&mun, '-');
            else
                sl_utf8_encode(&mun, cp);
        }
        sb_adds(&mun, "--");
        cand = sl_join(root, mun.p ? mun.p : "");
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

static const char *pi_status(jval *e)
{
    const char *etype;
    size_t elen = 0;
    jval *msg, *role;
    const char *r;
    size_t rlen = 0;

    etype = jstr_val(jobj_get(e, "type"), &elen);
    if (etype &&
        (strcmp(etype, "compaction") == 0 ||
         strcmp(etype, "branch_summary") == 0))
        return "working";
    if (!etype || strcmp(etype, "message") != 0)
        return NULL;
    msg = jobj_get(e, "message");
    if (!msg || msg->t != J_OBJ)
        return NULL;
    role = jobj_get(msg, "role");
    r = jstr_val(role, &rlen);
    if (!r)
        return NULL;
    if (rlen == 9 && memcmp(r, "assistant", 9) == 0) {
        size_t sl = 0;
        const char *stop = jstr_val(jobj_get(msg, "stopReason"), &sl);
        if (stop) {
            static const char *final[] = {"stop",      "endTurn",    "end",
                                          "stop_sequence", "error",  "aborted",
                                          "interrupted", "canceled", "cancelled",
                                          NULL};
            size_t i;
            for (i = 0; final[i]; i++) {
                if (strlen(final[i]) == sl && memcmp(final[i], stop, sl) == 0)
                    return "awaiting";
            }
        }
        return "working";
    }
    if ((rlen == 4 && memcmp(r, "user", 4) == 0) ||
        (rlen == 10 && memcmp(r, "toolResult", 10) == 0) ||
        (rlen == 6 && memcmp(r, "custom", 6) == 0))
        return "working";
    return NULL;
}

static char *message_text(jval *message)
{
    jval *content;
    sbuf b;

    sb_init(&b);
    if (!message || message->t != J_OBJ)
        return sb_take(&b);
    content = jobj_get(message, "content");
    if (!content)
        return sb_take(&b);
    if (content->t == J_STR)
        return xstrndup(content->str, content->slen);
    if (content->t == J_ARR) {
        size_t i;
        bool first = true;
        for (i = 0; i < content->n; i++) {
            jval *block = content->items[i];
            const char *type, *text;
            size_t tl = 0;
            if (!block || block->t != J_OBJ)
                continue;
            type = jstr_val(jobj_get(block, "type"), NULL);
            if (!type || strcmp(type, "text") != 0)
                continue;
            text = jstr_val(jobj_get(block, "text"), &tl);
            if (!text || tl == 0)
                continue;
            if (!first)
                sb_addc(&b, ' ');
            sb_add(&b, text, tl);
            first = false;
        }
        return sb_take(&b);
    }
    return sb_take(&b);
}

/* First line of a string (Python's splitlines()[0]). */
static char *first_line(const char *s)
{
    size_t len = strlen(s), i;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\n' || c == '\r' || c == '\v' || c == '\f' ||
            (c >= 0x1c && c <= 0x1e))
            return xstrndup(s, i);
    }
    return xstrdup(s);
}

/* PASE's summarizer sessions must not become candidates for a live pane. */
static bool is_pase_summary(const char *name, const char *first_user)
{
    static const char *markers[] = {
        "do not use tools. return only the requested",
        "you write terse, conservative session handoff notes",
        "you compress coding-session conversations",
        "you are a terse work-continuity analyst", NULL};
    char *title = xstrdup(name && name[0] ? name : "");
    char *first = xstrdup(first_user && first_user[0] ? first_user : "");
    bool hit = false;
    size_t i;

    for (i = 0; title[i]; i++)
        title[i] = (char)tolower((unsigned char)title[i]);
    for (i = 0; first[i]; i++)
        first[i] = (char)tolower((unsigned char)first[i]);
    if (strcmp(title, "pase summary") == 0 ||
        strncmp(title, "pase summary ", 13) == 0)
        hit = true;
    if (!hit && first[0]) {
        for (i = 0; markers[i]; i++) {
            if (strstr(first, markers[i]) != NULL) {
                hit = true;
                break;
            }
        }
    }
    free(title);
    free(first);
    return hit;
}

static Session *pi_info(const char *path)
{
    sl_stat_t st;
    char *head = NULL, *tail = NULL;
    size_t hlen = 0, tlen = 0;
    bool htrunc = false, ttrunc = false;
    SlLine *lines;
    size_t nlines = 0, i;
    char *header_id = NULL, *header_ts = NULL;
    bool has_header = false;
    char *name = NULL;
    char *first_user = NULL;
    const char *status = NULL;
    double activity, last_ts = 0.0;
    double now;

    if (!sl_stat_path(path, &st))
        return NULL;
    activity = st.mtime;

    head = sl_read_head(path, PI_MAX_HEAD, &hlen, &htrunc);
    lines = sl_split_lines(head, hlen, &nlines, false, htrunc);
    for (i = 0; i < nlines; i++) {
        jval *e;
        const char *etype;
        size_t elen = 0;

        json_arena_reset();
        e = json_parse(lines[i].p, lines[i].n);
        if (!e || e->t != J_OBJ)
            continue;
        etype = jstr_val(jobj_get(e, "type"), &elen);
        if (!etype)
            continue;
        if (strcmp(etype, "session") == 0) {
            if (!has_header) {
                size_t l = 0;
                const char *v;
                has_header = true;
                v = jstr_val(jobj_get(e, "id"), &l);
                header_id = v ? xstrndup(v, l) : NULL;
                v = jstr_val(jobj_get(e, "timestamp"), &l);
                header_ts = v ? xstrndup(v, l) : NULL;
            }
        } else if (strcmp(etype, "session_info") == 0) {
            if (!name || !name[0]) {
                size_t l = 0;
                const char *v = jstr_val(jobj_get(e, "name"), &l);
                char *raw, *stripped;
                free(name);
                name = NULL;
                if (v) {
                    raw = xstrndup(v, l);
                    stripped = sl_strip_dup(raw);
                    free(raw);
                    name = stripped;
                }
            }
        } else if (strcmp(etype, "message") == 0) {
            if (!first_user || !first_user[0]) {
                jval *msg = jobj_get(e, "message");
                const char *role = (msg && msg->t == J_OBJ)
                                       ? jstr_val(jobj_get(msg, "role"), NULL)
                                       : NULL;
                if (role && strcmp(role, "user") == 0) {
                    char *text = message_text(msg);
                    char *stripped = sl_strip_dup(text);
                    free(text);
                    if (stripped[0]) {
                        char *fl = first_line(stripped);
                        free(stripped);
                        free(first_user);
                        first_user = sl_utf8_truncate(fl, 80);
                        free(fl);
                    } else {
                        free(stripped);
                    }
                }
            }
        }
    }
    json_arena_reset();
    free(lines);
    free(head);

    if (is_pase_summary(name, first_user)) {
        free(name);
        free(first_user);
        free(header_id);
        free(header_ts);
        return NULL;
    }

    tail = sl_read_tail(path, PI_MAX_TAIL, &tlen, &ttrunc);
    lines = sl_split_lines(tail, tlen, &nlines, ttrunc, false);
    for (i = nlines; i-- > 0;) {
        jval *e;
        double ts;
        const char *etype;
        size_t elen = 0;

        json_arena_reset();
        e = json_parse(lines[i].p, lines[i].n);
        if (!e || e->t != J_OBJ)
            continue;
        {
            size_t tl = 0;
            const char *raw = jstr_val(jobj_get(e, "timestamp"), &tl);
            ts = raw ? sl_parse_iso(raw, tl) : 0.0;
        }
        if (last_ts == 0.0 && ts)
            last_ts = ts;
        if (status)
            continue;
        etype = jstr_val(jobj_get(e, "type"), &elen);
        if (etype && strcmp(etype, "session_info") == 0) {
            if (!name || !name[0]) {
                size_t l = 0;
                const char *v = jstr_val(jobj_get(e, "name"), &l);
                if (v) {
                    char *raw = xstrndup(v, l);
                    char *stripped = sl_strip_dup(raw);
                    free(raw);
                    free(name);
                    name = stripped;
                }
            }
            continue;
        }
        status = pi_status(e);
    }
    json_arena_reset();
    free(lines);
    free(tail);

    if (last_ts && last_ts > activity)
        activity = last_ts;
    now = sl_now();
    if (!status) {
        status = (now - st.mtime < 90.0) ? "working" : "awaiting";
    } else if (strcmp(status, "working") == 0 && now - activity > 2 * 3600.0) {
        status = "awaiting";
    }

    {
        Session *s = xcalloc(1, sizeof *s);
        if (header_id && header_id[0]) {
            s->id = xstrdup(header_id);
        } else {
            char *base = sl_basename(path);
            char *stem = sl_remove_suffix(base, ".jsonl");
            const char *us = strchr(stem, '_');
            s->id = xstrdup(us ? us + 1 : stem);
            free(stem);
            free(base);
        }
        s->title = (name && name[0]) ? xstrdup(name)
                                     : (first_user ? xstrdup(first_user)
                                                   : xstrdup(""));
        s->status = status;
        s->activity = activity;
        {
            double created = header_ts ? sl_parse_iso(header_ts, strlen(header_ts))
                                       : 0.0;
            if (!created)
                created = st.birthtime ? st.birthtime : st.mtime;
            s->created = created;
        }
        s->path = xstrdup(path);
        free(header_id);
        free(header_ts);
        free(name);
        free(first_user);
        return s;
    }
}

SessList *sl_pi_candidates(const char *project_dir)
{
    SessList *list = xcalloc(1, sizeof *list);
    size_t n = 0, i;
    char **paths = sl_recent_jsonl(project_dir, 12, &n);

    for (i = 0; i < n; i++) {
        Session *s = pi_info(paths[i]);
        if (s)
            sesslist_push(list, s);
        free(paths[i]);
    }
    free(paths);
    return list;
}
