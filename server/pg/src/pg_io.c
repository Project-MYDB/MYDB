#include "pg_io.h"

#include <errno.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

int pg_read_exact(int fd, void *buf, size_t n)
{
    uint8_t *p = buf;
    while (n > 0) {
        ssize_t r = read(fd, p, n);
        if (r > 0) { p += r; n -= (size_t)r; continue; }
        if (r < 0 && errno == EINTR) continue;
        return -1;                       /* EOF, timeout or error */
    }
    return 0;
}

int pg_write_exact(int fd, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    while (n > 0) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w > 0) { p += w; n -= (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        return -1;
    }
    return 0;
}

int pg_flush(PgBuf *b, int fd)
{
    int rc = 0;
    if (b->failed)
        rc = -1;
    else if (b->len > 0)
        rc = pg_write_exact(fd, b->data, b->len);
    pgbuf_reset(b);
    return rc;
}

int pg_read_msg_header(int fd, uint8_t *type, uint32_t *len)
{
    uint8_t h[5];
    if (pg_read_exact(fd, h, sizeof(h)) != 0) return -1;
    *type = h[0];
    *len  = ((uint32_t)h[1] << 24) | ((uint32_t)h[2] << 16) |
            ((uint32_t)h[3] << 8)  |  (uint32_t)h[4];
    return 0;
}

int pg_skip(int fd, size_t n)
{
    uint8_t junk[4096];
    while (n > 0) {
        size_t k = n < sizeof(junk) ? n : sizeof(junk);
        if (pg_read_exact(fd, junk, k) != 0) return -1;
        n -= k;
    }
    return 0;
}

int64_t pg_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec;
}
