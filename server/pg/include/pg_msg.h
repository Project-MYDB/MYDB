#ifndef MYDB_PG_MSG_H
#define MYDB_PG_MSG_H

#include "pg_buf.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * pg_msg.h — builders for backend messages that have more than a few
 * fields.  Each appends one complete message to `b`.
 */

/* ErrorResponse with the fields S, V, C and M.  `severity` is "ERROR" or
 * "FATAL"; `sqlstate` is the 5-character code. */
void pg_msg_error(PgBuf *b, const char *severity, const char *sqlstate,
                  const char *message);

/* RowDescription for a result of one column of type text (OID 25),
 * variable length, text format. */
void pg_msg_row_description_text(PgBuf *b, const char *column_name);

/* DataRow with one text value of `len` bytes. */
void pg_msg_data_row_text(PgBuf *b, const char *value, size_t len);

/* CommandComplete with the tag, e.g. "SELECT 1". */
void pg_msg_command_complete(PgBuf *b, const char *tag);

/* EmptyQueryResponse: the query string held no statement. */
void pg_msg_empty_query(PgBuf *b);

/* NegotiateProtocolVersion: the newest minor version of protocol 3 the
 * server supports, then the `_pq_.` option names it does not recognise. */
void pg_msg_negotiate_version(PgBuf *b, int32_t newest_minor,
                              const char *const *options, int n_options);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_PG_MSG_H */
