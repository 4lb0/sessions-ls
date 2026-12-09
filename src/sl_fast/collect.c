/* collect.c — the collect() pipeline: panes -> agents -> sorted rows. */
#include "common.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const char *kind;
    char *key;
    char *dir;
    int *members; /* indices into the PaneAgent array */
    size_t n, cap;
} Group;

typedef struct {
    char *key;
    SessList *list;
} CandSlot;

static void group_add(Group *g, int member)
{
    if (g->n == g->cap) {
        g->cap = g->cap ? g->cap * 2 : 4;
        g->members = xrealloc(g->members, g->cap * sizeof *g->members);
    }
    g->members[g->n++] = member;
}

static double stat_mtime(const char *path)
{
    sl_stat_t st;
    if (!path || !*path)
        return 0.0;
    if (!sl_stat_path(path, &st))
        return 0.0;
    return st.mtime;
}

static char *cwd_or(const char *path)
{
    if (path && path[0])
        return xstrdup(path);
    {
        char buf[4096];
        if (getcwd(buf, sizeof buf))
            return xstrdup(buf);
    }
    return xstrdup("");
}

/* One read of each project directory per run (the pi guess loop asks again). */
static SessList *candidates_for(CandSlot **slots, size_t *nslots, SMap *index,
                                const char *key,
                                SessList *(*load)(const char *))
{
    int hit = smap_get(index, key);
    if (hit >= 0)
        return (*slots)[hit].list;
    *slots = xrealloc(*slots, (*nslots + 1) * sizeof **slots);
    (*slots)[*nslots].key = xstrdup(key);
    (*slots)[*nslots].list = load(key);
    smap_put(index, (*slots)[*nslots].key, (int)*nslots);
    (*nslots)++;
    return (*slots)[*nslots - 1].list;
}

static SessList *group_local(Group *g, CandSlot **slots, size_t *nslots,
                             SMap *index)
{
    if (strcmp(g->kind, "opencode") == 0)
        return NULL; /* handled by the caller */
    if (strcmp(g->kind, "pi") == 0) {
        char *project = sl_pi_project_dir(g->dir);
        SessList *list = NULL;
        if (project)
            list = candidates_for(slots, nslots, index, project,
                                  sl_pi_candidates);
        free(project);
        return list;
    }
    {
        char *project = sl_claude_project_dir(g->dir);
        SessList *list = NULL;
        if (project)
            list = candidates_for(slots, nslots, index, project,
                                  sl_claude_candidates);
        free(project);
        return list;
    }
}

Agent *sl_collect(size_t *n)
{
    PaneList pl;
    PaneAgent *members = NULL;
    size_t nmen = 0;
    Group *groups = NULL;
    size_t ngroups = 0, gcap = 0;
    SMap group_index;
    SMap used;
    PaneMatch *matches;
    SessList *oc;
    Agent *agents;
    CandSlot *ccache = NULL;
    size_t nccache = 0;
    SMap ccache_index;
    size_t i, j;

    *n = 0;
    memset(&group_index, 0, sizeof group_index);
    memset(&used, 0, sizeof used);
    memset(&ccache_index, 0, sizeof ccache_index);

    /* The process snapshot used to be the expensive part (`ps` costs ~1 ms
     * per process on macOS).  It is native now, so `tmux list-panes` is
     * started first and the snapshot plus the sqlite index run while it
     * works.  SL_FAST_PS=1 (or a platform without a backend) keeps the old
     * `ps -eo ...` path, run concurrently with tmux as before. */
    {
        char *fmt = sl_panes_format();
        char *pane_argv[6];
        SlJob pane_job;
        size_t nprocs = 0;
        Proc *procs = NULL;

        pane_argv[0] = (char *)"tmux";
        pane_argv[1] = (char *)"list-panes";
        pane_argv[2] = (char *)"-a";
        pane_argv[3] = (char *)"-F";
        pane_argv[4] = fmt;
        pane_argv[5] = NULL;
        pane_job.argv = pane_argv;

        if (sl_native_available()) {
            SlRun run;
            sl_run_begin(&run, &pane_job, 1, 5000);
            procs = sl_native_processes(&nprocs);
            oc = sl_opencode_sessions();
            sl_run_end(&run);
            if (!procs || nprocs == 0) {
                /* Backend unavailable at run time: transparent ps fallback. */
                free(procs);
                procs = sl_list_processes(&nprocs);
            }
        } else {
            char *ps_argv[4];
            SlJob jobs[2];

            ps_argv[0] = (char *)"ps";
            ps_argv[1] = (char *)"-eo";
            ps_argv[2] = (char *)"pid=,ppid=,lstart=,command=";
            ps_argv[3] = NULL;
            jobs[0] = pane_job;
            jobs[1].argv = ps_argv;
            sl_run_many(jobs, 2, 5000);
            procs = sl_parse_processes(jobs[1].out, jobs[1].outlen, &nprocs);
            free(jobs[1].out);
            pane_job.out = jobs[0].out;
            pane_job.outlen = jobs[0].outlen;
            oc = sl_opencode_sessions();
        }
        free(fmt);
        pl = sl_parse_panes(pane_job.out, pane_job.outlen);
        members = sl_agents_from(pl.items, pl.n, procs, nprocs, &nmen);
    }
    matches = xcalloc(pl.n ? pl.n : 1, sizeof *matches);
    agents = xcalloc(nmen ? nmen : 1, sizeof *agents);

    for (i = 0; i < nmen; i++) {
        char *dir = cwd_or(pl.items[members[i].pane].path);
        char *ndir = sl_normpath(dir);
        sbuf key;
        int gi;
        free(dir);
        sb_init(&key);
        sb_adds(&key, members[i].kind);
        sb_addc(&key, SL_SEP);
        sb_adds(&key, ndir);
        gi = smap_get(&group_index, key.p);
        if (gi < 0) {
            if (ngroups == gcap) {
                gcap = gcap ? gcap * 2 : 8;
                groups = xrealloc(groups, gcap * sizeof *groups);
            }
            memset(&groups[ngroups], 0, sizeof groups[ngroups]);
            groups[ngroups].kind = members[i].kind;
            groups[ngroups].key = sb_take(&key);
            groups[ngroups].dir = ndir;
            ndir = NULL;
            smap_put(&group_index, groups[ngroups].key, (int)ngroups);
            gi = (int)ngroups;
            ngroups++;
        }
        group_add(&groups[gi], (int)i);
        sb_free(&key);
        free(ndir);
    }

    for (i = 0; i < ngroups; i++) {
        Group *g = &groups[i];
        PaneAgent *gm = xmalloc(g->n * sizeof *gm);
        for (j = 0; j < g->n; j++)
            gm[j] = members[g->members[j]];

        if (strcmp(g->kind, "opencode") == 0) {
            SessList *local = sl_opencode_local(oc, g->dir);
            sl_match_group(gm, g->n, g->kind, local, oc, &used, pl.items,
                           matches);
            sesslist_free(local);
            free(local);
        } else {
            static SessList empty;
            SessList *local = group_local(g, &ccache, &nccache,
                                          &ccache_index);
            if (!local)
                local = &empty;
            sl_match_group(gm, g->n, g->kind, local, local, &used, pl.items,
                           matches);
        }
        free(gm);
    }

    /* pi rewrites its argv ("pi", flags gone), so a lone pi pane in a
     * directory gets the newest free session there, marked as a guess. */
    for (i = 0; i < ngroups; i++) {
        Group *g = &groups[i];
        SessList *local;
        int pane;
        size_t k;

        if (strcmp(g->kind, "pi") != 0 || g->n != 1)
            continue;
        pane = members[g->members[0]].pane;
        if (matches[pane].session)
            continue;
        local = group_local(g, &ccache, &nccache, &ccache_index);
        if (!local)
            continue;
        for (k = 0; k < local->len; k++) {
            const char *id = local->items[k]->id;
            if (id && smap_get(&used, id) >= 0)
                continue;
            matches[pane].session = local->items[k];
            matches[pane].confirmed = false;
            if (id)
                smap_put(&used, id, 1);
            break;
        }
    }

    for (i = 0; i < nmen; i++) {
        const PaneAgent *m = &members[i];
        Pane *pane = &pl.items[m->pane];
        char *pdir = cwd_or(pane->path);
        char *hint = sl_pane_hint(m->kind, pane->title, pane->path);
        PaneMatch *pm = &matches[m->pane];
        Agent *a = &agents[i];

        memset(a, 0, sizeof *a);
        a->pane = *pane;
        a->kind = m->kind;
        if (pm->session) {
            Session *s = pm->session;
            if (s->title && s->title[0])
                a->name = xstrdup(s->title);
            else if (hint[0])
                a->name = xstrdup(hint);
            else if (s->slug && s->slug[0])
                a->name = xstrdup(s->slug);
            else
                a->name = xstrdup("new session");
            a->status = (s->status && s->status[0]) ? s->status : "awaiting";
            a->activity = s->activity;
            a->session_id = xstrdup(s->id ? s->id : "");
            a->transcript = xstrdup(s->path ? s->path : "");
            a->confirmed = pm->confirmed;
        } else {
            a->name = xstrdup(hint[0] ? hint : "new session");
            a->status = "unknown";
            a->activity = (m->proc && m->proc->started) ? m->proc->started
                                                        : stat_mtime(pdir);
            a->session_id = xstrdup("");
            a->transcript = xstrdup("");
            a->confirmed = false;
        }
        free(pdir);
        free(hint);
    }

    /* Interactive dialogs outrank "working"/"unknown": a visible prompt
     * means the agent is blocked waiting for the user.  The captures are
     * independent, so they run concurrently (tmux serialises them anyway). */
    {
        size_t waiting = 0, k = 0;
        SlJob *jobs;

        for (i = 0; i < nmen; i++) {
            if (strcmp(agents[i].status, "working") == 0 ||
                strcmp(agents[i].status, "unknown") == 0)
                waiting++;
        }
        jobs = xcalloc(waiting ? waiting : 1, sizeof *jobs);
        for (i = 0; i < nmen; i++) {
            if (strcmp(agents[i].status, "working") != 0 &&
                strcmp(agents[i].status, "unknown") != 0)
                continue;
            jobs[k].argv = xmalloc(8 * sizeof *jobs[k].argv);
            jobs[k].argv[0] = (char *)"tmux";
            jobs[k].argv[1] = (char *)"capture-pane";
            jobs[k].argv[2] = (char *)"-p";
            jobs[k].argv[3] = (char *)"-t";
            jobs[k].argv[4] = agents[i].pane.pane_id;
            jobs[k].argv[5] = (char *)"-S";
            jobs[k].argv[6] = (char *)"-12";
            jobs[k].argv[7] = NULL;
            k++;
        }
        if (waiting)
            sl_run_many(jobs, waiting, 5000);
        k = 0;
        for (i = 0; i < nmen; i++) {
            char *prompt;
            if (strcmp(agents[i].status, "working") != 0 &&
                strcmp(agents[i].status, "unknown") != 0)
                continue;
            prompt = sl_pane_prompt_text(jobs[k].out, jobs[k].outlen);
            free(jobs[k].argv);
            free(jobs[k].out);
            if (prompt[0]) {
                char *lower = sl_ascii_lower(prompt);
                if (sl_is_approval(lower))
                    agents[i].status = "approval";
                else if (sl_is_question(lower))
                    agents[i].status = "question";
                free(lower);
            }
            free(prompt);
            k++;
        }
        free(jobs);
    }

    /* Stable sort by activity, most recent first. */
    for (i = 1; i < nmen; i++) {
        Agent tmp = agents[i];
        size_t k = i;
        while (k > 0) {
            double prev = agents[k - 1].activity ? agents[k - 1].activity : 0.0;
            double cur = tmp.activity ? tmp.activity : 0.0;
            if (prev >= cur)
                break;
            agents[k] = agents[k - 1];
            k--;
        }
        agents[k] = tmp;
    }

    for (i = 0; i < ngroups; i++) {
        free(groups[i].members);
        free(groups[i].key);
        free(groups[i].dir);
    }
    free(groups);
    free(group_index.e);
    for (i = 0; i < nccache; i++) {
        SessList *l = ccache[i].list;
        size_t k;
        for (k = 0; k < l->len; k++) {
            Session *s = l->items[k];
            free(s->id);
            free(s->title);
            free(s->slug);
            free(s->directory);
            free(s->path);
            free(s);
        }
        sesslist_free(l);
        free(l);
        free(ccache[i].key);
    }
    free(ccache);
    free(ccache_index.e);
    free(used.e);
    free(matches);
    free(members);
    *n = nmen;
    return agents;
}
