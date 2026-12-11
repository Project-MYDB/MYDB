#include "pg_buf.h"

#include <arpa/inet.h>   /* htons, htonl */
#include <stdlib.h>
#include <string.h>

#define PGBUF_INITIAL_CAP  256

void pgbuf_init(PgBuf *b)
{
    memset(b, 0, sizeof(*b));
}

void pgbuf_reset(PgBuf *b)
{
    b->len    = 0;
    b->failed = false;
}

void pgbuf_free(PgBuf *b)
{
    free(b->data);
    pgbuf_init(b);
}

/* Make room for `n` more bytes.  False (and `failed`) if that is not
 * possible. */
static bool reserve(PgBuf *b, size_t n)
{
    if (b->failed) return false;
    if (n <= b->cap - b->len) return true;

    /* No message may exceed Int32; this also rules out size_t overflow. */
    if (n > (size_t)INT32_MAX || b->len > (size_t)INT32_MAX - n) {
        b->failed = true;
        return false;
    }

    size_t need = b->len + n;
    size_t cap  = b->cap ? b->cap : PGBUF_INITIAL_CAP;
    while (cap < need) cap *= 2;

    uint8_t *data = realloc(b->data, cap);
    if (!data) {
        b->failed = true;
        return false;
    }
    b->data = data;
    b->cap  = cap;
    return true;
}

void pgbuf_putbytes(PgBuf *b, const void *p, size_t n)
{
    if (n == 0 || !reserve(b, n)) return;
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

void pgbuf_putbyte(PgBuf *b, uint8_t v)
{
    pgbuf_putbytes(b, &v, 1);
}

void pgbuf_put16(PgBuf *b, int16_t v)
{
    uint16_t be = htons((uint16_t)v);
    pgbuf_putbytes(b, &be, sizeof(be));
}

void pgbuf_put32(PgBuf *b, int32_t v)
{
    uint32_t be = htonl((uint32_t)v);
    pgbuf_putbytes(b, &be, sizeof(be));
}

void pgbuf_putstr(PgBuf *b, const char *s)
{
    pgbuf_putbytes(b, s, strlen(s) + 1);
}

size_t pgbuf_begin(PgBuf *b, char type)
{
    pgbuf_putbyte(b, (uint8_t)type);
    size_t at = b->len;
    pgbuf_put32(b, 0);               /* filled in by pgbuf_end */
    return at;
}

void pgbuf_end(PgBuf *b, size_t at)
{
    if (b->failed) return;
    uint32_t be = htonl((uint32_t)(b->len - at));
    memcpy(b->data + at, &be, sizeof(be));
}
