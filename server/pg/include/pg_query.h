#ifndef MYDB_PG_QUERY_H
#define MYDB_PG_QUERY_H

#include "pg_conn.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * pg_query.h — the Simple Query flow ('Q').
 *
 * The statement runs through engine_execute_sql_sink with a PgSink, which
 * writes RowDescription / DataRow / CommandComplete (or ErrorResponse) as
 * the executor produces them.  Every Query ends with one ReadyForQuery.
 */

/* Longest SQL string accepted (the MyDB protocol has the same limit). */
#define PG_MAX_QUERY_LEN  65535

/* Run `sql` (NUL-terminated) and send the reply, ending with
 * ReadyForQuery.  Returns 0 to keep the connection, -1 if the reply could
 * not be sent. */
int pg_query_run(PgConn *pc, int fd, struct EngineState *eng, const char *sql);

/* ReadyForQuery.  Transaction status is always 'I' until milestone 5. */
int pg_send_ready(PgConn *pc, int fd);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_PG_QUERY_H */
