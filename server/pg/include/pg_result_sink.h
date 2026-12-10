#ifndef MYDB_PG_RESULT_SINK_H
#define MYDB_PG_RESULT_SINK_H

#include <stdint.h>

#include "pg_buf.h"
#include "result_sink.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * pg_result_sink.h — a ResultSink that writes PostgreSQL messages.
 *
 *   begin_rows  RowDescription ('T'), with the type of every column
 *   row         DataRow ('D'), values in text format, NULL as length -1
 *   complete    CommandComplete ('C') with the command tag
 *   error       ErrorResponse ('E')
 *
 * Messages are built in `out` and sent to `fd` whenever PG_SINK_FLUSH_AT
 * bytes have piled up, so a large result is not held in memory.  The
 * caller ends the statement with ReadyForQuery and a last flush.
 *
 * A statement that makes several result sets (DESCRIBE SCHEMA) can only
 * send one in PostgreSQL: the first is sent, the others are dropped.
 */

#define PG_SINK_FLUSH_AT  (64 * 1024)

typedef struct PgSink {
    ResultSink  base;      /* must stay first; base.ctx points to this struct */
    PgBuf      *out;
    int         fd;
    int         ncols;     /* columns of the result set being sent       */
    int64_t     nrows;     /* rows sent in the first result set          */
    int         sets;      /* result sets started so far                 */
    int         failed;    /* a send failed: every callback now fails    */
    int         sent_error;
} PgSink;

/* `out` collects the output, `fd` is the client socket. */
void pg_sink_init(PgSink *s, PgBuf *out, int fd);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_PG_RESULT_SINK_H */
