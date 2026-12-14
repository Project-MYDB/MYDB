#ifndef MYDB_PG_QUERY_H
#define MYDB_PG_QUERY_H

#include "pg_conn.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * pg_query.h — the Simple Query flow ('Q').
 *
 * TEMPORARY TEXT BRIDGE (milestone 3).  The statement runs through
 * engine_execute_sql and MyDB's formatted text is sent back as one row of
 * one text column named "result".  Milestone 4 replaces this with real
 * columns and rows.
 */

/* Longest SQL string accepted.  The engine's result buffer is the same
 * size, and the MyDB protocol has the same limit. */
#define PG_MAX_QUERY_LEN  65535

/* Run `sql` (NUL-terminated) and queue the reply, ending with
 * ReadyForQuery, then send it.  Returns 0 to keep the connection, -1 if
 * the reply could not be sent. */
int pg_query_run(PgConn *pc, int fd, struct EngineState *eng, const char *sql);

/* ReadyForQuery.  Transaction status is always 'I' until milestone 5. */
int pg_send_ready(PgConn *pc, int fd);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_PG_QUERY_H */
