#ifndef MYDB_PG_CONN_H
#define MYDB_PG_CONN_H

#include "pg_buf.h"
#include "pg_startup.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * pg_conn.h — per-connection pgwire state.
 *
 * One PgConn hangs off each server Session that arrived on a PostgreSQL
 * listener.  This layer is handed the socket fd and never sees Session,
 * so mydb_pgwire does not depend on mydb_server.
 *
 * The client speaks first: nothing is sent when the connection is accepted.
 */

/* Reads and writes on a PG socket give up after this long.  Reads are
 * blocking, so without it a client that sends half a packet would freeze
 * every other session. */
#define PG_SOCKET_TIMEOUT_SEC  30

typedef enum {
    PG_ST_STARTUP = 0,    /* waiting for SSL/GSS/Cancel/Startup packet */
    PG_ST_CLOSED
} PgState;

typedef struct PgConn {
    PgState  state;
    int      sent_ssl_reply;      /* each answered at most once */
    int      sent_gss_reply;
    uint32_t proto_version;       /* e.g. 0x00030000 */
    char     user[MAX_USERNAME];
    char     database[PG_MAX_DBNAME];
    char     application_name[PG_MAX_APPNAME];
    PgBuf    out;                 /* pending output */
} PgConn;

/* A new connection in PG_ST_STARTUP, or NULL if out of memory. */
PgConn *pg_conn_create(void);

/* Release it.  Does not close the socket.  NULL is allowed. */
void    pg_conn_free(PgConn *pc);

/* Set the read and write timeouts on a PG socket. */
void    pg_conn_set_timeouts(int fd);

/* The socket is readable: read and act on one packet or message.  Returns
 * 0 to keep the connection, -1 to close it.  Login is not written yet, so
 * a valid StartupMessage is answered with FATAL 28000 and closed. */
int     pg_conn_service(PgConn *pc, int fd);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_PG_CONN_H */
