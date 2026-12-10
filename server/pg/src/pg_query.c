#include "pg_query.h"
#include "pg_errcodes.h"
#include "pg_io.h"
#include "pg_msg.h"
#include "pg_result_sink.h"
#include "pg_protocol.h"

#include "engine.h"

#include <ctype.h>

int pg_send_ready(PgConn *pc, int fd)
{
    size_t at = pgbuf_begin(&pc->out, PqMsg_ReadyForQuery);
    pgbuf_putbyte(&pc->out, 'I');
    pgbuf_end(&pc->out, at);
    return pg_flush(&pc->out, fd);
}

/* True if the string has no statement: only spaces and semicolons. */
static int is_blank(const char *s)
{
    for (; *s; s++)
        if (*s != ';' && !isspace((unsigned char)*s)) return 0;
    return 1;
}

int pg_query_run(PgConn *pc, int fd, struct EngineState *eng, const char *sql)
{
    if (is_blank(sql)) {
        pg_msg_empty_query(&pc->out);
        return pg_send_ready(pc, fd);
    }

    /* The result goes straight into PostgreSQL messages: T and D for a
     * result set, C when the statement is done, or E if it failed. */
    PgSink sink;
    pg_sink_init(&sink, &pc->out, fd);
    engine_execute_sql_sink(eng, pc->conn_id, sql, &sink.base);

    if (sink.failed) return -1;      /* the client's socket broke mid-result */
    return pg_send_ready(pc, fd);
}
