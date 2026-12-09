/* fileio.c — bounded file reads and the str.splitlines() approximation the
 * JSONL readers use. */
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char *read_range(int fd, int64_t offset, int64_t want, size_t *outlen)
{
    sbuf buf;
    char tmp[65536];
    int64_t left = want;

    sb_init(&buf);
    if (offset > 0 && lseek(fd, (off_t)offset, SEEK_SET) == (off_t)-1) {
        sb_free(&buf);
        return NULL;
    }
    while (left > 0) {
        size_t chunk = sizeof tmp;
        ssize_t got;
        if ((int64_t)chunk > left)
            chunk = (size_t)left;
        got = read(fd, tmp, chunk);
        if (got > 0) {
            sb_add(&buf, tmp, (size_t)got);
            left -= got;
            continue;
        }
        if (got == 0)
            break;
        if (errno == EINTR)
            continue;
        sb_free(&buf);
        return NULL;
    }
    *outlen = buf.len;
    return sb_take(&buf);
}

static char *read_part(const char *path, size_t limit, bool from_end,
                       size_t *outlen, bool *truncated)
{
    int fd;
    struct stat st;
    int64_t size, start, want;
    char *out;

    *outlen = 0;
    *truncated = false;
    if (!path || !*path)
        return NULL;
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return NULL;
    }
    size = (int64_t)st.st_size;
    if (from_end && size > (int64_t)limit) {
        start = size - (int64_t)limit;
        want = (int64_t)limit;
        *truncated = true;
    } else if (!from_end && size > (int64_t)limit) {
        start = 0;
        want = (int64_t)limit;
        *truncated = true;
    } else {
        start = 0;
        want = size;
    }
    if (want < 0)
        want = 0;
    out = read_range(fd, start, want, outlen);
    close(fd);
    return out;
}

char *sl_read_tail(const char *path, size_t limit, size_t *outlen,
                   bool *truncated)
{
    return read_part(path, limit, true, outlen, truncated);
}

char *sl_read_head(const char *path, size_t limit, size_t *outlen,
                   bool *truncated)
{
    return read_part(path, limit, false, outlen, truncated);
}

SlLine *sl_split_lines(const char *buf, size_t len, size_t *nlines,
                       bool drop_first, bool drop_last)
{
    SlLine *lines;
    size_t cap = 0, n = 0, i = 0, start = 0;

    *nlines = 0;
    if (!buf)
        return NULL;
    lines = NULL;
    while (i < len) {
        if (buf[i] == '\n') {
            size_t e = i;
            if (n == cap) {
                cap = cap ? cap * 2 : 16;
                lines = xrealloc(lines, cap * sizeof *lines);
            }
            if (e > start && buf[e - 1] == '\r')
                e--;
            lines[n].p = buf + start;
            lines[n].n = e - start;
            n++;
            start = i + 1;
        }
        i++;
    }
    if (start < len) {
        size_t e = len;
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            lines = xrealloc(lines, cap * sizeof *lines);
        }
        if (e > start && buf[e - 1] == '\r')
            e--;
        lines[n].p = buf + start;
        lines[n].n = e - start;
        n++;
    }
    if (drop_first && n > 0) {
        memmove(lines, lines + 1, (n - 1) * sizeof *lines);
        n--;
    }
    if (drop_last && n > 0)
        n--;
    *nlines = n;
    return lines;
}
