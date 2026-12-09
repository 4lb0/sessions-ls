/* tmux.c — `list-panes` parsing and the last lines of a pane. */
#include "common.h"

#include <stdlib.h>
#include <string.h>

/* Python int(): optional spaces, optional sign, digits, trailing spaces. */
static bool py_int(const char *s, size_t n, int *out)
{
    size_t i = 0;
    bool neg = false;
    long v = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t'))
        i++;
    if (i < n && (s[i] == '+' || s[i] == '-')) {
        neg = (s[i] == '-');
        i++;
    }
    if (i >= n)
        return false;
    {
        size_t digits = 0;
        while (i < n && s[i] >= '0' && s[i] <= '9') {
            if (v > 100000000L)
                return false;
            v = v * 10 + (s[i] - '0');
            i++;
            digits++;
        }
        if (!digits)
            return false;
    }
    while (i < n && (s[i] == ' ' || s[i] == '\t'))
        i++;
    if (i != n)
        return false;
    *out = (int)(neg ? -v : v);
    return true;
}

char *sl_panes_format(void)
{
    static const char *fields[9] = {
        "#{pane_id}",          "#{session_name}",     "#{window_index}",
        "#{pane_index}",       "#{pane_pid}",         "#{pane_current_command}",
        "#{pane_title}",       "#{pane_current_path}", "#{pane_active}",
    };
    sbuf fmt;
    size_t i;
    sb_init(&fmt);
    for (i = 0; i < 9; i++) {
        if (i)
            sb_addc(&fmt, SL_SEP);
        sb_adds(&fmt, fields[i]);
    }
    return sb_take(&fmt);
}

PaneList sl_parse_panes(char *out, size_t olen)
{
    PaneList pl;
    size_t i, cap = 0, n = 0;
    SlLine *lines;
    size_t nlines = 0;

    pl.items = NULL;
    pl.n = 0;
    pl.raw = out;
    if (!out || olen == 0)
        return pl;
    lines = sl_split_lines(out, olen, &nlines, false, false);
    for (i = 0; i < nlines; i++) {
        const char *p = lines[i].p;
        size_t left = lines[i].n;
        const char *parts[16];
        size_t plens[16];
        size_t nparts = 0;
        int window, index, pid;

        while (nparts < 16) {
            const char *sep = NULL;
            size_t j;
            for (j = 0; j < left; j++) {
                if (p[j] == SL_SEP) {
                    sep = p + j;
                    break;
                }
            }
            parts[nparts] = p;
            plens[nparts] = sep ? (size_t)(sep - p) : left;
            nparts++;
            if (!sep)
                break;
            left -= (size_t)(sep - p) + 1;
            p = sep + 1;
        }
        if (nparts < 9)
            continue;
        if (!py_int(parts[2], plens[2], &window) ||
            !py_int(parts[3], plens[3], &index) ||
            !py_int(parts[4], plens[4], &pid))
            continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            pl.items = xrealloc(pl.items, cap * sizeof *pl.items);
        }
        memset(&pl.items[n], 0, sizeof pl.items[n]);
        pl.items[n].pane_id = xstrndup(parts[0], plens[0]);
        pl.items[n].session = xstrndup(parts[1], plens[1]);
        pl.items[n].window = window;
        pl.items[n].index = index;
        pl.items[n].pid = pid;
        pl.items[n].command = xstrndup(parts[5], plens[5]);
        pl.items[n].title = xstrndup(parts[6], plens[6]);
        pl.items[n].path = xstrndup(parts[7], plens[7]);
        pl.items[n].active = (plens[8] == 1 && parts[8][0] == '1');
        n++;
    }
    free(lines);
    pl.n = n;
    return pl;
}

PaneList sl_list_panes(void)
{
    char *fmt = sl_panes_format();
    char *argv[6];
    char *out = NULL;
    size_t olen = 0;

    argv[0] = (char *)"tmux";
    argv[1] = (char *)"list-panes";
    argv[2] = (char *)"-a";
    argv[3] = (char *)"-F";
    argv[4] = fmt;
    argv[5] = NULL;
    (void)sl_run(argv, &out, &olen);
    free(fmt);
    return sl_parse_panes(out, olen);
}

char *sl_pane_prompt_text(const char *out, size_t olen)
{
    SlLine *lines;
    size_t nlines = 0, i, kept = 0;
    SlLine *keep = NULL;
    sbuf res;

    sb_init(&res);
    if (!out || olen == 0)
        return sb_take(&res);
    lines = sl_split_lines(out, olen, &nlines, false, false);
    keep = xmalloc((nlines ? nlines : 1) * sizeof *keep);
    for (i = 0; i < nlines; i++) {
        size_t a, b;
        sl_strip_bounds_n(lines[i].p, lines[i].n, &a, &b);
        if (b > a)
            keep[kept++] = lines[i];
    }
    if (kept > 10) {
        memmove(keep, keep + (kept - 10), 10 * sizeof *keep);
        kept = 10;
    }
    for (i = 0; i < kept; i++) {
        if (i)
            sb_addc(&res, '\n');
        sb_add(&res, keep[i].p, keep[i].n);
    }
    free(keep);
    free(lines);
    return sb_take(&res);
}

char *sl_pane_prompt(const char *pane_id)
{
    char *argv[8];
    char *out = NULL;
    size_t olen = 0;
    char *text;

    argv[0] = (char *)"tmux";
    argv[1] = (char *)"capture-pane";
    argv[2] = (char *)"-p";
    argv[3] = (char *)"-t";
    argv[4] = (char *)pane_id;
    argv[5] = (char *)"-S";
    argv[6] = (char *)"-12";
    argv[7] = NULL;
    (void)sl_run(argv, &out, &olen);
    text = sl_pane_prompt_text(out, olen);
    free(out);
    return text;
}
