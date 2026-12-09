/* main.c — argument handling for the non-interactive modes.
 *
 * There is no TUI here: when invoked with no flags on a terminal the plain
 * listing is printed instead of opening the picker.  Everything else
 * (--count, --json, --plain, --header, --version, --help) mirrors the Python
 * script byte for byte.
 */
#include "common.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static sbuf g_out;

static void write_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w > 0) {
            p += w;
            n -= (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR)
            continue;
        return; /* EPIPE and friends: nothing useful left to do */
    }
}

static void usage(FILE *f, const char *prog)
{
    fprintf(f,
            "usage: %s [-h] [--plain] [--json] [--header] [--watch SECONDS]\n"
            "       [--interval SECONDS] [--count] [--version]\n"
            "\n"
            "List terminal coding agents running in tmux panes and jump to "
            "them.\n"
            "\n"
            "options:\n"
            "  -h, --help            show this help message and exit\n"
            "  --plain, -l           print the list and exit (like ls -lht)\n"
            "  --json                print JSON and exit\n"
            "  --header              print a header row in plain mode\n"
            "  --watch SECONDS, -w SECONDS\n"
            "                        plain mode: reprint the list every N "
            "seconds\n"
            "  --interval SECONDS    interactive refresh interval (default: "
            "1s)\n"
            "  --count               print the tmux status-bar agent counters "
            "and exit\n"
            "  --version             show program's version number and exit\n",
            prog);
}

typedef struct {
    bool count, json, plain, header, version, help, has_watch;
    double watch;
    double interval;
} Options;

static int ambiguous(const char *prog, const char *opt)
{
    fprintf(stderr, "%s: error: ambiguous option: %s\n", prog, opt);
    return 2;
}

/* Unique-prefix long option matching, like argparse's abbreviation. */
static int parse_args(int argc, char **argv, Options *o, const char **extra,
                      int *nextra)
{
    static const char *names[] = {"plain",  "json",     "header", "watch",
                                 "interval", "count",  "version", "help",
                                 NULL};
    static const bool takes_value[] = {false, false, false, true,
                                       true,  false, false, false};
    const char *prog = sl_basename_ptr(argv[0]);
    int i;

    if (!prog || !*prog)
        prog = "sessions-ls";
    memset(o, 0, sizeof *o);
    o->interval = 1.0;
    *nextra = 0;

    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--") == 0) {
            for (i++; i < argc; i++)
                extra[(*nextra)++] = argv[i];
            break;
        }
        if (arg[0] == '-' && arg[1] == '-' && arg[2]) {
            const char *name = arg + 2;
            const char *eq = strchr(name, '=');
            size_t nlen = eq ? (size_t)(eq - name) : strlen(name);
            const char *value = eq ? eq + 1 : NULL;
            int found = -1, matches = 0, k;

            for (k = 0; names[k]; k++) {
                if (strlen(names[k]) == nlen &&
                    memcmp(names[k], name, nlen) == 0) {
                    found = k;
                    matches = 1;
                    break;
                }
            }
            if (found < 0) {
                for (k = 0; names[k]; k++) {
                    if (nlen && strncmp(names[k], name, nlen) == 0) {
                        found = k;
                        matches++;
                    }
                }
            }
            if (matches == 0) {
                fprintf(stderr,
                        "%s: error: unrecognized arguments: %s\n", prog, arg);
                return 2;
            }
            if (matches > 1)
                return ambiguous(prog, arg);
            if (takes_value[found]) {
                if (!value) {
                    if (i + 1 >= argc) {
                        fprintf(stderr,
                                "%s: error: argument --%s: expected one "
                                "argument\n",
                                prog, names[found]);
                        return 2;
                    }
                    value = argv[++i];
                }
                if (found == 3) {
                    o->watch = strtod(value, NULL);
                    o->has_watch = true;
                } else {
                    o->interval = strtod(value, NULL);
                }
                continue;
            }
            if (value) {
                fprintf(stderr,
                        "%s: error: argument --%s: ignored explicit argument "
                        "'%s'\n",
                        prog, names[found], value);
                return 2;
            }
            if (found == 0)
                o->plain = true;
            else if (found == 1)
                o->json = true;
            else if (found == 2)
                o->header = true;
            else if (found == 5)
                o->count = true;
            else if (found == 6)
                o->version = true;
            else
                o->help = true;
            continue;
        }
        if (arg[0] == '-' && arg[1] && arg[1] != '-') {
            /* Short options: -l, -h, -w SECONDS / -wSECONDS */
            const char *p = arg + 1;
            while (*p) {
                if (*p == 'l') {
                    o->plain = true;
                    p++;
                } else if (*p == 'h') {
                    o->help = true;
                    p++;
                } else if (*p == 'w') {
                    const char *value = p[1] ? p + 1 : NULL;
                    if (!value) {
                        if (i + 1 >= argc) {
                            fprintf(stderr,
                                    "%s: error: argument -w/--watch: "
                                    "expected one argument\n",
                                    prog);
                            return 2;
                        }
                        value = argv[++i];
                    }
                    o->watch = strtod(value, NULL);
                    o->has_watch = true;
                    p += strlen(p);
                } else {
                    fprintf(stderr,
                            "%s: error: unrecognized arguments: -%c\n", prog,
                            *p);
                    return 2;
                }
            }
            continue;
        }
        extra[(*nextra)++] = arg;
    }
    return 0;
}

static int do_count(void)
{
    int oom;

    sb_reset(&g_out);
    oom = setjmp(sl_oom_jmp);
    if (oom == 0) {
        size_t n = 0;
        Agent *agents;
        sl_oom_armed = 1;
        agents = sl_collect(&n);
        sl_render_counters(agents, n, &g_out);
        sl_oom_armed = 0;
    } else {
        sl_oom_armed = 0;
        sb_reset(&g_out); /* print nothing rather than half a status bar */
    }
    write_all(STDOUT_FILENO, g_out.p ? g_out.p : "", g_out.len);
    return 0;
}

static bool tmux_server_running(void)
{
    char *argv[6];
    char *out = NULL;
    size_t olen = 0, a = 0, b = 0;
    bool ok;

    argv[0] = (char *)"tmux";
    argv[1] = (char *)"list-panes";
    argv[2] = (char *)"-a";
    argv[3] = (char *)"-F";
    argv[4] = (char *)"#{pane_id}";
    argv[5] = NULL;
    (void)sl_run(argv, &out, &olen);
    if (out)
        sl_strip_bounds(out, &a, &b);
    ok = (b > a);
    free(out);
    return ok;
}

static void sleep_seconds(double seconds)
{
    struct timespec ts;
    if (seconds <= 0)
        return;
    ts.tv_sec = (time_t)seconds;
    ts.tv_nsec = (long)((seconds - (double)ts.tv_sec) * 1e9);
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        continue;
}

int main(int argc, char **argv)
{
    Options o;
    const char **extra;
    int nextra = 0, rc;
    size_t n = 0;
    Agent *agents;

    (void)signal(SIGPIPE, SIG_IGN);
    sb_init(&g_out);
    extra = xcalloc((size_t)argc + 1, sizeof *extra);
    rc = parse_args(argc, argv, &o, extra, &nextra);
    if (rc != 0) {
        usage(stderr, sl_basename_ptr(argv[0]));
        return rc;
    }
    if (o.help) {
        usage(stdout, sl_basename_ptr(argv[0]));
        return 0;
    }
    if (o.version) {
        write_all(STDOUT_FILENO, "sessions-ls " SL_VERSION "\n",
                  strlen("sessions-ls " SL_VERSION "\n"));
        return 0;
    }

    if (o.count || (nextra > 0 && strcmp(extra[0], "count") == 0))
        return do_count();

    if (!sl_which("tmux")) {
        fputs("sessions-ls: tmux not found\n", stderr);
        return 1;
    }
    if (!tmux_server_running()) {
        fputs("sessions-ls: no tmux server running\n", stderr);
        return 1;
    }

    if (o.has_watch) {
        for (;;) {
            sb_reset(&g_out);
            if (setjmp(sl_oom_jmp) == 0) {
                sl_oom_armed = 1;
                agents = sl_collect(&n);
                sl_render_plain(agents, n, o.header, &g_out);
                sl_oom_armed = 0;
            } else {
                sl_oom_armed = 0;
                sb_reset(&g_out);
            }
            if (isatty(STDOUT_FILENO))
                write_all(STDOUT_FILENO, "\x1b[H\x1b[J", 6);
            write_all(STDOUT_FILENO, g_out.p ? g_out.p : "", g_out.len);
            write_all(STDOUT_FILENO, "\n", 1);
            sleep_seconds(o.watch);
        }
    }

    sb_reset(&g_out);
    if (setjmp(sl_oom_jmp) == 0) {
        sl_oom_armed = 1;
        agents = sl_collect(&n);
        if (o.json)
            sl_render_json(agents, n, &g_out);
        else
            sl_render_plain(agents, n, o.header, &g_out);
        sl_oom_armed = 0;
    } else {
        sl_oom_armed = 0;
        fputs("sl-fast: out of memory\n", stderr);
        return 1;
    }
    if (o.json) {
        write_all(STDOUT_FILENO, g_out.p ? g_out.p : "", g_out.len);
        write_all(STDOUT_FILENO, "\n", 1);
        return 0;
    }
    if (g_out.len) {
        write_all(STDOUT_FILENO, g_out.p, g_out.len);
        write_all(STDOUT_FILENO, "\n", 1);
    }
    return 0;
}
