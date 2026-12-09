/* paths.c — the three index roots and the shared "newest jsonl" listing. */
#include "common.h"

#include <dirent.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *sl_home_dir(void)
{
    static const char *home = NULL;
    if (home)
        return home;
    home = getenv("HOME");
    if (!home || !*home) {
        struct passwd *pw = getpwuid(getuid());
        home = (pw && pw->pw_dir) ? pw->pw_dir : "/";
    }
    return home;
}

static const char *cached_join(const char **cache, const char *name,
                               const char *suffix)
{
    const char *v;
    if (*cache)
        return *cache;
    v = getenv(name);
    if (v && *v) {
        *cache = v;
    } else {
        *cache = sl_join(sl_home_dir(), suffix);
    }
    return *cache;
}

const char *sl_opencode_db_path(void)
{
    static const char *cache = NULL;
    return cached_join(&cache, "SESSION_LS_OPENCODE_DB",
                       ".local/share/opencode/opencode.db");
}

const char *sl_claude_projects_dir(void)
{
    static const char *cache = NULL;
    return cached_join(&cache, "SESSION_LS_CLAUDE_DIR", ".claude/projects");
}

const char *sl_pi_sessions_dir(void)
{
    static const char *cache = NULL;
    return cached_join(&cache, "SESSION_LS_PI_DIR", ".pi/agent/sessions");
}

typedef struct {
    char *path;
    double mtime;
} Cand;

char **sl_recent_jsonl(const char *dir, size_t limit, size_t *n)
{
    DIR *d;
    struct dirent *de;
    Cand *cands = NULL;
    size_t nc = 0, cap = 0, i, keep;
    char **out;

    *n = 0;
    if (!dir || !*dir)
        return NULL;
    d = opendir(dir);
    if (!d)
        return NULL;
    while ((de = readdir(d)) != NULL) {
        size_t nl = strlen(de->d_name);
        char *full;
        sl_stat_t st;
        if (nl <= 6 || strcmp(de->d_name + nl - 6, ".jsonl") != 0)
            continue;
        full = sl_join(dir, de->d_name);
        if (!sl_stat_path(full, &st)) {
            free(full);
            continue;
        }
        if (nc == cap) {
            cap = cap ? cap * 2 : 16;
            cands = xrealloc(cands, cap * sizeof *cands);
        }
        cands[nc].path = full;
        cands[nc].mtime = st.mtime;
        nc++;
    }
    closedir(d);
    /* Stable insertion sort, mtime descending (sorted(reverse=True) is
     * stable: equal keys keep the readdir order). */
    for (i = 1; i < nc; i++) {
        Cand tmp = cands[i];
        size_t j = i;
        while (j > 0 && cands[j - 1].mtime < tmp.mtime) {
            cands[j] = cands[j - 1];
            j--;
        }
        cands[j] = tmp;
    }
    keep = nc < limit ? nc : limit;
    out = xmalloc((keep ? keep : 1) * sizeof *out);
    for (i = 0; i < keep; i++)
        out[i] = cands[i].path;
    for (i = keep; i < nc; i++)
        free(cands[i].path);
    free(cands);
    *n = keep;
    return out;
}
