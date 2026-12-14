#ifndef MYDB_PG_CONN_H
#define MYDB_PG_CONN_H

#include <stdint.h>

#include "pg_buf.h"
#include "pg_config.h"
#include "pg_startup.h"

#ifdef __cplusplus
extern "C" {
#endif

struct EngineState;

/*
 * pg_conn.h — per-connection pgwire state.
 *
 * Each server Session holds one PgConn.  This layer is handed the socket fd
 * and the engine and never sees Session, so mydb_pgwire does not depend on
 * mydb_server.
 *
 * The client speaks first: nothing is sent when the connection is accepted.
 */

/* Reads and writes on a PG socket give up after this long.  Reads are
 * blocking, so without it a client that sends half a packet would freeze
 * every other session. */
#define PG_SOCKET_TIMEOUT_SEC  30

/* A connection that has not finished logging in by then is closed, so that
 * sockets that connect and say nothing cannot fill every session slot. */
#define PG_AUTH_TIMEOUT_SEC    60

/* Largest message accepted from a logged-in client (PostgreSQL allows 1 GB). */
#define PG_MAX_MESSAGE_LEN     (1024 * 1024)

typedef enum {
    PG_ST_STARTUP = 0,    /* waiting for SSL/GSS/Cancel/Startup packet */
    PG_ST_AUTH_PASSWORD,  /* sent R(3), waiting for the password        */
    PG_ST_READY,          /* logged in; waiting for Q, S, X ...         */
    PG_ST_CLOSED
} PgState;

typedef struct PgConn {
    PgState        state;
    const PgConfig *cfg;           /* the server's; outlives every PgConn  */
    int            is_local;       /* arrived on the Unix socket           */
    int            sent_ssl_reply; /* each answered at most once           */
    int            sent_gss_reply;
    int            skip_to_sync;   /* extended message seen: ignore all
                                      messages until Sync               */
    uint32_t       proto_version;  /* e.g. 0x00030000                      */
    char           user[MAX_USERNAME];
    char           database[PG_MAX_DBNAME];
    char           application_name[PG_MAX_APPNAME];
    int            conn_id;        /* engine session; -1 until logged in   */
    int32_t        cancel_pid;     /* BackendKeyData                       */
    int32_t        cancel_key;
    int64_t        auth_deadline;  /* pg_now() value; login must end by it */
    PgBuf          out;            /* pending output                       */
} PgConn;

/* Start a new connection in PG_ST_STARTUP.  Allocates nothing yet. */
void    pg_conn_init(PgConn *pc, const PgConfig *cfg, int is_local);

/* Free its output buffer and wipe it, leaving conn_id -1.  Does not close
 * the socket or log the session out.  NULL is allowed. */
void    pg_conn_release(PgConn *pc);

/* Set the read and write timeouts on a PG socket. */
void    pg_conn_set_timeouts(int fd);

/* The socket is readable: read and act on one packet or message.  Returns
 * 0 to keep the connection, -1 to close it.  pc->conn_id is the engine
 * session once the login succeeds; the caller must log it out when the
 * connection ends, whatever this returned. */
int     pg_conn_service(PgConn *pc, int fd, struct EngineState *eng);

/* Close a connection that is still logging in after PG_AUTH_TIMEOUT_SEC:
 * send FATAL 57014 and return -1.  Returns 0 if it is not overdue. */
int     pg_conn_check_timeout(PgConn *pc, int fd);

/* Send ErrorResponse FATAL with a printf-style message.  The caller then
 * closes the connection. */
void    pg_conn_fatal(PgConn *pc, int fd, const char *sqlstate,
                      const char *fmt, ...) __attribute__((format(printf, 4, 5)));

#ifdef __cplusplus
}
#endif

#endif /* MYDB_PG_CONN_H */
