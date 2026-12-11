/* proc.c — `ps` parsing, TUI detection and pane ownership. */
#include "common.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* the non-TUI argv tables from the Python source                      */
/* ------------------------------------------------------------------ */

static const char *OPENCODE_NON_TUI[] = {
    "acp",    "api",     "auth",  "debug",  "mcp",     "models",
    "plugin", "pair",    "reload", "run",   "serve",   "service",
    "session", "stats",  "uninstall", "update", "upgrade", NULL};

static const char *CLAUDE_NON_TUI[] = {
    "-p", "--print", "--version",   "-v",   "mcp",         "doctor",
    "update", "install", "config",  "setup-token", NULL};

static const char *PI_SUBCOMMANDS[] = {
    "install", "remove", "uninstall", "update", "list",
    "config",  "auth",   "mcp",       NULL};

static const char *PI_NON_TUI[] = {
    "-p", "--print", "--export", "--list-models", "--version",
    "-v", "--help",  "-h",       "--no-session", "-ns", NULL};

/* PASE's one-shot summarizer prompts. A process carrying one is never a live
 * agent, whatever flags the CLI happened to leave in its argv. */
static const char *PASE_PROMPT_MARKERS[] = {
    "Do not use tools. Return only the requested",
    "You write terse, conservative session handoff notes",
    "You compress coding-session conversations",
    "You are a terse work-continuity analyst", NULL};

static bool in_list(const char *s, size_t n, const char **list)
{
    size_t i;
    for (i = 0; list[i]; i++) {
        if (strlen(list[i]) == n && memcmp(list[i], s, n) == 0)
            return true;
    }
    return false;
}

static bool contains(const char *hay, size_t hlen, const char *needle)
{
    size_t nl = strlen(needle);
    size_t i;
    if (nl == 0 || hlen < nl)
        return false;
    for (i = 0; i + nl <= hlen; i++) {
        if (memcmp(hay + i, needle, nl) == 0)
            return true;
    }
    return false;
}

bool sl_looks_like_tui(const Proc *p)
{
    const char *base;
    int i;

    if (!p || p->argc < 1)
        return false;
    base = sl_basename_ptr(p->argv[0]);
    /* Never match the helper daemons / non interactive invocations. */
    for (i = 1; i < p->argc; i++) {
        int m;
        for (m = 0; PASE_PROMPT_MARKERS[m]; m++) {
            if (strstr(p->argv[i], PASE_PROMPT_MARKERS[m]) != NULL)
                return false;
        }
    }
    for (i = 1; i < p->argc; i++) {
        if (strcmp(p->argv[i], "serve") == 0 ||
            strcmp(p->argv[i], "daemon") == 0)
            return false;
        if (contains(p->argv[i], strlen(p->argv[i]), "pty"))
            return false;
    }
    if (strcmp(base, "opencode") == 0) {
        for (i = 1; i < p->argc; i++) {
            const char *a = p->argv[i];
            if (a[0] == '-')
                continue;
            if (in_list(a, strlen(a), OPENCODE_NON_TUI))
                return false;
        }
        return true;
    }
    if (strcmp(base, "claude") == 0) {
        for (i = 1; i < p->argc; i++) {
            if (in_list(p->argv[i], strlen(p->argv[i]), CLAUDE_NON_TUI))
                return false;
        }
        return true;
    }
    if (strcmp(base, "pi") == 0) {
        if (p->argc > 1 && in_list(p->argv[1], strlen(p->argv[1]),
                                   PI_SUBCOMMANDS))
            return false;
        for (i = 1; i < p->argc; i++) {
            const char *a = p->argv[i];
            if (strcmp(a, "--mode") == 0) {
                if (i + 1 < p->argc && strcmp(p->argv[i + 1], "text") != 0)
                    return false;
            } else if (strncmp(a, "--mode=", 7) == 0) {
                if (strcmp(a + 7, "text") != 0)
                    return false;
            }
        }
        for (i = 1; i < p->argc; i++) {
            if (in_list(p->argv[i], strlen(p->argv[i]), PI_NON_TUI))
                return false;
        }
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* ps parsing                                                          */
/* ------------------------------------------------------------------ */

static bool parse_int_field(const char *s, size_t n, int *out)
{
    size_t i = 0;
    long v = 0;
    bool neg = false;
    size_t digits = 0;
    if (i < n && (s[i] == '+' || s[i] == '-')) {
        neg = (s[i] == '-');
        i++;
    }
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        if (v > 200000000L)
            return false;
        v = v * 10 + (s[i] - '0');
        i++;
        digits++;
    }
    if (!digits || i != n)
        return false;
    *out = (int)(neg ? -v : v);
    return true;
}

/* Whitespace split that collapses runs (Python's str.split()). */
static char **split_ws(const char *s, size_t n, int *argc)
{
    size_t i = 0, cap = 0;
    int k = 0;
    char **out = NULL;

    while (i < n) {
        size_t start;
        while (i < n && sl_is_space((unsigned char)s[i]))
            i++;
        if (i >= n)
            break;
        start = i;
        while (i < n && !sl_is_space((unsigned char)s[i]))
            i++;
        if ((size_t)k == cap) {
            cap = cap ? cap * 2 : 8;
            out = xrealloc(out, cap * sizeof *out);
        }
        out[k++] = xstrndup(s + start, i - start);
    }
    *argc = k;
    return out;
}

Proc *sl_list_processes(size_t *n)
{
    char *argv[] = {(char *)"ps", (char *)"-eo",
                    (char *)"pid=,ppid=,lstart=,command=", NULL};
    char *out = NULL;
    size_t olen = 0;
    Proc *procs;

    if (sl_native_available()) {
        procs = sl_native_processes(n);
        if (procs && *n > 0)
            return procs;
        free(procs);
        *n = 0;
    }
    if (sl_run(argv, &out, &olen) != 0) {
        free(out);
        *n = 0;
        return NULL;
    }
    procs = sl_parse_processes(out, olen, n);
    free(out);
    return procs;
}

Proc *sl_parse_processes(const char *out, size_t olen, size_t *n)
{
    SlLine *lines;
    size_t nlines = 0, i;
    Proc *procs = NULL;
    size_t cap = 0, count = 0;
    IMap index;

    memset(&index, 0, sizeof index);
    *n = 0;
    if (!out || olen == 0) {
        free(index.e);
        return NULL;
    }
    lines = sl_split_lines(out, olen, &nlines, false, false);
    for (i = 0; i < nlines; i++) {
        const char *p = lines[i].p;
        size_t len = lines[i].n;
        size_t start, end;
        const char *fields[8];
        size_t flens[8];
        size_t nf = 0;
        size_t j;
        int pid, ppid;
        double started;
        char tsbuf[128];
        size_t tslen = 0;

        /* line.strip() then split(None, 7) */
        sl_strip_bounds_n(p, len, &start, &end);
        p += start;
        len = end - start;
        j = 0;
        while (j < len && nf < 8) {
            size_t fs, fe;
            while (j < len && sl_is_space((unsigned char)p[j]))
                j++;
            if (j >= len)
                break;
            fs = j;
            while (j < len && !sl_is_space((unsigned char)p[j]))
                j++;
            fe = j;
            /* The 8th field is the whole remainder. */
            if (nf == 7) {
                fe = len;
                while (fe > fs && sl_is_space((unsigned char)p[fe - 1]))
                    fe--;
            }
            fields[nf] = p + fs;
            flens[nf] = fe - fs;
            nf++;
        }
        if (nf < 8)
            continue;
        if (!parse_int_field(fields[0], flens[0], &pid) ||
            !parse_int_field(fields[1], flens[1], &ppid))
            continue;
        /* lstart = " ".join(parts[2:7]) */
        for (j = 2; j < 7; j++) {
            if (tslen && tslen + 1 < sizeof tsbuf)
                tsbuf[tslen++] = ' ';
            if (tslen + flens[j] >= sizeof tsbuf)
                break;
            memcpy(tsbuf + tslen, fields[j], flens[j]);
            tslen += flens[j];
        }
        tsbuf[tslen] = '\0';
        started = sl_parse_ps_time(tsbuf);

        {
            int existing = imap_get(&index, pid);
            Proc *pr;
            if (existing >= 0) {
                /* dict update keeps the original insertion position */
                pr = &procs[existing];
                pr->ppid = ppid;
                pr->argv = split_ws(fields[7], flens[7], &pr->argc);
                pr->started = started;
                continue;
            }
            if (count == cap) {
                cap = cap ? cap * 2 : 256;
                procs = xrealloc(procs, cap * sizeof *procs);
            }
            memset(&procs[count], 0, sizeof procs[count]);
            procs[count].pid = pid;
            procs[count].ppid = ppid;
            procs[count].argv = split_ws(fields[7], flens[7], &procs[count].argc);
            procs[count].started = started;
            imap_put(&index, pid, (int)count);
            count++;
        }
    }
    free(index.e);
    free(lines);
    *n = count;
    return procs;
}

/* pid -> TMUX_PANE via the process environment (NULL when unknown). */
static char **pane_env_map(const int *pids, size_t n)
{
    char **res;
    sbuf listb;
    char *argv[7];
    char *out = NULL;
    size_t olen = 0, i;
    SlLine *lines;
    size_t nlines = 0;

    if (n == 0)
        return NULL;
    if (sl_native_available()) {
        res = sl_native_environ(pids, n);
        if (res)
            return res;
    }
    res = xcalloc(n, sizeof *res);
    sb_init(&listb);
    for (i = 0; i < n; i++) {
        if (i)
            sb_addc(&listb, ',');
        sb_addf(&listb, "%d", pids[i]);
    }
    argv[0] = (char *)"ps";
    argv[1] = (char *)"eww";
    argv[2] = (char *)"-o";
    argv[3] = (char *)"pid=,command=";
    argv[4] = (char *)"-p";
    argv[5] = listb.p;
    argv[6] = NULL;
    (void)sl_run(argv, &out, &olen);
    sb_free(&listb);
    if (!out)
        return res;
    lines = sl_split_lines(out, olen, &nlines, false, false);
    for (i = 0; i < nlines; i++) {
        const char *p = lines[i].p;
        size_t len = lines[i].n, k = 0;
        int pid = 0;
        const char *hit = NULL;
        size_t pos;

        /* re.match(r"\s*(\d+)\s", line) */
        while (k < len && (p[k] == ' ' || p[k] == '\t' || p[k] == '\v' ||
                           p[k] == '\f' || p[k] == '\r' || p[k] == '\n'))
            k++;
        {
            size_t d0 = k;
            long v = 0;
            while (k < len && p[k] >= '0' && p[k] <= '9') {
                v = v * 10 + (p[k] - '0');
                k++;
            }
            if (k == d0 || k >= len ||
                !(p[k] == ' ' || p[k] == '\t' || p[k] == '\v' ||
                  p[k] == '\f' || p[k] == '\r' || p[k] == '\n'))
                continue;
            pid = (int)v;
        }
        /* TMUX_PANE=(%\d+) */
        {
            static const char needle[] = "TMUX_PANE=";
            size_t nl = sizeof needle - 1;
            for (pos = 0; pos + nl < len; pos++) {
                if (memcmp(p + pos, needle, nl) != 0)
                    continue;
                if (pos + nl + 1 < len && p[pos + nl] == '%' &&
                    p[pos + nl + 1] >= '0' && p[pos + nl + 1] <= '9') {
                    hit = p + pos + nl;
                    break;
                }
            }
        }
        if (!hit)
            continue;
        {
            size_t hl = 1;
            size_t owner = 0;
            size_t idx = 0;
            bool found = false;
            while (hit[hl] >= '0' && hit[hl] <= '9')
                hl++;
            for (idx = 0; idx < n; idx++) {
                if (pids[idx] == pid) {
                    owner = idx;
                    found = true;
                    break;
                }
            }
            if (found) {
                free(res[owner]);
                res[owner] = xstrndup(hit, hl);
            }
        }
    }
    free(lines);
    free(out);
    return res;
}

/* ------------------------------------------------------------------ */
/* pane ownership                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    bool set;
    int s0, s1;
    int proc; /* index into the procs array */
} MEntry;

PaneAgent *sl_agents_in_panes(Pane *panes, size_t npanes, size_t *nout)
{
    Proc *procs;
    size_t nprocs = 0;
    PaneAgent *out;

    procs = sl_list_processes(&nprocs);
    out = sl_agents_from(panes, npanes, procs, nprocs, nout);
    return out;
}

PaneAgent *sl_agents_from(Pane *panes, size_t npanes, Proc *procs,
                          size_t nprocs, size_t *nout)
{
    size_t i;
    IMap pane_of_pid, proc_of_pid;
    SMap pane_of_id;
    MEntry *matched;
    size_t *order = NULL, norder = 0;
    char **env = NULL;
    int *orphan = NULL;
    size_t norphan = 0;
    PaneAgent *out;

    *nout = 0;
    memset(&pane_of_pid, 0, sizeof pane_of_pid);
    memset(&proc_of_pid, 0, sizeof proc_of_pid);
    memset(&pane_of_id, 0, sizeof pane_of_id);

    for (i = 0; i < npanes; i++) {
        imap_put(&pane_of_pid, panes[i].pid, (int)i);
        smap_put(&pane_of_id, panes[i].pane_id, (int)i);
    }
    for (i = 0; i < nprocs; i++)
        imap_put(&proc_of_pid, procs[i].pid, (int)i);
    matched = xcalloc(npanes ? npanes : 1, sizeof *matched);
    out = xcalloc(nprocs ? nprocs : 1, sizeof *out);

    for (i = 0; i < nprocs; i++) {
        const Proc *pr = &procs[i];
        int pid;
        int seen = 0;
        int pane = -1;
        int s0, s1;

        if (!sl_looks_like_tui(pr))
            continue;
        pid = pr->pid;
        while (seen < 20) {
            int pi = imap_get(&proc_of_pid, pid);
            int hit;
            if (pi < 0)
                break;
            hit = imap_get(&pane_of_pid, pid);
            if (hit >= 0) {
                pane = hit;
                break;
            }
            pid = procs[pi].ppid;
            seen++;
        }
        if (pane < 0) {
            orphan = xrealloc(orphan, (norphan + 1) * sizeof *orphan);
            orphan[norphan++] = (int)i;
            continue;
        }
        s0 = 0;
        s1 = (pr->argc == 1) ? 0 : 1;
        if (!matched[pane].set || s0 < matched[pane].s0 ||
            (s0 == matched[pane].s0 && s1 < matched[pane].s1)) {
            if (!matched[pane].set) {
                order = xrealloc(order, (norder + 1) * sizeof *order);
                order[norder++] = (size_t)pane;
            }
            matched[pane].set = true;
            matched[pane].s0 = s0;
            matched[pane].s1 = s1;
            matched[pane].proc = (int)i;
        }
    }

    /* Fall back to TMUX_PANE for agents whose ancestry was detached. */
    if (norphan) {
        int *pids = xmalloc(norphan * sizeof *pids);
        for (i = 0; i < norphan; i++)
            pids[i] = procs[orphan[i]].pid;
        env = pane_env_map(pids, norphan);
        free(pids);
        for (i = 0; i < norphan; i++) {
            const Proc *pr = &procs[orphan[i]];
            const char *pane_id = env ? env[i] : NULL;
            int pane, s0, s1;
            if (!pane_id)
                continue;
            pane = smap_get(&pane_of_id, pane_id);
            if (pane < 0)
                continue;
            s0 = 1;
            s1 = (pr->argc == 1) ? 0 : 1;
            if (!matched[pane].set || s0 < matched[pane].s0 ||
                (s0 == matched[pane].s0 && s1 < matched[pane].s1)) {
                if (!matched[pane].set) {
                    order = xrealloc(order, (norder + 1) * sizeof *order);
                    order[norder++] = (size_t)pane;
                }
                matched[pane].set = true;
                matched[pane].s0 = s0;
                matched[pane].s1 = s1;
                matched[pane].proc = orphan[i];
            }
        }
    }

    for (i = 0; i < norder; i++) {
        int pane = (int)order[i];
        out[i].pane = pane;
        out[i].kind = sl_basename_ptr(procs[matched[pane].proc].argv[0]);
        out[i].proc = &procs[matched[pane].proc];
    }
    *nout = norder;
    free(order);
    free(matched);
    free(orphan);
    free(env);
    free(pane_of_pid.e);
    free(proc_of_pid.e);
    free(pane_of_id.e);
    return out;
}
