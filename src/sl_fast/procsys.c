/* procsys.c — native process enumeration (no `ps` subprocess).
 *
 * Produces exactly the same Proc list the `ps -eo pid=,ppid=,lstart=,command=`
 * parser builds: pid, ppid, argv (with argv[0] intact), and the start time as
 * epoch seconds truncated to the whole second (what `lstart` prints and
 * `time.mktime(time.strptime(...))` returns).
 *
 * macOS: proc_listpids + proc_pidinfo(PROC_PIDTBSDINFO) for pid/ppid/start and
 * sysctl(KERN_PROCARGS2) for argv (and, for orphans, the environment).
 * Linux: /proc/<pid>/{stat,cmdline,environ} plus /proc/stat btime.
 *
 * Anything that cannot be inspected (permissions, zombies that vanish) is
 * skipped; when the whole enumeration is unavailable the caller falls back to
 * the `ps` parser.  SL_FAST_PS=1 forces that fallback (tests, ps shims).
 */
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <libproc.h>
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <dirent.h>
#endif

/* KERN_PROCARGS2 larger than this is not worth chasing (ps truncates too). */
#define SL_ARGS_MAX (8u * 1024u * 1024u)
/* /proc/<pid>/cmdline is truncated to this, like ps' ~4 KiB limit. */
#define SL_CMDLINE_MAX (256u * 1024u)

bool sl_native_available(void)
{
    const char *force = getenv("SL_FAST_PS");
    if (force && *force && strcmp(force, "0") != 0)
        return false;
#if defined(__APPLE__) || defined(__linux__)
    return true;
#else
    return false;
#endif
}

/* re.search(r"TMUX_PANE=(%\d+)", ...) over a raw environment/argv buffer. */
char *sl_scan_tmux_pane(const char *buf, size_t len)
{
    static const char needle[] = "TMUX_PANE=";
    const size_t nl = sizeof needle - 1;
    size_t i;

    if (!buf || len <= nl)
        return NULL;
    for (i = 0; i + nl + 1 < len; i++) {
        size_t j, start;
        if (memcmp(buf + i, needle, nl) != 0)
            continue;
        if (buf[i + nl] != '%')
            continue;
        j = i + nl + 1;
        start = j;
        while (j < len && buf[j] >= '0' && buf[j] <= '9')
            j++;
        if (j > start)
            return xstrndup(buf + i + nl, j - (i + nl));
    }
    return NULL;
}

static int cmp_proc_pid(const void *a, const void *b)
{
    const Proc *x = a;
    const Proc *y = b;
    if (x->pid != y->pid)
        return x->pid < y->pid ? -1 : 1;
    return 0;
}

#if defined(__APPLE__)

static char *g_argbuf;
static size_t g_argcap;

/* KERN_PROCARGS2 truncated the result when it filled the buffer exactly, so
 * grow and retry until a short read comes back. */
static char *read_procargs(int pid, size_t *got)
{
    int mib[3];

    mib[0] = CTL_KERN;
    mib[1] = KERN_PROCARGS2;
    mib[2] = pid;
    for (;;) {
        size_t size;
        if (!g_argbuf) {
            g_argcap = 65536;
            g_argbuf = xmalloc(g_argcap);
        }
        size = g_argcap;
        if (sysctl(mib, 3, g_argbuf, &size, NULL, 0) != 0)
            return NULL;
        if (size < g_argcap || g_argcap >= SL_ARGS_MAX) {
            *got = size;
            return g_argbuf;
        }
        g_argcap *= 2;
        g_argbuf = xrealloc(g_argbuf, g_argcap);
    }
}

/* argc | exec_path \0 | NUL padding | argv[0..argc-1] | environment */
static void procargs_split_argv(const char *buf, size_t got, char ***argv_out,
                                int *argc_out)
{
    int argc = 0, n = 0;
    size_t off;
    char **argv;

    *argv_out = NULL;
    *argc_out = 0;
    if (got < sizeof(int))
        return;
    memcpy(&argc, buf, sizeof argc);
    off = sizeof(int);
    while (off < got && buf[off] != '\0') /* exec_path */
        off++;
    while (off < got && buf[off] == '\0') /* padding */
        off++;
    if (argc <= 0 || argc > 65536)
        return;
    argv = xmalloc((size_t)argc * sizeof *argv);
    while (n < argc && off < got) {
        size_t len = 0;
        while (off + len < got && buf[off + len] != '\0')
            len++;
        argv[n++] = xstrndup(buf + off, len);
        off += len;
        if (off < got)
            off++; /* the NUL */
    }
    *argv_out = argv;
    *argc_out = n;
}

static Proc *native_processes(size_t *n)
{
    size_t sz, count, i, cap = 0, used = 0;
    int *pids;
    Proc *procs = NULL;

    *n = 0;
    sz = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (sz == 0)
        return NULL;
    pids = xmalloc(sz + 64 * sizeof *pids);
    sz = proc_listpids(PROC_ALL_PIDS, 0, pids, sz);
    if (sz == 0) {
        free(pids);
        return NULL;
    }
    count = sz / sizeof *pids;
    for (i = 0; i < count; i++) {
        struct proc_bsdinfo info;
        Proc *p;
        size_t got;
        char *buf;
        int pid = pids[i];

        if (pid <= 0)
            continue;
        if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) !=
            (int)sizeof info)
            continue; /* gone, or not ours to inspect */
        if (used == cap) {
            cap = cap ? cap * 2 : 512;
            procs = xrealloc(procs, cap * sizeof *procs);
        }
        p = &procs[used];
        memset(p, 0, sizeof *p);
        p->pid = pid;
        p->ppid = (int)info.pbi_ppid;
        /* One lstart second: pbi_start_tvsec is already whole seconds. */
        p->started = (double)info.pbi_start_tvsec;
        buf = read_procargs(pid, &got);
        if (buf)
            procargs_split_argv(buf, got, &p->argv, &p->argc);
        used++;
    }
    free(pids);
    if (used == 0) {
        free(procs);
        return NULL;
    }
    /* ps lists ascending pid; the order decides ties in the pane walk. */
    qsort(procs, used, sizeof *procs, cmp_proc_pid);
    *n = used;
    return procs;
}

static char *native_environ_one(int pid)
{
    size_t got;
    char *buf = read_procargs(pid, &got);
    if (!buf)
        return NULL;
    return sl_scan_tmux_pane(buf, got);
}

#elif defined(__linux__)

static char *read_path(const char *path, size_t limit, size_t *outlen)
{
    sbuf b;
    int fd;

    *outlen = 0;
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    sb_init(&b);
    for (;;) {
        char tmp[8192];
        ssize_t got;
        if (b.len >= limit)
            break;
        got = read(fd, tmp, sizeof tmp);
        if (got > 0) {
            sb_add(&b, tmp, (size_t)got);
            continue;
        }
        if (got == 0)
            break;
        if (errno == EINTR)
            continue;
        sb_free(&b);
        close(fd);
        return NULL;
    }
    close(fd);
    *outlen = b.len;
    return sb_take(&b);
}

static bool linux_btime(int64_t *out)
{
    static int64_t cached = -1;
    char *buf;
    size_t len = 0;
    const char *p;
    int64_t v;

    if (cached >= 0) {
        *out = cached;
        return true;
    }
    buf = read_path("/proc/stat", 1u << 20, &len);
    if (!buf)
        return false;
    p = buf;
    while (p && (size_t)(p - buf) < len) {
        if ((p == buf || p[-1] == '\n') && strncmp(p, "btime ", 6) == 0) {
            v = 0;
            p += 6;
            if (*p < '0' || *p > '9')
                break;
            while (*p >= '0' && *p <= '9') {
                v = v * 10 + (*p - '0');
                p++;
            }
            cached = v;
            free(buf);
            *out = v;
            return true;
        }
        p = strchr(p, '\n');
        if (p)
            p++;
    }
    free(buf);
    return false;
}

/* "pid (comm) state ppid ...": comm may hold spaces and ')', so cut at the
 * last parenthesis.  Field 4 is ppid, field 22 is starttime. */
static bool linux_stat(int pid, int *ppid, unsigned long long *starttime)
{
    char path[64];
    char *buf;
    size_t len = 0;
    char *rp;
    char *p;
    int token = 0;
    bool got_ppid = false, got_start = false;

    snprintf(path, sizeof path, "/proc/%d/stat", pid);
    buf = read_path(path, 4096, &len);
    if (!buf)
        return false;
    rp = NULL;
    for (size_t k = len; k > 0; k--) {
        if (buf[k - 1] == ')') {
            rp = buf + k - 1;
            break;
        }
    }
    if (!rp) {
        free(buf);
        return false;
    }
    p = rp + 1;
    while (token < 20) {
        unsigned long long v = 0;
        bool digits = false;
        while (p < buf + len && *p == ' ')
            p++;
        if (p >= buf + len)
            break;
        if (*p == '-')
            p++;
        while (p < buf + len && *p >= '0' && *p <= '9') {
            v = v * 10 + (unsigned long long)(*p - '0');
            p++;
            digits = true;
        }
        token++; /* 1 == state (field 3), 2 == ppid (field 4) */
        if (token == 2 && digits) {
            *ppid = (int)v;
            got_ppid = true;
        } else if (token == 20 && digits) {
            *starttime = v; /* field 22 */
            got_start = true;
        }
        while (p < buf + len && *p != ' ')
            p++;
    }
    free(buf);
    return got_ppid && got_start;
}

static void cmdline_split(char *buf, size_t len, char ***argv_out,
                          int *argc_out)
{
    size_t i = 0;
    size_t count = 0;
    char **argv;
    int n = 0;

    *argv_out = NULL;
    *argc_out = 0;
    while (i < len) {
        size_t l = 0;
        while (i + l < len && buf[i + l] != '\0')
            l++;
        count++;
        i += l + 1;
    }
    if (count == 0)
        return;
    argv = xmalloc(count * sizeof *argv);
    i = 0;
    while (i < len && (size_t)n < count) {
        size_t l = 0;
        while (i + l < len && buf[i + l] != '\0')
            l++;
        argv[n++] = xstrndup(buf + i, l);
        i += l + 1;
    }
    *argv_out = argv;
    *argc_out = n;
}

static Proc *native_processes(size_t *n)
{
    DIR *d;
    struct dirent *de;
    Proc *procs = NULL;
    size_t cap = 0, used = 0;
    int64_t btime = 0;
    bool have_btime;
    unsigned long long hz;

    *n = 0;
    d = opendir("/proc");
    if (!d)
        return NULL;
    have_btime = linux_btime(&btime);
    hz = (unsigned long long)sysconf(_SC_CLK_TCK);
    if (hz == 0 || hz == (unsigned long long)-1)
        hz = 100;

    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        const char *q = name;
        int pid = 0;
        int ppid = 0;
        unsigned long long starttime = 0;
        Proc *p;
        char path[64];
        char *buf;
        size_t len = 0;

        if (*q < '0' || *q > '9')
            continue;
        while (*q >= '0' && *q <= '9') {
            pid = pid * 10 + (*q - '0');
            q++;
        }
        if (*q || pid <= 0)
            continue;
        if (!linux_stat(pid, &ppid, &starttime))
            continue;
        buf = NULL;
        snprintf(path, sizeof path, "/proc/%d/cmdline", pid);
        buf = read_path(path, SL_CMDLINE_MAX, &len);
        if (used == cap) {
            cap = cap ? cap * 2 : 512;
            procs = xrealloc(procs, cap * sizeof *procs);
        }
        p = &procs[used];
        memset(p, 0, sizeof *p);
        p->pid = pid;
        p->ppid = ppid;
        if (have_btime) {
            /* Integer division, exactly like ps: whole seconds. */
            p->started = (double)(btime + (int64_t)(starttime / hz));
        }
        if (buf) {
            cmdline_split(buf, len, &p->argv, &p->argc);
            free(buf);
        }
        used++;
    }
    closedir(d);
    if (used == 0) {
        free(procs);
        return NULL;
    }
    qsort(procs, used, sizeof *procs, cmp_proc_pid);
    *n = used;
    return procs;
}

static char *native_environ_one(int pid)
{
    char path[64];
    char *buf;
    size_t len = 0;
    char *hit;

    snprintf(path, sizeof path, "/proc/%d/environ", pid);
    buf = read_path(path, SL_CMDLINE_MAX, &len);
    if (!buf)
        return NULL;
    hit = sl_scan_tmux_pane(buf, len);
    free(buf);
    return hit;
}

#else /* no native backend */

static Proc *native_processes(size_t *n)
{
    *n = 0;
    return NULL;
}

static char *native_environ_one(int pid)
{
    (void)pid;
    return NULL;
}

#endif

Proc *sl_native_processes(size_t *n)
{
    Proc *procs = native_processes(n);
    if (!procs) {
        *n = 0;
        return NULL;
    }
    return procs;
}

char **sl_native_environ(const int *pids, size_t n)
{
    char **res;
    size_t i;

    if (n == 0)
        return NULL;
    res = xcalloc(n, sizeof *res);
    for (i = 0; i < n; i++)
        res[i] = native_environ_one(pids[i]);
    return res;
}
