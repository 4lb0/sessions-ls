/* oc.c — opencode session index (SQLite, recursive CTE + legacy fallback). */
#include "common.h"

#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>

/* The exact statements from the Python source.  Keeping them verbatim keeps
 * the row order (and therefore the tie-breaking of every later sort) the
 * same as the reference implementation. */
static const char *SQL_TREE =
    "WITH RECURSIVE roots AS (\n"
    "                    SELECT id, title, slug, directory, time_created,\n"
    "                           time_updated, time_busy, time_idle, "
    "idle_outcome,\n"
    "                           time_viewed, parent_id\n"
    "                    FROM session_v2\n"
    "                    WHERE parent_id IS NULL AND time_archived IS NULL\n"
    "                    ORDER BY time_updated DESC\n"
    "                    LIMIT 500\n"
    "                ), tree(root_id, id, parent_id, title, slug, directory,\n"
    "                        time_created, time_updated, time_busy, time_idle,\n"
    "                        idle_outcome, time_viewed) AS (\n"
    "                    SELECT id, id, parent_id, title, slug, directory,\n"
    "                           time_created, time_updated, time_busy, "
    "time_idle,\n"
    "                           idle_outcome, time_viewed\n"
    "                    FROM roots\n"
    "                    UNION ALL\n"
    "                    SELECT tree.root_id, s.id, s.parent_id, s.title, "
    "s.slug,\n"
    "                           s.directory, s.time_created, s.time_updated,\n"
    "                           s.time_busy, s.time_idle, s.idle_outcome,\n"
    "                           s.time_viewed\n"
    "                    FROM session_v2 s JOIN tree ON s.parent_id = "
    "tree.id\n"
    "                    WHERE s.time_archived IS NULL\n"
    "                )\n"
    "                SELECT * FROM tree\n";

static const char *SQL_LEGACY =
    "SELECT id AS root_id, id, parent_id, title, slug, directory,\n"
    "                           time_created, time_updated, NULL AS time_busy,\n"
    "                           NULL AS time_idle, NULL AS idle_outcome,\n"
    "                           NULL AS time_viewed\n"
    "                    FROM session\n"
    "                    WHERE parent_id IS NULL AND time_archived IS NULL\n"
    "                    ORDER BY time_updated DESC LIMIT 500\n";

typedef struct {
    char *root_id;
    char *id;
    char *title;
    char *slug;
    char *directory;
    int64_t time_created;
    int64_t time_updated;
    int64_t time_busy;
    int64_t time_idle;
    int64_t time_viewed;
} OcRow;

static char *col_text(sqlite3_stmt *st, int i)
{
    const unsigned char *p;
    if (sqlite3_column_type(st, i) == SQLITE_NULL)
        return NULL;
    p = sqlite3_column_text(st, i);
    if (!p)
        return NULL;
    return xstrdup((const char *)p);
}

static int64_t col_i64(sqlite3_stmt *st, int i)
{
    if (sqlite3_column_type(st, i) == SQLITE_NULL)
        return 0;
    return (int64_t)sqlite3_column_int64(st, i);
}

static OcRow *read_rows(sqlite3 *db, const char *sql, size_t *n)
{
    sqlite3_stmt *st = NULL;
    OcRow *rows = NULL;
    size_t cap = 0, count = 0;
    int rc;

    *n = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
        return NULL;
    for (;;) {
        rc = sqlite3_step(st);
        if (rc == SQLITE_DONE)
            break;
        if (rc != SQLITE_ROW) {
            /* Any error discards the partial result and triggers the
             * fallback, like the Python exception would. */
            size_t k;
            for (k = 0; k < count; k++) {
                free(rows[k].root_id);
                free(rows[k].id);
                free(rows[k].title);
                free(rows[k].slug);
                free(rows[k].directory);
            }
            free(rows);
            sqlite3_finalize(st);
            return NULL;
        }
        if (count == cap) {
            cap = cap ? cap * 2 : 128;
            rows = xrealloc(rows, cap * sizeof *rows);
        }
        memset(&rows[count], 0, sizeof rows[count]);
        rows[count].root_id = col_text(st, 0);
        rows[count].id = col_text(st, 1);
        rows[count].title = col_text(st, 3);
        rows[count].slug = col_text(st, 4);
        rows[count].directory = col_text(st, 5);
        rows[count].time_created = col_i64(st, 6);
        rows[count].time_updated = col_i64(st, 7);
        rows[count].time_busy = col_i64(st, 8);
        rows[count].time_idle = col_i64(st, 9);
        rows[count].time_viewed = col_i64(st, 11);
        count++;
    }
    sqlite3_finalize(st);
    *n = count;
    return rows;
}

static void free_rows(OcRow *rows, size_t n)
{
    size_t i;
    if (!rows)
        return;
    for (i = 0; i < n; i++) {
        free(rows[i].root_id);
        free(rows[i].id);
        free(rows[i].title);
        free(rows[i].slug);
        free(rows[i].directory);
    }
    free(rows);
}

static bool oc_is_working(const OcRow *r, double now)
{
    int64_t busy = r->time_busy;
    int64_t idle = r->time_idle;
    if (busy && busy > idle) {
        int64_t last = busy > r->time_updated ? busy : r->time_updated;
        return now - (double)last / 1000.0 < 2.0 * 3600.0;
    }
    return false;
}

static double oc_activity(const OcRow *r)
{
    if (r->time_updated)
        return (double)r->time_updated / 1000.0;
    if (r->time_busy)
        return (double)r->time_busy / 1000.0;
    if (r->time_idle)
        return (double)r->time_idle / 1000.0;
    if (r->time_created)
        return (double)r->time_created / 1000.0;
    return 0.0;
}

void sesslist_push(SessList *l, Session *s)
{
    if (l->len == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 16;
        l->items = xrealloc(l->items, l->cap * sizeof *l->items);
    }
    l->items[l->len++] = s;
}

void sesslist_free(SessList *l)
{
    if (!l)
        return;
    free(l->items);
    l->items = NULL;
    l->len = l->cap = 0;
}

static SessList *new_list(void)
{
    SessList *l = xcalloc(1, sizeof *l);
    return l;
}

SessList *sl_opencode_sessions(void)
{
    const char *db_path = sl_opencode_db_path();
    sqlite3 *db = NULL;
    char *uri;
    OcRow *rows = NULL;
    size_t n = 0, i;
    SessList *list = new_list();
    double now;
    SMap by_root;
    char **root_ids = NULL;
    bool *working = NULL;
    size_t nroots = 0;

    memset(&by_root, 0, sizeof by_root);
    if (!sl_exists(db_path))
        return list;
    {
        sbuf b;
        sb_init(&b);
        sb_adds(&b, "file:");
        sb_adds(&b, db_path);
        sb_adds(&b, "?mode=ro");
        uri = sb_take(&b);
    }
    if (sqlite3_open_v2(uri, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI,
                        NULL) != SQLITE_OK) {
        free(uri);
        if (db)
            sqlite3_close(db);
        return list;
    }
    free(uri);
    (void)sqlite3_busy_timeout(db, 2000);
    if (sqlite3_exec(db, "PRAGMA query_only=1", NULL, NULL, NULL) !=
        SQLITE_OK) {
        sqlite3_close(db);
        return list;
    }
    rows = read_rows(db, SQL_TREE, &n);
    if (!rows)
        rows = read_rows(db, SQL_LEGACY, &n);
    sqlite3_close(db);
    if (!rows || n == 0) {
        free_rows(rows, n);
        return list;
    }

    now = sl_now();
    for (i = 0; i < n; i++) {
        const OcRow *r = &rows[i];
        bool is_root;
        if (r->root_id == NULL && r->id == NULL)
            is_root = true;
        else if (r->root_id && r->id)
            is_root = (strcmp(r->root_id, r->id) == 0);
        else
            is_root = false;

        if (is_root) {
            Session *s = xcalloc(1, sizeof *s);
            s->id = xstrdup(r->id ? r->id : "");
            s->title = xstrdup(r->title ? r->title : "");
            s->slug = xstrdup(r->slug ? r->slug : "");
            s->directory = xstrdup(r->directory ? r->directory : "");
            s->time_created = r->time_created;
            s->time_updated = r->time_updated;
            s->time_busy = r->time_busy;
            s->time_idle = r->time_idle;
            s->time_viewed = r->time_viewed;
            s->activity = oc_activity(r);
            s->created = (double)r->time_created / 1000.0;
            working = xrealloc(working, (nroots + 1) * sizeof *working);
            root_ids = xrealloc(root_ids, (nroots + 1) * sizeof *root_ids);
            working[nroots] = oc_is_working(r, now);
            root_ids[nroots] = xstrdup(r->root_id ? r->root_id : "");
            sesslist_push(list, s);
            smap_put(&by_root, root_ids[nroots], (int)nroots);
            nroots++;
        } else {
            int idx = r->root_id ? smap_get(&by_root, r->root_id) : -1;
            double act;
            if (idx < 0)
                continue;
            if (oc_is_working(r, now))
                working[idx] = true;
            act = oc_activity(r);
            if (act > list->items[idx]->activity)
                list->items[idx]->activity = act;
        }
    }
    for (i = 0; i < nroots; i++)
        list->items[i]->status = working[i] ? "working" : "awaiting";
    free(by_root.e);
    free(root_ids);
    free(working);
    free_rows(rows, n);
    return list;
}

SessList *sl_opencode_local(const SessList *all, const char *directory)
{
    SessList *hits = new_list();
    char *dir = sl_normpath(directory);
    size_t i;

    if (!all)
        goto done;
    for (i = 0; i < all->len; i++) {
        Session *s = all->items[i];
        char *sd = sl_normpath(s->directory ? s->directory : "");
        if (strcmp(sd, dir) == 0)
            sesslist_push(hits, s);
        free(sd);
    }
    /* sort(key=(time_viewed, time_updated), reverse=True), stable */
    for (i = 1; i < hits->len; i++) {
        Session *tmp = hits->items[i];
        size_t j = i;
        while (j > 0) {
            Session *prev = hits->items[j - 1];
            bool before;
            if (prev->time_viewed != tmp->time_viewed)
                before = prev->time_viewed < tmp->time_viewed;
            else
                before = prev->time_updated < tmp->time_updated;
            if (!before)
                break;
            hits->items[j] = prev;
            j--;
        }
        hits->items[j] = tmp;
    }
done:
    free(dir);
    return hits;
}

