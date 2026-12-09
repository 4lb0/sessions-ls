/* match.c — pane/session pairing (session_arg, pane hints, match_group). */
#include "common.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

char *sl_pane_hint(const char *kind, const char *title_in, const char *path)
{
    char *title = sl_strip_dup(title_in ? title_in : "");

    if (kind && strcmp(kind, "opencode") == 0) {
        static const char *prefixes[2] = {"OC | ", "OC |"};
        size_t k;
        for (k = 0; k < 2; k++) {
            size_t pl = strlen(prefixes[k]);
            if (strncmp(title, prefixes[k], pl) == 0) {
                char *rest = sl_strip_dup(title + pl);
                free(title);
                return rest;
            }
        }
        free(title);
        return xstrdup("");
    }
    if (kind && strcmp(kind, "pi") == 0) {
        static const char prefix[] = "\xcf\x80 - "; /* "π - " */
        size_t pl = sizeof prefix - 1;
        char *rest;
        char *norm, *base;
        if (strncmp(title, prefix, pl) != 0) {
            free(title);
            return xstrdup("");
        }
        rest = sl_strip_dup(title + pl);
        free(title);
        norm = sl_normpath(path ? path : "");
        base = sl_basename(norm);
        free(norm);
        if (base[0] && strcmp(rest, base) == 0) {
            free(base);
            free(rest);
            return xstrdup("");
        }
        if (base[0]) {
            sbuf tail;
            sb_init(&tail);
            sb_adds(&tail, " - ");
            sb_adds(&tail, base);
            if (sl_ends_with(rest, tail.p)) {
                size_t keep = strlen(rest) - tail.len;
                char *trimmed = xstrndup(rest, keep);
                char *out;
                free(rest);
                out = sl_strip_dup(trimmed);
                free(trimmed);
                free(base);
                sb_free(&tail);
                return out;
            }
            sb_free(&tail);
        }
        free(base);
        return rest;
    }
    /* claude: re.sub(r"^[^\w]+", "", title).strip() */
    {
        size_t len = strlen(title), i = 0, start = 0;
        char *hint, *stripped;
        while (i < len) {
            size_t before = i;
            uint32_t cp = sl_utf8_next(title, len, &i);
            if (sl_is_word(cp))
                break;
            start = i;
            (void)before;
        }
        hint = xstrdup(title + start);
        free(title);
        stripped = sl_strip_dup(hint);
        free(hint);
        if (stripped[0] == '\0' || strcmp(stripped, "Claude Code") == 0) {
            free(stripped);
            return xstrdup("");
        }
        return stripped;
    }
}

bool sl_hint_matches(const char *title_in, const char *hint)
{
    char *title = sl_norm(title_in ? title_in : "");
    char *trimmed;
    bool result;

    if (!title[0]) {
        free(title);
        return false;
    }
    trimmed = sl_strip_dup(hint ? hint : "");
    if (sl_ends_with(trimmed, "\xe2\x80\xa6") || sl_ends_with(trimmed, "...")) {
        /* Python: norm(hint.rstrip().rstrip(".…")) as a prefix. */
        for (;;) {
            size_t l = strlen(trimmed);
            if (l >= 3 && memcmp(trimmed + l - 3, "\xe2\x80\xa6", 3) == 0) {
                trimmed[l - 3] = '\0';
                continue;
            }
            if (l >= 1 && trimmed[l - 1] == '.') {
                trimmed[l - 1] = '\0';
                continue;
            }
            break;
        }
        {
            char *prefix = sl_norm(trimmed);
            size_t pl = strlen(prefix);
            result = strncmp(title, prefix, pl) == 0;
            free(prefix);
        }
    } else {
        char *norm = sl_norm(trimmed);
        result = strcmp(title, norm) == 0;
        free(norm);
    }
    free(trimmed);
    free(title);
    return result;
}

char *sl_session_arg(const Proc *p, const char *kind)
{
    const char *flags[4];
    int nflags = 0, i;

    if (kind && strcmp(kind, "opencode") == 0) {
        flags[0] = "-s";
        flags[1] = "--session";
        nflags = 2;
    } else if (kind && strcmp(kind, "pi") == 0) {
        flags[0] = "--session";
        flags[1] = "--session-id";
        flags[2] = "--fork";
        nflags = 3;
    } else {
        flags[0] = "-r";
        flags[1] = "--resume";
        flags[2] = "--session-id";
        nflags = 3;
    }
    if (!p)
        return xstrdup("");
    for (i = 1; i < p->argc; i++) {
        int k;
        for (k = 0; k < nflags; k++) {
            size_t fl = strlen(flags[k]);
            if (strcmp(p->argv[i], flags[k]) == 0) {
                if (i + 1 < p->argc && p->argv[i + 1][0] != '-')
                    return xstrdup(p->argv[i + 1]);
            } else if (strncmp(p->argv[i], flags[k], fl) == 0 &&
                       p->argv[i][fl] == '=') {
                return xstrdup(p->argv[i] + fl + 1);
            }
        }
    }
    return xstrdup("");
}

bool sl_pi_continues(const Proc *p)
{
    int i;
    if (!p)
        return false;
    for (i = 1; i < p->argc; i++) {
        if (strcmp(p->argv[i], "-c") == 0 ||
            strcmp(p->argv[i], "--continue") == 0)
            return true;
    }
    return false;
}

bool sl_session_matches(const Session *cand, const char *sid)
{
    size_t sl;
    if (!cand || !sid || !sid[0])
        return false;
    sl = strlen(sid);
    if (cand->id && strcmp(cand->id, sid) == 0)
        return true;
    if (cand->path && strcmp(cand->path, sid) == 0)
        return true;
    if (sl >= 4 && cand->id && strncmp(cand->id, sid, sl) == 0)
        return true;
    return false;
}

static bool id_used(SMap *used, const char *id)
{
    if (!id)
        return true;
    return smap_get(used, id) >= 0;
}

typedef struct {
    int member;
    int pane;
    char *hint;
} Unmatched;

typedef struct {
    double delta;
    int pane;
    const Session *cand;
} Pair;

void sl_match_group(const PaneAgent *members, size_t n, const char *kind,
                    const SessList *local, const SessList *everything,
                    SMap *used, const Pane *panes, PaneMatch *out)
{
    Unmatched *unmatched = xmalloc((n ? n : 1) * sizeof *unmatched);
    size_t nmatched = 0, i;

    /* 1. explicit session id on the command line */
    for (i = 0; i < n; i++) {
        char *sid = sl_session_arg(members[i].proc, kind);
        const Session *hit = NULL;
        if (sid[0]) {
            size_t j;
            for (j = 0; everything && j < everything->len; j++) {
                if (sl_session_matches(everything->items[j], sid)) {
                    hit = everything->items[j];
                    break;
                }
            }
            if (hit && !id_used(used, hit->id)) {
                out[members[i].pane].session = (Session *)hit;
                out[members[i].pane].confirmed = true;
                smap_put(used, hit->id, 1);
                free(sid);
                continue;
            }
        }
        free(sid);
        unmatched[nmatched].member = (int)i;
        unmatched[nmatched].pane = members[i].pane;
        unmatched[nmatched].hint = NULL;
        nmatched++;
    }

    /* 2. `pi -c`, then the pane title */
    {
        size_t write = 0;
        Unmatched *still = xmalloc((nmatched ? nmatched : 1) * sizeof *still);
        for (i = 0; i < nmatched; i++) {
            int pane = unmatched[i].pane;
            const PaneAgent *member = &members[unmatched[i].member];
            char *hint;
            const Session *hit = NULL;
            size_t j;

            if (kind && strcmp(kind, "pi") == 0 &&
                sl_pi_continues(member->proc) && local && local->len) {
                for (j = 0; j < local->len; j++) {
                    if (!id_used(used, local->items[j]->id)) {
                        hit = local->items[j];
                        break;
                    }
                }
                if (hit) {
                    out[pane].session = (Session *)hit;
                    out[pane].confirmed = true;
                    smap_put(used, hit->id, 1);
                    continue;
                }
            }
            hint = sl_pane_hint(kind, panes[pane].title, panes[pane].path);
            if (hint[0]) {
                if (local) {
                    for (j = 0; j < local->len; j++) {
                        if (id_used(used, local->items[j]->id))
                            continue;
                        if (sl_hint_matches(local->items[j]->title, hint)) {
                            hit = local->items[j];
                            break;
                        }
                    }
                }
                if (!hit && everything) {
                    for (j = 0; j < everything->len; j++) {
                        if (id_used(used, everything->items[j]->id))
                            continue;
                        if (sl_hint_matches(everything->items[j]->title, hint)) {
                            hit = everything->items[j];
                            break;
                        }
                    }
                }
            }
            if (hit) {
                out[pane].session = (Session *)hit;
                out[pane].confirmed = true;
                smap_put(used, hit->id, 1);
                free(hint);
                continue;
            }
            still[write].member = unmatched[i].member;
            still[write].pane = pane;
            still[write].hint = hint;
            write++;
        }
        free(unmatched);
        unmatched = still;
        nmatched = write;
    }

    /* 3. untitled panes: a session created after the agent started */
    {
        Pair *pairs = NULL;
        size_t npairs = 0, cap = 0;
        for (i = 0; i < nmatched; i++) {
            const Proc *proc = members[unmatched[i].member].proc;
            double started;
            size_t j;
            if (unmatched[i].hint[0])
                continue;
            if (!proc || !proc->started)
                continue;
            started = proc->started;
            for (j = 0; local && j < local->len; j++) {
                const Session *cand = local->items[j];
                double created = cand->created;
                if (id_used(used, cand->id) || created == 0.0)
                    continue;
                if (created < started - 5.0)
                    continue;
                if (npairs == cap) {
                    cap = cap ? cap * 2 : 8;
                    pairs = xrealloc(pairs, cap * sizeof *pairs);
                }
                pairs[npairs].delta = fabs(created - started);
                pairs[npairs].pane = unmatched[i].pane;
                pairs[npairs].cand = cand;
                npairs++;
            }
        }
        /* stable insertion sort by delta */
        for (i = 1; i < npairs; i++) {
            Pair tmp = pairs[i];
            size_t j = i;
            while (j > 0 && pairs[j - 1].delta > tmp.delta) {
                pairs[j] = pairs[j - 1];
                j--;
            }
            pairs[j] = tmp;
        }
        for (i = 0; i < npairs; i++) {
            if (out[pairs[i].pane].session)
                continue;
            if (id_used(used, pairs[i].cand->id))
                continue;
            out[pairs[i].pane].session = (Session *)pairs[i].cand;
            out[pairs[i].pane].confirmed = false;
            smap_put(used, pairs[i].cand->id, 1);
        }
        free(pairs);
    }

    /* 4. a title that did not match: newest free session in the directory */
    for (i = 0; i < nmatched; i++) {
        size_t j;
        if (out[unmatched[i].pane].session || !unmatched[i].hint[0])
            continue;
        for (j = 0; local && j < local->len; j++) {
            if (id_used(used, local->items[j]->id))
                continue;
            out[unmatched[i].pane].session = (Session *)local->items[j];
            out[unmatched[i].pane].confirmed = false;
            smap_put(used, local->items[j]->id, 1);
            break;
        }
    }

    for (i = 0; i < nmatched; i++)
        free(unmatched[i].hint);
    free(unmatched);
}
