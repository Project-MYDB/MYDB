#ifndef MYDB_PG_AUTH_H
#define MYDB_PG_AUTH_H

#include "pg_conn.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * pg_auth.h — logging a PostgreSQL client in.
 *
 * Both functions return 0 to keep the connection and -1 to close it, like
 * pg_conn_service.  Every failure has already been reported to the client
 * with a FATAL ErrorResponse by the time they return -1.
 */

/* The StartupMessage has been read (pc->user etc. are set): pick the method
 * for this connection and begin.  Password sends
 * AuthenticationCleartextPassword and waits. */
int pg_auth_start(PgConn *pc, int fd, struct EngineState *eng);

/* State PG_ST_AUTH_PASSWORD: read the client's password message. */
int pg_auth_password(PgConn *pc, int fd, struct EngineState *eng);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_PG_AUTH_H */
