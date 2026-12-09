/* render.c — --count, --plain/--header and --json output. */
#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* --count                                                             */
/* ------------------------------------------------------------------ */

void sl_render_counters(const Agent *agents, size_t n, sbuf *out)
{
    size_t i;
    int working = 0, blocked = 0, idle = 0;

    if (n == 0)
        return;
    for (i = 0; i < n; i++) {
        const char *s = agents[i].status ? agents[i].status : "";
        if (strcmp(s, "working") == 0) {
            working++;
        } else if (strcmp(s, "question") == 0 || strcmp(s, "approval") == 0) {
            blocked++;
        } else {
            idle++;
        }
    }
    sb_addf(out,
            "#[bg=#282a36]  #[fg=#50fa7b]%d W  #[fg=#ff5555]%d B  "
            "#[fg=#6272a4]%d I  ",
            working, blocked, idle);
}

/* ------------------------------------------------------------------ */
/* --plain / --header                                                  */
/* ------------------------------------------------------------------ */

static const char *status_color(const char *status)
{
    if (!status)
        return "";
    if (strcmp(status, "working") == 0)
        return "\x1b[32m";
    if (strcmp(status, "awaiting") == 0)
        return "\x1b[33m";
    if (strcmp(status, "question") == 0)
        return "\x1b[36m";
    if (strcmp(status, "approval") == 0)
        return "\x1b[1;31m";
    if (strcmp(status, "unknown") == 0)
        return "\x1b[2m";
    return "";
}

static char *human_age(double ts, double now)
{
    char buf[64];
    double delta;
    if (!ts)
        return xstrdup("?");
    delta = now - ts;
    if (delta < 0)
        delta = 0;
    if (delta < 10) {
        return xstrdup("now");
    } else if (delta < 60) {
        snprintf(buf, sizeof buf, "%llds", (long long)delta);
    } else if (delta < 3600) {
        snprintf(buf, sizeof buf, "%lldm", (long long)(delta / 60));
    } else if (delta < 86400) {
        snprintf(buf, sizeof buf, "%lldh", (long long)(delta / 3600));
    } else {
        snprintf(buf, sizeof buf, "%lldd", (long long)(delta / 86400));
    }
    return xstrdup(buf);
}

static char *short_path(const char *path)
{
    const char *home = sl_home_dir();
    size_t hl, pl;
    if (!path)
        return xstrdup("");
    hl = strlen(home);
    pl = strlen(path);
    if (strcmp(path, home) == 0)
        return xstrdup("~");
    if (pl > hl && memcmp(path, home, hl) == 0 && path[hl] == '/') {
        sbuf b;
        sb_init(&b);
        sb_addc(&b, '~');
        sb_adds(&b, path + hl);
        return sb_take(&b);
    }
    return xstrdup(path);
}

static void ljust(sbuf *out, const char *s, size_t width)
{
    size_t len = sl_utf8_len(s);
    sb_adds(out, s);
    while (len < width) {
        sb_addc(out, ' ');
        len++;
    }
}

static void rstrip(sbuf *out)
{
    while (out->len && (out->p[out->len - 1] == ' ' ||
                        out->p[out->len - 1] == '\t' ||
                        out->p[out->len - 1] == '\n' ||
                        out->p[out->len - 1] == '\r'))
        out->len--;
    if (out->p)
        out->p[out->len] = '\0';
}

void sl_render_plain(const Agent *agents, size_t n, bool header, sbuf *out)
{
    static const char *labels[6] = {"STATUS", "AGENT", "TMUX",
                                   "ACTIVE", "NAME",  "PATH"};
    size_t i, k;
    size_t widths[4] = {0, 0, 0, 0};
    char **cols; /* n * 5 strings: status kind target age name */
    char **paths;
    bool color;
    double now;

    if (n == 0)
        return;
    color = isatty(STDOUT_FILENO) && getenv("NO_COLOR") == NULL;
    now = sl_now();
    cols = xcalloc(n * 5, sizeof *cols);
    paths = xcalloc(n, sizeof *paths);
    for (i = 0; i < n; i++) {
        sbuf target;
        sb_init(&target);
        sb_addf(&target, "%s:%d.%d", agents[i].pane.session,
                agents[i].pane.window, agents[i].pane.index);
        cols[i * 5 + 0] = xstrdup(agents[i].status ? agents[i].status : "");
        cols[i * 5 + 1] = xstrdup(agents[i].kind ? agents[i].kind : "");
        cols[i * 5 + 2] = sb_take(&target);
        cols[i * 5 + 3] = human_age(agents[i].activity, now);
        cols[i * 5 + 4] = xstrdup(agents[i].name ? agents[i].name : "");
        paths[i] = short_path(agents[i].pane.path);
    }
    for (k = 0; k < 4; k++) {
        widths[k] = header ? sl_utf8_len(labels[k]) : 0;
        for (i = 0; i < n; i++) {
            size_t l = sl_utf8_len(cols[i * 5 + k]);
            if (l > widths[k])
                widths[k] = l;
        }
    }
    if (header) {
        ljust(out, labels[0], widths[0] + 1);
        ljust(out, labels[1], widths[1] + 1);
        ljust(out, labels[2], widths[2] + 1);
        ljust(out, labels[3], widths[3]);
        sb_adds(out, "  ");
        sb_adds(out, labels[4]);
        sb_addc(out, '\n');
    }
    for (i = 0; i < n; i++) {
        const char *status = cols[i * 5 + 0];
        size_t start = out->len;
        (void)start;
        if (color)
            sb_adds(out, status_color(status));
        ljust(out, status, widths[0] + 1);
        if (color)
            sb_adds(out, "\x1b[0m");
        ljust(out, cols[i * 5 + 1], widths[1] + 1);
        ljust(out, cols[i * 5 + 2], widths[2] + 1);
        ljust(out, cols[i * 5 + 3], widths[3]);
        sb_adds(out, "  ");
        sb_adds(out, cols[i * 5 + 4]);
        if (paths[i][0]) {
            sb_adds(out, "  ");
            if (color)
                sb_adds(out, "\x1b[2m");
            sb_adds(out, paths[i]);
            if (color)
                sb_adds(out, "\x1b[0m");
        }
        rstrip(out);
        sb_addc(out, '\n');
    }
    /* Python's "\n".join has no trailing newline. */
    if (out->len && out->p[out->len - 1] == '\n') {
        out->len--;
        out->p[out->len] = '\0';
    }

    for (i = 0; i < n * 5; i++)
        free(cols[i]);
    free(cols);
    for (i = 0; i < n; i++)
        free(paths[i]);
    free(paths);
}

/* ------------------------------------------------------------------ */
/* --json                                                              */
/* ------------------------------------------------------------------ */

static void transcript_ref(const Agent *a, sbuf *out)
{
    const char *sid = a->session_id ? a->session_id : "";

    if (!sid[0]) {
        sb_adds(out, "null");
        return;
    }
    if (strcmp(a->kind, "claude") == 0) {
        char *project = sl_claude_project_dir(a->pane.path);
        if (!project) {
            sb_adds(out, "null");
            return;
        }
        {
            sbuf name;
            sb_init(&name);
            sb_adds(&name, sid);
            sb_adds(&name, ".jsonl");
            {
                char *path = sl_join(project, name.p);
                if (!sl_exists(path)) {
                    sb_adds(out, "null");
                } else {
                    sb_adds(out, "{\n      \"kind\": \"jsonl\",\n");
                    sb_adds(out, "      \"path\": ");
                    json_escape(out, path, strlen(path));
                    sb_adds(out, ",\n      \"session_id\": ");
                    json_escape(out, sid, strlen(sid));
                    sb_adds(out, "\n    }");
                }
                free(path);
            }
            sb_free(&name);
        }
        free(project);
        return;
    }
    if (strcmp(a->kind, "opencode") == 0) {
        const char *path = sl_opencode_db_path();
        sb_adds(out, "{\n      \"kind\": \"sqlite\",\n      \"path\": ");
        json_escape(out, path, strlen(path));
        sb_adds(out, ",\n      \"session_id\": ");
        json_escape(out, sid, strlen(sid));
        sb_adds(out, "\n    }");
        return;
    }
    if (strcmp(a->kind, "pi") == 0) {
        const char *path = a->transcript ? a->transcript : "";
        if (!path[0] || !sl_exists(path)) {
            sb_adds(out, "null");
            return;
        }
        sb_adds(out, "{\n      \"kind\": \"jsonl\",\n      \"path\": ");
        json_escape(out, path, strlen(path));
        sb_adds(out, ",\n      \"session_id\": ");
        json_escape(out, sid, strlen(sid));
        sb_adds(out, "\n    }");
        return;
    }
    sb_adds(out, "null");
}

void sl_render_json(const Agent *agents, size_t n, sbuf *out)
{
    size_t i;

    if (n == 0) {
        sb_adds(out, "[]");
        return;
    }
    sb_adds(out, "[");
    for (i = 0; i < n; i++) {
        const Agent *a = &agents[i];
        sbuf target_buf;
        const char *target;

        sb_init(&target_buf);
        sb_addf(&target_buf, "%s:%d.%d", a->pane.session, a->pane.window,
                a->pane.index);
        target = target_buf.p;
        sb_adds(out, i ? ",\n  {\n" : "\n  {\n");
        sb_adds(out, "    \"kind\": ");
        json_escape(out, a->kind ? a->kind : "", strlen(a->kind ? a->kind : ""));
        sb_adds(out, ",\n    \"status\": ");
        json_escape(out, a->status ? a->status : "",
                    strlen(a->status ? a->status : ""));
        sb_adds(out, ",\n    \"name\": ");
        json_escape(out, a->name ? a->name : "",
                    strlen(a->name ? a->name : ""));
        sb_adds(out, ",\n    \"path\": ");
        json_escape(out, a->pane.path ? a->pane.path : "",
                    strlen(a->pane.path ? a->pane.path : ""));
        sb_adds(out, ",\n    \"cwd\": ");
        json_escape(out, a->pane.path ? a->pane.path : "",
                    strlen(a->pane.path ? a->pane.path : ""));
        sb_adds(out, ",\n    \"tmux\": {\n");
        sb_adds(out, "      \"pane\": ");
        json_escape(out, a->pane.pane_id ? a->pane.pane_id : "",
                    strlen(a->pane.pane_id ? a->pane.pane_id : ""));
        sb_adds(out, ",\n      \"session\": ");
        json_escape(out, a->pane.session ? a->pane.session : "",
                    strlen(a->pane.session ? a->pane.session : ""));
        sb_addf(out,
                ",\n      \"window\": %d,\n      \"index\": %d,\n"
                "      \"target\": ",
                a->pane.window, a->pane.index);
        json_escape(out, target, strlen(target));
        sb_adds(out, ",\n      \"active\": ");
        sb_adds(out, a->pane.active ? "true" : "false");
        sb_adds(out, "\n    },\n    \"session_id\": ");
        json_escape(out, a->session_id ? a->session_id : "",
                    strlen(a->session_id ? a->session_id : ""));
        sb_adds(out, ",\n    \"last_activity\": ");
        if (a->activity) {
            long long v = (long long)a->activity;
            sb_addf(out, "%lld", v);
        } else {
            sb_adds(out, "null");
        }
        sb_adds(out, ",\n    \"active_seconds\": ");
        if (a->activity) {
            double d = sl_now() - a->activity;
            long long v;
            if (d < 0)
                d = 0;
            v = (long long)d;
            sb_addf(out, "%lld", v);
        } else {
            sb_adds(out, "null");
        }
        sb_adds(out, ",\n    \"confirmed\": ");
        sb_adds(out, a->confirmed ? "true" : "false");
        sb_adds(out, ",\n    \"transcript\": ");
        transcript_ref(a, out);
        sb_adds(out, "\n  }");
        sb_free(&target_buf);
    }
    sb_adds(out, "\n]");
}
