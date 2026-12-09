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

/* NegotiateProtocolVersion: the newest minor version of protocol 3 the
 * server supports, then the `_pq_.` option names it does not recognise. */
void pg_msg_negotiate_version(PgBuf *b, int32_t newest_minor,
                              const char *const *options, int n_options);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_PG_MSG_H */
