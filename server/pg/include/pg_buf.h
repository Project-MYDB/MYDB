#ifndef MYDB_PG_BUF_H
#define MYDB_PG_BUF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * pg_buf.h — growable buffer that builds PostgreSQL backend messages.
 *
 * A message is: 1 type byte, an Int32 length, then the body.  The length
 * counts itself and the body, but not the type byte.  All integers are
 * big-endian.
 *
 *     size_t at = pgbuf_begin(&b, PqMsg_ReadyForQuery);
 *     pgbuf_putbyte(&b, 'I');
 *     pgbuf_end(&b, at);
 *     if (b.failed) ...          // check once, before sending
 *
 * Several messages may be built back to back and sent with one write.
 *
 * If an allocation fails (or a message grows past what Int32 can hold),
 * `failed` is set and every later write does nothing, so callers do not
 * need to check each call.  The contents must not be sent then.
 */

typedef struct {
    uint8_t *data;
    size_t   len;       /* bytes written */
    size_t   cap;       /* bytes allocated */
    bool     failed;    /* sticky; cleared by pgbuf_reset */
} PgBuf;

/* Empty buffer; allocates nothing until the first write. */
void pgbuf_init(PgBuf *b);

/* Forget the contents and clear `failed`, keeping the allocation. */
void pgbuf_reset(PgBuf *b);

/* Release the memory; the buffer is as after pgbuf_init. */
void pgbuf_free(PgBuf *b);

/* Start a message: write `type` and 4 placeholder bytes.  Returns the
 * offset of the length field, to be passed to pgbuf_end. */
size_t pgbuf_begin(PgBuf *b, char type);

/* Finish the message begun at `at`: fill in its length. */
void pgbuf_end(PgBuf *b, size_t at);

void pgbuf_putbyte(PgBuf *b, uint8_t v);
void pgbuf_put16(PgBuf *b, int16_t v);
void pgbuf_put32(PgBuf *b, int32_t v);
void pgbuf_putstr(PgBuf *b, const char *s);   /* bytes + terminating \0 */
void pgbuf_putbytes(PgBuf *b, const void *p, size_t n);   /* no \0 */

#ifdef __cplusplus
}
#endif

#endif /* MYDB_PG_BUF_H */
