/* util.c — allocation, buffers, hashes, paths, stat and time helpers. */
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* allocation                                                          */
/* ------------------------------------------------------------------ */

jmp_buf sl_oom_jmp;
int sl_oom_armed = 0;

static void oom(void)
{
    if (sl_oom_armed)
        longjmp(sl_oom_jmp, 1);
    fputs("sl-fast: out of memory\n", stderr);
    exit(1);
}

void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p)
        oom();
    return p;
}

void *xcalloc(size_t nmemb, size_t size)
{
    void *p = calloc(nmemb ? nmemb : 1, size ? size : 1);
    if (!p)
        oom();
    return p;
}

void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q)
        oom();
    return q;
}

char *xstrndup(const char *s, size_t n)
{
    char *p = xmalloc(n + 1);
    if (n)
        memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

char *xstrdup(const char *s)
{
    if (!s)
        return NULL;
    return xstrndup(s, strlen(s));
}

/* ------------------------------------------------------------------ */
/* sbuf                                                                */
/* ------------------------------------------------------------------ */

void sb_init(sbuf *b)
{
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
}

void sb_free(sbuf *b)
{
    free(b->p);
    b->p = NULL;
    b->len = b->cap = 0;
}

void sb_reset(sbuf *b)
{
    b->len = 0;
    if (b->p)
        b->p[0] = '\0';
}

void sb_reserve(sbuf *b, size_t extra)
{
    size_t need = b->len + extra + 1;
    size_t cap;
    if (need <= b->cap)
        return;
    cap = b->cap ? b->cap : 128;
    while (cap < need) {
        if (cap > (SIZE_MAX / 2))
            oom();
        cap *= 2;
    }
    b->p = xrealloc(b->p, cap);
    b->cap = cap;
}

void sb_add(sbuf *b, const char *s, size_t n)
{
    if (!n)
        return;
    sb_reserve(b, n);
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

void sb_adds(sbuf *b, const char *s)
{
    if (s)
        sb_add(b, s, strlen(s));
}

void sb_addc(sbuf *b, char c)
{
    sb_reserve(b, 1);
    b->p[b->len++] = c;
    b->p[b->len] = '\0';
}

void sb_addf(sbuf *b, const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    sb_reserve(b, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(b->p + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

char *sb_take(sbuf *b)
{
    char *p;
    if (!b->p) {
        p = xstrndup("", 0);
    } else {
        p = b->p;
        b->p = NULL;
    }
    b->len = b->cap = 0;
    return p;
}

/* ------------------------------------------------------------------ */
/* hashes                                                              */
/* ------------------------------------------------------------------ */

static uint64_t mix64(uint64_t x)
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

int imap_get(IMap *m, int64_t key)
{
    size_t mask, i;
    if (!m->cap)
        return -1;
    mask = m->cap - 1;
    i = (size_t)mix64((uint64_t)key) & mask;
    for (;;) {
        if (m->e[i].val < 0)
            return -1;
        if (m->e[i].key == key)
            return m->e[i].val;
        i = (i + 1) & mask;
    }
}

static void imap_grow(IMap *m)
{
    size_t oldcap = m->cap, i;
    IMapEnt *old = m->e;
    size_t cap = oldcap ? oldcap * 2 : 16;
    m->e = xmalloc(cap * sizeof *m->e);
    for (i = 0; i < cap; i++) {
        m->e[i].key = INT64_MIN;
        m->e[i].val = -1;
    }
    m->cap = cap;
    for (i = 0; i < oldcap; i++) {
        if (old[i].val >= 0)
            imap_put(m, old[i].key, old[i].val);
    }
    free(old);
}

void imap_put(IMap *m, int64_t key, int val)
{
    size_t mask, i;
    if (!m->cap || (m->len + 1) * 10 > m->cap * 7)
        imap_grow(m);
    mask = m->cap - 1;
    i = (size_t)mix64((uint64_t)key) & mask;
    for (;;) {
        if (m->e[i].val < 0) {
            m->e[i].key = key;
            m->e[i].val = val;
            m->len++;
            return;
        }
        if (m->e[i].key == key) {
            m->e[i].val = val;
            return;
        }
        i = (i + 1) & mask;
    }
}

static uint64_t hash_bytes(const char *s, size_t n)
{
    uint64_t h = 1469598103934665603ULL;
    size_t i;
    for (i = 0; i < n; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ULL;
    }
    return mix64(h);
}

int smap_get_n(SMap *m, const char *key, size_t n)
{
    size_t mask, i;
    if (!m->cap)
        return -1;
    mask = m->cap - 1;
    i = (size_t)hash_bytes(key, n) & mask;
    for (;;) {
        const SMapEnt *e = &m->e[i];
        if (!e->key)
            return -1;
        if (e->key && strlen(e->key) == n && memcmp(e->key, key, n) == 0)
            return e->val;
        i = (i + 1) & mask;
    }
}

int smap_get(SMap *m, const char *key)
{
    return smap_get_n(m, key, strlen(key));
}

static void smap_grow(SMap *m)
{
    size_t oldcap = m->cap, i;
    SMapEnt *old = m->e;
    size_t cap = oldcap ? oldcap * 2 : 16;
    m->e = xcalloc(cap, sizeof *m->e);
    m->cap = cap;
    for (i = 0; i < oldcap; i++) {
        if (old[i].key)
            smap_put_n(m, old[i].key, strlen(old[i].key), old[i].val);
    }
    free(old);
}

void smap_put_n(SMap *m, const char *key, size_t n, int val)
{
    size_t mask, i;
    if (!m->cap || (m->len + 1) * 10 > m->cap * 7)
        smap_grow(m);
    mask = m->cap - 1;
    i = (size_t)hash_bytes(key, n) & mask;
    for (;;) {
        SMapEnt *e = &m->e[i];
        if (!e->key) {
            e->key = key;
            e->val = val;
            m->len++;
            return;
        }
        if (strlen(e->key) == n && memcmp(e->key, key, n) == 0) {
            e->val = val;
            return;
        }
        i = (i + 1) & mask;
    }
}

void smap_put(SMap *m, const char *key, int val)
{
    smap_put_n(m, key, strlen(key), val);
}

/* ------------------------------------------------------------------ */
/* UTF-8                                                               */
/* ------------------------------------------------------------------ */

uint32_t sl_utf8_next(const char *s, size_t len, size_t *i)
{
    unsigned char c = (unsigned char)s[*i];
    uint32_t cp;
    size_t need, k;

    if (c < 0x80) {
        (*i)++;
        return c;
    }
    if ((c & 0xe0) == 0xc0) {
        cp = c & 0x1f;
        need = 1;
    } else if ((c & 0xf0) == 0xe0) {
        cp = c & 0x0f;
        need = 2;
    } else if ((c & 0xf8) == 0xf0) {
        cp = c & 0x07;
        need = 3;
    } else {
        (*i)++;
        return 0xfffd;
    }
    if (*i + need >= len) { /* truncated sequence */
        (*i)++;
        return 0xfffd;
    }
    for (k = 1; k <= need; k++) {
        unsigned char cc = (unsigned char)s[*i + k];
        if ((cc & 0xc0) != 0x80) {
            (*i)++;
            return 0xfffd;
        }
        cp = (cp << 6) | (cc & 0x3f);
    }
    *i += need + 1;
    return cp;
}

void sl_utf8_encode(sbuf *b, uint32_t cp)
{
    char tmp[4];
    if (cp < 0x80) {
        tmp[0] = (char)cp;
        sb_add(b, tmp, 1);
    } else if (cp < 0x800) {
        tmp[0] = (char)(0xc0 | (cp >> 6));
        tmp[1] = (char)(0x80 | (cp & 0x3f));
        sb_add(b, tmp, 2);
    } else if (cp < 0x10000) {
        tmp[0] = (char)(0xe0 | (cp >> 12));
        tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
        tmp[2] = (char)(0x80 | (cp & 0x3f));
        sb_add(b, tmp, 3);
    } else {
        tmp[0] = (char)(0xf0 | (cp >> 18));
        tmp[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
        tmp[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
        tmp[3] = (char)(0x80 | (cp & 0x3f));
        sb_add(b, tmp, 4);
    }
}

size_t sl_utf8_len(const char *s)
{
    size_t len, i = 0, n = 0;
    if (!s)
        return 0;
    len = strlen(s);
    while (i < len) {
        sl_utf8_next(s, len, &i);
        n++;
    }
    return n;
}

char *sl_utf8_truncate(const char *s, size_t max_cp)
{
    size_t len, i = 0, n = 0, cut;
    if (!s)
        return xstrdup("");
    len = strlen(s);
    cut = len;
    while (i < len) {
        size_t start = i;
        sl_utf8_next(s, len, &i);
        if (n == max_cp) {
            cut = start;
            break;
        }
        n++;
    }
    return xstrndup(s, cut);
}

/* ------------------------------------------------------------------ */
/* paths                                                               */
/* ------------------------------------------------------------------ */

char *sl_normpath(const char *p)
{
    int initial_slashes = 0;
    size_t len, i;
    char **comps;
    size_t ncomp = 0;
    sbuf out;
    char *ret;

    if (!p)
        return xstrdup(".");
    len = strlen(p);
    if (len == 0)
        return xstrdup(".");
    if (p[0] == '/') {
        initial_slashes = 1;
        if (len >= 2 && p[1] == '/' && (len < 3 || p[2] != '/'))
            initial_slashes = 2;
    }
    comps = xmalloc((len + 1) * sizeof *comps);
    i = 0;
    while (i <= len) {
        size_t start = i;
        while (i < len && p[i] != '/')
            i++;
        {
            size_t clen = i - start;
            const char *c = p + start;
            if (clen == 0 || (clen == 1 && c[0] == '.')) {
                /* skip */
            } else if (clen == 2 && c[0] == '.' && c[1] == '.') {
                if ((!initial_slashes && ncomp == 0) ||
                    (ncomp > 0 && strcmp(comps[ncomp - 1], "..") == 0)) {
                    comps[ncomp++] = xstrndup(c, clen);
                } else if (ncomp > 0) {
                    ncomp--;
                }
            } else {
                comps[ncomp++] = xstrndup(c, clen);
            }
        }
        i++; /* skip the separator */
    }
    sb_init(&out);
    if (initial_slashes) {
        int k;
        for (k = 0; k < initial_slashes; k++)
            sb_addc(&out, '/');
    }
    for (i = 0; i < ncomp; i++) {
        if (i)
            sb_addc(&out, '/');
        sb_adds(&out, comps[i]);
        free(comps[i]);
    }
    free(comps);
    if (out.len == 0) {
        sb_addc(&out, '.');
    }
    ret = sb_take(&out);
    return ret;
}

char *sl_join(const char *a, const char *b)
{
    sbuf out;
    sb_init(&out);
    if (b && b[0] == '/') {
        sb_adds(&out, b);
    } else if (!a || !a[0]) {
        sb_adds(&out, b ? b : "");
    } else {
        size_t la = strlen(a);
        sb_adds(&out, a);
        if (a[la - 1] != '/')
            sb_addc(&out, '/');
        sb_adds(&out, b ? b : "");
    }
    return sb_take(&out);
}

const char *sl_basename_ptr(const char *p)
{
    const char *slash;
    if (!p)
        return "";
    slash = strrchr(p, '/');
    return slash ? slash + 1 : p;
}

char *sl_basename(const char *p)
{
    return xstrdup(sl_basename_ptr(p));
}

char *sl_dirname(const char *p)
{
    const char *slash;
    size_t n;
    if (!p)
        return xstrdup("");
    slash = strrchr(p, '/');
    if (!slash)
        return xstrdup("");
    n = (size_t)(slash - p) + 1;
    /* head = p[:n]; strip trailing slashes unless it is all slashes */
    {
        size_t k = n;
        while (k > 0 && p[k - 1] == '/')
            k--;
        if (k == 0)
            return xstrndup(p, n); /* "/" or "///" */
        return xstrndup(p, k);
    }
}

char *sl_remove_suffix(const char *s, const char *suffix)
{
    size_t ls, lf;
    if (!s)
        return xstrdup("");
    ls = strlen(s);
    lf = strlen(suffix);
    if (lf && ls >= lf && memcmp(s + ls - lf, suffix, lf) == 0)
        return xstrndup(s, ls - lf);
    return xstrdup(s);
}

bool sl_exists(const char *p)
{
    struct stat st;
    if (!p || !*p)
        return false;
    return stat(p, &st) == 0;
}

bool sl_isdir(const char *p)
{
    struct stat st;
    if (!p || !*p)
        return false;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

char *sl_realpath(const char *p)
{
    char buf[PATH_MAX];
    if (!p)
        return xstrdup("");
    if (realpath(p, buf))
        return xstrdup(buf);
    return sl_normpath(p);
}

bool sl_stat_path(const char *p, sl_stat_t *out)
{
    struct stat st;
    if (!p || !*p)
        return false;
    if (stat(p, &st) != 0)
        return false;
#if defined(__APPLE__)
    out->mtime_ns = (int64_t)st.st_mtimespec.tv_sec * 1000000000LL +
                    (int64_t)st.st_mtimespec.tv_nsec;
    out->mtime = (double)st.st_mtimespec.tv_sec +
                 (double)st.st_mtimespec.tv_nsec / 1e9;
    out->birthtime = (double)st.st_birthtimespec.tv_sec +
                     (double)st.st_birthtimespec.tv_nsec / 1e9;
#else
    out->mtime_ns = (int64_t)st.st_mtim.tv_sec * 1000000000LL +
                    (int64_t)st.st_mtim.tv_nsec;
    out->mtime = (double)st.st_mtim.tv_sec + (double)st.st_mtim.tv_nsec / 1e9;
    /* Linux struct stat has no birth time; Python lacks st_birthtime too and
     * falls back to st_mtime, so mirror that. */
    out->birthtime = 0.0;
#endif
    out->size = (int64_t)st.st_size;
    return true;
}

/* ------------------------------------------------------------------ */
/* time                                                                */
/* ------------------------------------------------------------------ */

double sl_now(void)
{
    struct timeval tv;
    if (gettimeofday(&tv, NULL) != 0)
        return 0.0;
    return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
}

int64_t sl_days_from_civil(int y, unsigned m, unsigned d)
{
    int64_t era;
    unsigned yoe, doy, doe;
    int yy = y;
    int mp = (int)m + (m > 2 ? -3 : 9);
    yy -= m <= 2;
    era = (yy >= 0 ? yy : yy - 399) / 400;
    yoe = (unsigned)(yy - era * 400);
    doy = (153u * (unsigned)mp + 2u) / 5u + d - 1u;
    doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static bool all_digits(const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return false;
    return true;
}

static int num_at(const char *s, size_t n)
{
    int v = 0;
    size_t i;
    for (i = 0; i < n; i++)
        v = v * 10 + (s[i] - '0');
    return v;
}

static int days_in_month(int y, int m)
{
    static const int dm[12] = {31, 28, 31, 30, 31, 30,
                               31, 31, 30, 31, 30, 31};
    if (m == 2) {
        int leap = (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
        return leap ? 29 : 28;
    }
    return dm[m - 1];
}

double sl_parse_iso(const char *s, size_t len)
{
    int y, mo, d, h, mi, se;
    int64_t days;
    if (!s || len < 19)
        return 0.0;
    /* datetime.strptime(ts[:19], "%Y-%m-%dT%H:%M:%S") */
    if (!all_digits(s, 4) || s[4] != '-' || !all_digits(s + 5, 2) ||
        s[7] != '-' || !all_digits(s + 8, 2) || s[10] != 'T' ||
        !all_digits(s + 11, 2) || s[13] != ':' || !all_digits(s + 14, 2) ||
        s[16] != ':' || !all_digits(s + 17, 2))
        return 0.0;
    y = num_at(s, 4);
    mo = num_at(s + 5, 2);
    d = num_at(s + 8, 2);
    h = num_at(s + 11, 2);
    mi = num_at(s + 14, 2);
    se = num_at(s + 17, 2);
    if (mo < 1 || mo > 12 || d < 1 || d > days_in_month(y, mo) ||
        h > 23 || mi > 59 || se > 59)
        return 0.0;
    days = sl_days_from_civil(y, (unsigned)mo, (unsigned)d);
    return (double)days * 86400.0 + (double)h * 3600.0 + (double)mi * 60.0 +
           (double)se;
}

static bool parse_month(const char *s, size_t n, int *out)
{
    static const char *names[12] = {"january", "february", "march",
                                    "april",   "may",      "june",
                                    "july",    "august",   "september",
                                    "october", "november", "december"};
    size_t i;
    if (n < 3)
        return false;
    for (i = 0; i < 12; i++) {
        size_t k;
        bool ok = true;
        for (k = 0; k < n; k++) {
            char c = s[k];
            if (c >= 'A' && c <= 'Z')
                c = (char)(c - 'A' + 'a');
            if (k >= strlen(names[i]) || names[i][k] != c) {
                ok = false;
                break;
            }
        }
        if (ok) {
            *out = (int)i + 1;
            return true;
        }
    }
    return false;
}

static bool parse_wday(const char *s, size_t n, int *out)
{
    static const char *names[7] = {"monday", "tuesday", "wednesday",
                                   "thursday", "friday", "saturday",
                                   "sunday"};
    size_t i;
    if (n < 3)
        return false;
    for (i = 0; i < 7; i++) {
        size_t k;
        bool ok = true;
        for (k = 0; k < n; k++) {
            char c = s[k];
            if (c >= 'A' && c <= 'Z')
                c = (char)(c - 'A' + 'a');
            if (k >= strlen(names[i]) || names[i][k] != c) {
                ok = false;
                break;
            }
        }
        if (ok) {
            *out = (int)i;
            return true;
        }
    }
    return false;
}

/* time.strptime(text, "%a %b %d %H:%M:%S %Y") + time.mktime(). */
double sl_parse_ps_time(const char *s)
{
    char wday[16], mon[16];
    int d = 0, h = 0, mi = 0, se = 0, y = 0;
    int wd = -1, mo = 0;
    double epoch;
    int n;
    struct tm tm;
    time_t t;

    if (!s)
        return 0.0;
    n = sscanf(s, "%15s %15s %d %d:%d:%d %d", wday, mon, &d, &h, &mi, &se,
               &y);
    if (n != 7)
        return 0.0;
    if (!parse_wday(wday, strlen(wday), &wd))
        return 0.0;
    if (!parse_month(mon, strlen(mon), &mo))
        return 0.0;
    if (mo < 1 || mo > 12 || d < 1 || d > days_in_month(y, mo) || h < 0 ||
        h > 23 || mi < 0 || mi > 59 || se < 0 || se > 61)
        return 0.0;
    /* time.strptime() accepts a day name that does not match the date, so
     * only the numeric fields matter.  `wd` is parsed for format fidelity. */
    (void)wd;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = se;
    tm.tm_isdst = -1;
    errno = 0;
    t = mktime(&tm);
    if (t == (time_t)-1 && errno != 0)
        return 0.0;
    epoch = (double)t;
    return epoch;
}
