#ifndef MYDB_PG_IO_H
#define MYDB_PG_IO_H

#include <stddef.h>
#include <stdint.h>

#include "pg_buf.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Socket helpers shared by the pgwire files. */

/* Read / write exactly n bytes and nothing more: after the one-byte answer
 * to an SSLRequest, no byte past the request may have been consumed.
 * Return 0, or -1 on EOF, timeout or error. */
int  pg_read_exact(int fd, void *buf, size_t n);
int  pg_write_exact(int fd, const void *buf, size_t n);

/* Send everything built in `b`, then empty it.  -1 if it cannot be sent
 * (or the buffer ran out of memory, in which case nothing is sent). */
int  pg_flush(PgBuf *b, int fd);

/* The type byte and Int32 length of the next message.  `*len` is the
 * length field as sent (it counts itself, so the body is len - 4). */
int  pg_read_msg_header(int fd, uint8_t *type, uint32_t *len);

/* Read and throw away n bytes. */
int  pg_skip(int fd, size_t n);

/* Seconds on a clock that never goes backwards. */
int64_t pg_now(void);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_PG_IO_H */
