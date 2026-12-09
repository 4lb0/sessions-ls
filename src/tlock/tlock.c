/*
 * tlock - global exclusive lock for running heavy test suites one at a time.
 *
 * C port of the Python reference implementation (../../tlock).  Behaviour is
 * intentionally identical, including the exact messages, exit codes and lock
 * metadata format.
 *
 * Build:  make build/tlock
 *   cc -std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -Wall -Wextra -O2 \
 *      -o build/tlock src/tlock/tlock.c
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static const char USAGE[] =
    "Usage: tlock <command> [args...]\n"
    "       tlock --check   (exit 0 if free, 1 if locked)\n"
    "       tlock --status  (print current lock holder)\n";

#define MAX_PENDING_SIGNALS 64

/* ------------------------------------------------------------------------- */
/* signal handling: record and forward to the child's process group.          */
/* ------------------------------------------------------------------------- */

static volatile sig_atomic_t g_child_pgid;
static volatile sig_atomic_t g_child_live;
static volatile sig_atomic_t g_nsignals;
static volatile sig_atomic_t g_signals[MAX_PENDING_SIGNALS];

static void handle_signal(int signo)
{
    int saved = errno;

    if (g_nsignals < MAX_PENDING_SIGNALS)
        g_signals[g_nsignals++] = (sig_atomic_t)signo;
    if (g_child_pgid > 0 && g_child_live)
        killpg((pid_t)g_child_pgid, signo);

    errno = saved;
}

static void install_signal_handlers(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

static int first_pending_signal(void)
{
    return g_nsignals > 0 ? (int)g_signals[0] : 0;
}

/* ------------------------------------------------------------------------- */
/* small allocation / string helpers                                          */
/* ------------------------------------------------------------------------- */

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fputs("tlock: out of memory\n", stderr);
        exit(1);
    }
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        fputs("tlock: out of memory\n", stderr);
        exit(1);
    }
    return q;
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}

static char *xstrndup(const char *s, size_t n)
{
    char *p = xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

struct strbuf {
    char *data;
    size_t len;
    size_t cap;
};

static void sb_reserve(struct strbuf *b, size_t extra)
{
    if (b->len + extra + 1 <= b->cap)
        return;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < b->len + extra + 1)
        cap *= 2;
    b->data = xrealloc(b->data, cap);
    b->cap = cap;
}

static void sb_putn(struct strbuf *b, const char *s, size_t n)
{
    sb_reserve(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void sb_puts(struct strbuf *b, const char *s)
{
    sb_putn(b, s, strlen(s));
}

static void sb_putc(struct strbuf *b, char c)
{
    sb_putn(b, &c, 1);
}

static char *sb_take(struct strbuf *b)
{
    if (!b->data)
        return xstrdup("");
    b->data[b->len] = '\0';
    char *p = b->data;
    b->data = NULL;
    b->len = b->cap = 0;
    return p;
}

/* ------------------------------------------------------------------------- */
/* UTF-8 / JSON escaping (matches json.dumps with ensure_ascii=True)          */
/* ------------------------------------------------------------------------- */

static int utf8_decode(const unsigned char *s, size_t len, uint32_t *out,
                       size_t *used)
{
    unsigned char c = s[0];
    uint32_t cp;
    size_t n;

    if (c < 0x80) {
        *out = c;
        *used = 1;
        return 1;
    }
    if ((c & 0xE0) == 0xC0) {
        n = 2;
        cp = c & 0x1Fu;
    } else if ((c & 0xF0) == 0xE0) {
        n = 3;
        cp = c & 0x0Fu;
    } else if ((c & 0xF8) == 0xF0) {
        n = 4;
        cp = c & 0x07u;
    } else {
        return 0;
    }
    if (len < n)
        return 0;
    for (size_t i = 1; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80)
            return 0;
        cp = (cp << 6) | (s[i] & 0x3Fu);
    }
    if (n == 2 && cp < 0x80)
        return 0;
    if (n == 3 && cp < 0x800)
        return 0;
    if (n == 4 && cp < 0x10000)
        return 0;
    if (cp > 0x10FFFF)
        return 0;
    if (cp >= 0xD800 && cp <= 0xDFFF)
        return 0;
    *out = cp;
    *used = n;
    return 1;
}

static void json_escape(struct strbuf *b, const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    size_t len = strlen(s);
    size_t i = 0;
    char tmp[24];

    sb_putc(b, '"');
    while (i < len) {
        unsigned char c = p[i];

        switch (c) {
        case '"':  sb_puts(b, "\\\""); i++; continue;
        case '\\': sb_puts(b, "\\\\"); i++; continue;
        case '\b': sb_puts(b, "\\b");  i++; continue;
        case '\f': sb_puts(b, "\\f");  i++; continue;
        case '\n': sb_puts(b, "\\n");  i++; continue;
        case '\r': sb_puts(b, "\\r");  i++; continue;
        case '\t': sb_puts(b, "\\t");  i++; continue;
        default: break;
        }
        if (c < 0x20) {
            snprintf(tmp, sizeof tmp, "\\u%04x", (unsigned)c);
            sb_puts(b, tmp);
            i++;
        } else if (c < 0x80) {
            sb_putc(b, (char)c);
            i++;
        } else {
            uint32_t cp;
            size_t used;
            if (utf8_decode(p + i, len - i, &cp, &used)) {
                if (cp <= 0xFFFF) {
                    snprintf(tmp, sizeof tmp, "\\u%04x", (unsigned)cp);
                } else {
                    uint32_t v = cp - 0x10000u;
                    unsigned hi = 0xD800u + (v >> 10);
                    unsigned lo = 0xDC00u + (v & 0x3FFu);
                    snprintf(tmp, sizeof tmp, "\\u%04x\\u%04x", hi, lo);
                }
                sb_puts(b, tmp);
                i += used;
            } else {
                /* Python surrogateescape: raw byte -> U+DC80..U+DCFF */
                snprintf(tmp, sizeof tmp, "\\udc%02x", (unsigned)c);
                sb_puts(b, tmp);
                i++;
            }
        }
    }
    sb_putc(b, '"');
}

/* ------------------------------------------------------------------------- */
/* minimal tolerant JSON object reader (top-level scalar keys only)           */
/* ------------------------------------------------------------------------- */

struct json_val {
    int ok;
    char *text;
};

static int json_parse_string(const char **pp, char **out)
{
    const char *p = *pp;
    struct strbuf b = {0};

    if (*p != '"')
        return 0;
    p++;
    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p;

        if (c == '\\') {
            p++;
            switch (*p) {
            case '"':  sb_putc(&b, '"');  p++; break;
            case '\\': sb_putc(&b, '\\'); p++; break;
            case '/':  sb_putc(&b, '/');  p++; break;
            case 'b':  sb_putc(&b, '\b'); p++; break;
            case 'f':  sb_putc(&b, '\f'); p++; break;
            case 'n':  sb_putc(&b, '\n'); p++; break;
            case 'r':  sb_putc(&b, '\r'); p++; break;
            case 't':  sb_putc(&b, '\t'); p++; break;
            case 'u': {
                unsigned cp = 0;
                int valid = 1;
                if (strlen(p + 1) < 4)
                    valid = 0;
                for (int i = 1; valid && i <= 4; i++) {
                    char h = p[i];
                    cp <<= 4;
                    if (h >= '0' && h <= '9')      cp |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                    else valid = 0;
                }
                if (!valid) {
                    free(b.data);
                    return 0;
                }
                p += 5;
                if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' &&
                    p[1] == 'u' && strlen(p + 2) >= 4) {
                    unsigned lo = 0;
                    int lok = 1;
                    for (int i = 2; lok && i <= 5; i++) {
                        char h = p[i];
                        lo <<= 4;
                        if (h >= '0' && h <= '9')      lo |= (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') lo |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') lo |= (unsigned)(h - 'A' + 10);
                        else lok = 0;
                    }
                    if (lok && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000u + ((cp - 0xD800u) << 10) +
                             (lo - 0xDC00u);
                        p += 6;
                    }
                }
                if (cp >= 0xD800 && cp <= 0xDFFF)
                    cp = 0xFFFDu; /* lone surrogate */
                if (cp < 0x80) {
                    sb_putc(&b, (char)cp);
                } else if (cp < 0x800) {
                    sb_putc(&b, (char)(0xC0 | (cp >> 6)));
                    sb_putc(&b, (char)(0x80 | (cp & 0x3F)));
                } else if (cp < 0x10000) {
                    sb_putc(&b, (char)(0xE0 | (cp >> 12)));
                    sb_putc(&b, (char)(0x80 | ((cp >> 6) & 0x3F)));
                    sb_putc(&b, (char)(0x80 | (cp & 0x3F)));
                } else {
                    sb_putc(&b, (char)(0xF0 | (cp >> 18)));
                    sb_putc(&b, (char)(0x80 | ((cp >> 12) & 0x3F)));
                    sb_putc(&b, (char)(0x80 | ((cp >> 6) & 0x3F)));
                    sb_putc(&b, (char)(0x80 | (cp & 0x3F)));
                }
                break;
            }
            default:
                free(b.data);
                return 0;
            }
        } else if (c < 0x20) {
            free(b.data);
            return 0;
        } else {
            sb_putc(&b, (char)c);
            p++;
        }
    }
    if (*p != '"') {
        free(b.data);
        return 0;
    }
    p++;
    *pp = p;
    *out = sb_take(&b);
    return 1;
}

static void json_skip_container(const char **pp)
{
    const char *p = *pp;
    int depth = 0;

    while (*p) {
        char c = *p;

        if (c == '"') {
            p++;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1])
                    p++;
                p++;
            }
            if (*p)
                p++;
            continue;
        }
        if (c == '{' || c == '[') {
            depth++;
        } else if (c == '}' || c == ']') {
            p++;
            depth--;
            if (depth == 0) {
                *pp = p;
                return;
            }
            continue;
        }
        p++;
    }
    *pp = p;
}

static void skip_ws(const char **pp)
{
    const char *p = *pp;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    *pp = p;
}

static int json_parse_object(const char *json, struct json_val *pid,
                             struct json_val *cmd, struct json_val *cwd)
{
    const char *p = json;
    char *key = NULL;
    struct json_val val = {0, NULL};
    int ok = 0;

    skip_ws(&p);
    if (*p != '{')
        return 0;
    p++;

    for (;;) {
        struct json_val *slot = NULL;
        const char *start;

        free(key);
        key = NULL;
        free(val.text);
        val.text = NULL;
        val.ok = 0;

        skip_ws(&p);
        if (*p == '}') {
            p++;
            break;
        }
        if (*p != '"')
            goto out;
        if (!json_parse_string(&p, &key))
            goto out;

        skip_ws(&p);
        if (*p != ':')
            goto out;
        p++;
        skip_ws(&p);

        if (*p == '"') {
            if (!json_parse_string(&p, &val.text))
                goto out;
            val.ok = 1;
        } else if (*p == '{' || *p == '[') {
            json_skip_container(&p);
        } else if (strncmp(p, "null", 4) == 0) {
            p += 4;
        } else {
            start = p;
            while (*p && *p != ',' && *p != '}' && *p != ']' &&
                   !isspace((unsigned char)*p))
                p++;
            if (p == start)
                goto out;
            val.text = xstrndup(start, (size_t)(p - start));
            val.ok = 1;
        }

        if (strcmp(key, "pid") == 0)
            slot = pid;
        else if (strcmp(key, "cmd") == 0)
            slot = cmd;
        else if (strcmp(key, "cwd") == 0)
            slot = cwd;

        if (slot) {
            /* json.loads semantics: the last duplicate key wins. */
            free(slot->text);
            slot->ok = val.ok;
            slot->text = val.text;
            val.ok = 0;
            val.text = NULL;
        }

        skip_ws(&p);
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == '}') {
            p++;
            break;
        }
        goto out;
    }

    skip_ws(&p);
    ok = (*p == '\0');

out:
    free(key);
    free(val.text);
    return ok;
}

static void json_get_fields(const char *json, struct json_val *pid,
                            struct json_val *cmd, struct json_val *cwd)
{
    struct json_val p = {0, NULL}, c = {0, NULL}, w = {0, NULL};

    if (json_parse_object(json, &p, &c, &w)) {
        *pid = p;
        *cmd = c;
        *cwd = w;
    } else {
        free(p.text);
        free(c.text);
        free(w.text);
    }
}

static char *read_lock_text(const char *path)
{
    int fd = open(path, O_RDONLY);
    struct strbuf b = {0};
    char tmp[4096];

    if (fd < 0)
        return xstrdup("");

    for (;;) {
        ssize_t n = read(fd, tmp, sizeof tmp);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        sb_putn(&b, tmp, (size_t)n);
        if (b.len > (1u << 20))
            break;
    }
    close(fd);
    return sb_take(&b);
}

static void read_holder(const char *lock_path, struct json_val *pid,
                        struct json_val *cmd, struct json_val *cwd)
{
    char *text = read_lock_text(lock_path);

    json_get_fields(text, pid, cmd, cwd);
    free(text);
}

static void print_status_locked(const char *lock_path)
{
    struct json_val pid = {0, NULL}, cmd = {0, NULL}, cwd = {0, NULL};

    read_holder(lock_path, &pid, &cmd, &cwd);
    printf("locked by pid %s: %s (%s)\n", pid.ok ? pid.text : "?",
           cmd.ok ? cmd.text : "?", cwd.ok ? cwd.text : "?");
    free(pid.text);
    free(cmd.text);
    free(cwd.text);
}

static void announce_wait(const char *lock_path)
{
    struct json_val pid = {0, NULL}, cmd = {0, NULL}, cwd = {0, NULL};

    (void)cwd;
    read_holder(lock_path, &pid, &cmd, &cwd);
    fprintf(stderr, "[tlock] Waiting for lock held by pid %s (%s)...\n",
            pid.ok ? pid.text : "?", cmd.ok ? cmd.text : "unknown");
    fflush(stderr);
    free(pid.text);
    free(cmd.text);
    free(cwd.text);
}

/* ------------------------------------------------------------------------- */
/* filesystem helpers                                                         */
/* ------------------------------------------------------------------------- */

static int make_dirs(const char *path, char **fail_path)
{
    char *copy;
    size_t len;

    if (fail_path)
        *fail_path = NULL;
    if (!path || !*path)
        return 0;
    copy = xstrdup(path);
    len = strlen(copy);
    while (len > 1 && copy[len - 1] == '/')
        copy[--len] = '\0';

    for (char *p = copy + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(copy, 0777) != 0 && errno != EEXIST) {
                if (fail_path)
                    *fail_path = xstrdup(copy);
                free(copy);
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(copy, 0777) != 0 && errno != EEXIST) {
        if (fail_path)
            *fail_path = xstrdup(copy);
        free(copy);
        return -1;
    }
    free(copy);
    return 0;
}

static char *lock_path(void)
{
    const char *env = getenv("TLOCK_FILE");
    const char *home;
    char *path;
    size_t n;

    if (env && *env)
        return xstrdup(env);

    home = getenv("HOME");
    if (!home || !*home) {
        struct passwd *pw = getpwuid(getuid());
        home = pw ? pw->pw_dir : NULL;
    }
    if (!home || !*home)
        home = ".";

    n = strlen(home) + strlen("/.cache/tlock.lock") + 1;
    path = xmalloc(n);
    snprintf(path, n, "%s/.cache/tlock.lock", home);
    return path;
}

static char *current_dir(void)
{
    size_t size = 256;

    for (;;) {
        char *buf = malloc(size);
        if (!buf)
            return xstrdup("?");
        if (getcwd(buf, size))
            return buf;
        free(buf);
        if (errno != ERANGE)
            return xstrdup("?");
        size *= 2;
    }
}

/* ------------------------------------------------------------------------- */
/* metadata                                                                   */
/* ------------------------------------------------------------------------- */

static void write_all(int fd, const char *data, size_t len)
{
    size_t off = 0;

    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        off += (size_t)n;
    }
}

static char *join_args(int argc, char **argv)
{
    size_t total = 1;
    char *out;
    size_t off = 0;

    for (int i = 0; i < argc; i++)
        total += strlen(argv[i]) + (i > 0 ? 1 : 0);

    out = xmalloc(total);
    for (int i = 0; i < argc; i++) {
        size_t n;
        if (i > 0)
            out[off++] = ' ';
        n = strlen(argv[i]);
        memcpy(out + off, argv[i], n);
        off += n;
    }
    out[off] = '\0';
    return out;
}

static void write_metadata(int fd, const char *cmd)
{
    struct strbuf b = {0};
    char num[64];
    char *cwd = current_dir();

    sb_puts(&b, "{\"pid\": ");
    snprintf(num, sizeof num, "%ld", (long)getpid());
    sb_puts(&b, num);
    sb_puts(&b, ", \"started_at\": ");
    snprintf(num, sizeof num, "%" PRId64, (int64_t)time(NULL));
    sb_puts(&b, num);
    sb_puts(&b, ", \"cwd\": ");
    json_escape(&b, cwd);
    sb_puts(&b, ", \"cmd\": ");
    json_escape(&b, cmd);
    sb_puts(&b, "}");

    if (ftruncate(fd, 0) != 0) {
        /* best effort, mirroring the reference implementation's tolerance */
    }
    if (lseek(fd, 0, SEEK_SET) < 0) {
        /* best effort */
    }
    write_all(fd, b.data, b.len);

    free(b.data);
    free(cwd);
}

static void release_lock(int fd)
{
    if (ftruncate(fd, 0) != 0) {
        /* ignore */
    }
    if (flock(fd, LOCK_UN) != 0) {
        /* ignore */
    }
}

/* ------------------------------------------------------------------------- */
/* child process management                                                   */
/* ------------------------------------------------------------------------- */

static void child_fail(int fd, int e)
{
    ssize_t ignored = write(fd, &e, sizeof e);
    (void)ignored;
    _exit(e == ENOENT || e == ENOTDIR
              ? 127
              : (e == EACCES || e == EPERM ? 126 : 1));
}

/*
 * execvp semantics as implemented by the reference (Python) tool: no
 * /bin/sh fallback for ENOEXEC.  Search PATH, keep trying after recoverable
 * errors and remember the first reportable one.
 */
static void child_exec(char **args, int errfd)
{
    const char *file = args[0];
    const char *path;
    const char *p;
    int saved = ENOENT;
    size_t flen = strlen(file);

    if (strchr(file, '/')) {
        execve(file, args, environ);
        child_fail(errfd, errno);
    }

    path = getenv("PATH");
    if (!path)
        path = "/bin:/usr/bin"; /* os.defpath */

    p = path;
    for (;;) {
        const char *end = strchr(p, ':');
        size_t dlen = end ? (size_t)(end - p) : strlen(p);
        char *cand;
        int e;

        if (dlen == 0) {
            cand = xstrdup(file);
        } else {
            int have_slash = p[dlen - 1] == '/';
            size_t off = 0;

            cand = xmalloc(dlen + (have_slash ? 0 : 1) + flen + 1);
            memcpy(cand, p, dlen);
            off = dlen;
            if (!have_slash)
                cand[off++] = '/';
            memcpy(cand + off, file, flen);
            cand[off + flen] = '\0';
        }

        execve(cand, args, environ);
        e = errno;
        free(cand);

        switch (e) {
        case ENOENT:
        case ENOTDIR:
        case ENODEV:
        case ESTALE:
        case ETIMEDOUT:
            break; /* component missing: keep searching */
        case EACCES:
        case EPERM:
        case ENOEXEC:
            if (saved == ENOENT)
                saved = e;
            break; /* recoverable/permission: keep searching */
        default:
            child_fail(errfd, e); /* fatal, report immediately */
        }

        if (!end)
            break;
        p = end + 1;
    }
    child_fail(errfd, saved);
}

/*
 * Spawn argv[0] with execvp semantics in its own process group.  The lock fd
 * is inherited (flock locks live on the open file description).  Returns the
 * child pid, or -1 with *err_no set if exec failed / fork failed.
 */
static pid_t spawn_child(char **args, int *err_no)
{
    int errpipe[2];
    pid_t pid;

    if (pipe(errpipe) != 0) {
        *err_no = errno;
        return -1;
    }
    /* CLOEXEC: the write end closes on a successful exec. */
    if (fcntl(errpipe[0], F_SETFD, FD_CLOEXEC) == -1) {
        /* ignore */
    }
    if (fcntl(errpipe[1], F_SETFD, FD_CLOEXEC) == -1) {
        /* ignore */
    }

    fflush(NULL);

    pid = fork();
    if (pid < 0) {
        *err_no = errno;
        close(errpipe[0]);
        close(errpipe[1]);
        return -1;
    }

    if (pid == 0) {
        struct sigaction dfl;

        close(errpipe[0]);
        setpgid(0, 0);

        memset(&dfl, 0, sizeof dfl);
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(SIGINT, &dfl, NULL);
        sigaction(SIGTERM, &dfl, NULL);

        child_exec(args, errpipe[1]);
        _exit(1); /* not reached */
    }

    close(errpipe[1]);

    {
        int e = 0;
        size_t got = 0;

        while (got < sizeof e) {
            ssize_t n = read(errpipe[0], (char *)&e + got,
                             sizeof e - got);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (n == 0)
                break;
            got += (size_t)n;
        }
        close(errpipe[0]);

        if (got == sizeof e) {
            int st;
            while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
                /* reap the failed child */
            }
            *err_no = e;
            return -1;
        }
    }

    return pid;
}

/* ------------------------------------------------------------------------- */
/* locking                                                                    */
/* ------------------------------------------------------------------------- */

static int run_locked(int fd, int argc, char **argv, const char *lock_file)
{
    int announced = 0;
    int sig;
    char *cmd;
    pid_t child;
    int exec_errno = 0;
    int st = 0;
    int reaped = 0;
    int code = 1;

    /* A signal that arrived before we could start must not start work. */
    sig = first_pending_signal();
    if (sig) {
        close(fd);
        return 128 + sig;
    }

    for (;;) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0)
            break;
        if (errno == EINTR)
            continue;
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            struct timespec ts;

            sig = first_pending_signal();
            if (sig) {
                close(fd);
                return 128 + sig;
            }
            if (!announced) {
                announce_wait(lock_file);
                announced = 1;
            }
            ts.tv_sec = 0;
            ts.tv_nsec = 100000000L; /* 100 ms */
            while (nanosleep(&ts, &ts) != 0) {
                if (errno != EINTR)
                    break;
                sig = first_pending_signal();
                if (sig) {
                    close(fd);
                    return 128 + sig;
                }
            }
            continue;
        }
        fprintf(stderr, "tlock: cannot lock %s: %s\n", lock_file,
                strerror(errno));
        close(fd);
        return 1;
    }

    cmd = join_args(argc, argv);
    write_metadata(fd, cmd);
    free(cmd);

    child = spawn_child(argv, &exec_errno);
    if (child < 0) {
        if (exec_errno == ENOENT || exec_errno == ENOTDIR) {
            fprintf(stderr, "tlock: command not found: %s\n", argv[0]);
            code = 127;
        } else if (exec_errno == EACCES || exec_errno == EPERM) {
            fprintf(stderr, "tlock: permission denied: %s\n", argv[0]);
            code = 126;
        } else {
            fprintf(stderr, "tlock: cannot run %s: [Errno %d] %s: '%s'\n",
                    argv[0], exec_errno, strerror(exec_errno), argv[0]);
            code = 1;
        }
        release_lock(fd);
        close(fd);
        return code;
    }

    g_child_pgid = (sig_atomic_t)child;
    g_child_live = 1;

    /* Replay signals that arrived before the child existed. */
    for (sig_atomic_t i = 0; i < g_nsignals; i++)
        killpg(child, (int)g_signals[i]);

    for (;;) {
        pid_t r = waitpid(child, &st, 0);
        if (r == child) {
            reaped = 1;
            break;
        }
        if (r < 0 && errno == EINTR)
            continue;
        break;
    }
    g_child_live = 0;

    code = 1;
    if (reaped) {
        if (WIFSIGNALED(st))
            code = 128 + WTERMSIG(st);
        else if (WIFEXITED(st))
            code = WEXITSTATUS(st);
    }

    /*
     * If the child is still running (unexpected waitpid failure), keep the
     * lock: the child inherited the fd, so the flock must outlive us.
     */
    if (reaped)
        release_lock(fd);
    close(fd);
    return code;
}

int main(int argc, char **argv)
{
    char *lock_file;
    char *parent;
    char *slash;
    int fd;
    int code;

    install_signal_handlers();

    if (argc < 2 || strcmp(argv[1], "-h") == 0 ||
        strcmp(argv[1], "--help") == 0) {
        fputs(USAGE, stderr);
        return 2;
    }

    lock_file = lock_path();

    parent = xstrdup(lock_file);
    slash = strrchr(parent, '/');
    if (slash) {
        char *failed = NULL;

        if (slash == parent)
            parent[1] = '\0';
        else
            *slash = '\0';
        if (make_dirs(parent, &failed) != 0) {
            int e = errno;
            fprintf(stderr,
                    "tlock: cannot open lock file %s: [Errno %d] %s: '%s'\n",
                    lock_file, e, strerror(e), failed ? failed : lock_file);
            free(failed);
            free(parent);
            free(lock_file);
            return 1;
        }
    }
    free(parent);

    fd = open(lock_file, O_CREAT | O_RDWR, 0600);
    if (fd < 0) {
        int e = errno;
        fprintf(stderr,
                "tlock: cannot open lock file %s: [Errno %d] %s: '%s'\n",
                lock_file, e, strerror(e), lock_file);
        free(lock_file);
        return 1;
    }
    if (fchmod(fd, 0600) != 0) {
        /* ignore */
    }

    if (strcmp(argv[1], "--check") == 0 ||
        strcmp(argv[1], "--status") == 0) {
        int status_mode = strcmp(argv[1], "--status") == 0;
        int rc = 1;

        for (;;) {
            if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
                rc = 0;
                break;
            }
            if (errno == EINTR)
                continue;
            break;
        }

        if (rc == 0) {
            if (flock(fd, LOCK_UN) != 0) {
                /* ignore */
            }
            if (status_mode)
                puts("free");
        } else if (status_mode) {
            print_status_locked(lock_file);
        }
        close(fd);
        free(lock_file);
        return rc;
    }

    code = run_locked(fd, argc - 1, argv + 1, lock_file);
    free(lock_file);
    return code;
}
