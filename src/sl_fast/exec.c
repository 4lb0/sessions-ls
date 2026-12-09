/* exec.c — the two subprocess shapes the pipeline needs (`run()` from the
 * Python source: capture stdout, 5 s deadline, empty output on failure). */
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SL_FD_CLOSE_MAX 256
#define SL_RUN_TIMEOUT_MS 5000

static double monotonic_now(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static pid_t spawn(char **argv, int *readfd)
{
    int pfd[2];
    pid_t pid;

    *readfd = -1;
    if (!argv || !argv[0])
        return -1;
    if (pipe(pfd) != 0)
        return -1;
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        int devnull;
        int fd;
        if (dup2(pfd[1], STDOUT_FILENO) < 0)
            _exit(127);
        devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            if (devnull != STDERR_FILENO)
                (void)dup2(devnull, STDERR_FILENO);
            else
                (void)fcntl(devnull, F_SETFD, 0);
        }
        if (pfd[0] > STDERR_FILENO)
            close(pfd[0]);
        if (pfd[1] > STDERR_FILENO)
            close(pfd[1]);
        /* close_fds=True in subprocess.run(): do not leak sqlite handles. */
        for (fd = 3; fd < SL_FD_CLOSE_MAX; fd++)
            close(fd);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pfd[1]);
    *readfd = pfd[0];
    return pid;
}

void sl_run_begin(SlRun *run, SlJob *jobs, size_t n, int timeout_ms)
{
    size_t i;

    run->jobs = jobs;
    run->n = n;
    run->pids = xcalloc(n ? n : 1, sizeof *run->pids);
    run->fds = xmalloc((n ? n : 1) * sizeof *run->fds);
    run->bufs = xcalloc(n ? n : 1, sizeof *run->bufs);
    for (i = 0; i < n; i++) {
        jobs[i].out = NULL;
        jobs[i].outlen = 0;
        jobs[i].ok = 0;
        sb_init(&run->bufs[i]);
        run->fds[i] = -1;
        run->pids[i] = -1;
    }
    run->deadline = monotonic_now() + (double)timeout_ms / 1000.0;
    for (i = 0; i < n; i++)
        run->pids[i] = spawn(jobs[i].argv, &run->fds[i]);
}

void sl_run_end(SlRun *run)
{
    SlJob *jobs = run->jobs;
    size_t n = run->n;
    pid_t *pids = run->pids;
    int *fds = run->fds;
    sbuf *bufs = run->bufs;
    struct pollfd *pf;
    size_t i, open_count = 0;
    int timed_out = 0;
    char tmp[65536];

    if (n == 0) {
        free(pids);
        free(fds);
        free(bufs);
        run->pids = NULL;
        run->fds = NULL;
        run->bufs = NULL;
        return;
    }
    pf = xcalloc(n, sizeof *pf);
    for (i = 0; i < n; i++) {
        if (fds[i] >= 0)
            open_count++;
    }

    while (open_count > 0) {
        size_t live = 0, k;
        int r, wait_ms;
        double left;

        for (i = 0; i < n; i++) {
            if (fds[i] >= 0) {
                pf[live].fd = fds[i];
                pf[live].events = POLLIN;
                pf[live].revents = 0;
                live++;
            }
        }
        if (!live)
            break;
        left = run->deadline - monotonic_now();
        if (left <= 0.0) {
            timed_out = 1;
            break;
        }
        wait_ms = (int)(left * 1000.0);
        if (wait_ms < 1)
            wait_ms = 1;
        r = poll(pf, (nfds_t)live, wait_ms);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (r == 0) {
            timed_out = 1;
            break;
        }
        k = 0;
        for (i = 0; i < n; i++) {
            ssize_t got;
            int fd = fds[i];
            if (fd < 0)
                continue;
            if (pf[k].revents == 0) {
                k++;
                continue;
            }
            k++;
            for (;;) {
                got = read(fd, tmp, sizeof tmp);
                if (got > 0) {
                    sb_add(&bufs[i], tmp, (size_t)got);
                    if ((size_t)got < sizeof tmp)
                        break;
                    continue;
                }
                if (got == 0) {
                    close(fd);
                    fds[i] = -1;
                    open_count--;
                    break;
                }
                if (errno == EINTR)
                    continue;
                close(fd);
                fds[i] = -1;
                open_count--;
                break;
            }
        }
    }

    if (timed_out) {
        for (i = 0; i < n; i++) {
            if (pids[i] > 0)
                (void)kill(pids[i], SIGKILL);
        }
    }
    for (i = 0; i < n; i++) {
        if (fds[i] >= 0) {
            close(fds[i]);
            fds[i] = -1;
        }
    }
    for (i = 0; i < n; i++) {
        int status = 0;
        pid_t got;
        size_t blen;
        if (pids[i] <= 0) {
            jobs[i].out = sb_take(&bufs[i]);
            jobs[i].outlen = 0;
            jobs[i].ok = 0;
            continue;
        }
        do {
            got = waitpid(pids[i], &status, 0);
        } while (got < 0 && errno == EINTR);
        blen = bufs[i].len;
        jobs[i].out = sb_take(&bufs[i]);
        jobs[i].outlen = blen;
        jobs[i].ok = (!timed_out && got == pids[i] && WIFEXITED(status) &&
                      WEXITSTATUS(status) == 0)
                         ? 1
                         : 0;
    }
    free(pids);
    free(fds);
    free(bufs);
    free(pf);
    run->pids = NULL;
    run->fds = NULL;
    run->bufs = NULL;
}

void sl_run_many(SlJob *jobs, size_t n, int timeout_ms)
{
    SlRun run;
    sl_run_begin(&run, jobs, n, timeout_ms);
    sl_run_end(&run);
}

int sl_run(char **argv, char **out, size_t *outlen)
{
    SlJob job;
    job.argv = argv;
    sl_run_many(&job, 1, SL_RUN_TIMEOUT_MS);
    if (out)
        *out = job.out;
    else
        free(job.out);
    if (outlen)
        *outlen = job.outlen;
    return job.ok ? 0 : -1;
}

/* shutil.which(name): regular file + X_OK, first hit along PATH. */
char *sl_which(const char *name)
{
    const char *path;
    const char *p;
    char *cand;
    struct stat st;

    if (!name || !*name)
        return NULL;
    if (strchr(name, '/')) {
        if (stat(name, &st) == 0 && S_ISREG(st.st_mode) &&
            access(name, X_OK) == 0)
            return xstrdup(name);
        return NULL;
    }
    path = getenv("PATH");
    if (!path)
        path = "";
    p = path;
    for (;;) {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        cand = dlen ? xstrndup(p, dlen) : xstrdup(".");
        {
            char *full = sl_join(cand, name);
            free(cand);
            if (stat(full, &st) == 0 && S_ISREG(st.st_mode) &&
                access(full, X_OK) == 0)
                return full;
            free(full);
        }
        if (!colon)
            break;
        p = colon + 1;
    }
    return NULL;
}
