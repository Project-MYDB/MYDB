#ifndef MYDB_SESSION_H
#define MYDB_SESSION_H

#include <stdbool.h>

#include "pg_conn.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * session.h — one client's network connection (server Layer 3).
 *
 * In MyDB's terms a Session is the network side of a client (its socket)
 * and a Connection is its database side (user, partition, schema,
 * transaction), which the engine owns.  The protocol state, including the
 * engine conn_id once the client has logged in, lives in `pg`.
 *
 * Slots are a fixed array; only each PgConn's output buffer is allocated.
 * MAX_SESSIONS may exceed the engine's MAX_CONNECTIONS; the extra logins
 * fail with "too many clients".
 */

/* More than the engine's MAX_CONNECTIONS (32), so that a client who finds
 * the engine full is told so after logging in (PostgreSQL: 53300) rather
 * than being dropped without a word because no session slot was free.  The
 * surplus also holds connections that have not logged in yet. */
#define MAX_SESSIONS  64

typedef struct {
    bool   active;      /* false = slot is free              */
    int    client_fd;   /* socket to this client; -1 if free */
    PgConn pg;          /* protocol state and engine conn_id */
} Session;

typedef struct {
    Session slots[MAX_SESSIONS];
    int     count;                       /* number of active sessions */
} SessionManager;

/* Mark every slot free. */
void     session_mgr_init(SessionManager *m);

/* Claim a free slot for `client_fd` and start its protocol state.  Returns
 * the Session*, or NULL if the table is full. */
Session *session_create(SessionManager *m, int client_fd,
                        const PgConfig *cfg, int is_local);

/* Close the socket, release the protocol state and free the slot.  Does
 * NOT touch the engine: the caller logs s->pg.conn_id out first if it is
 * >= 0. */
void     session_destroy(SessionManager *m, Session *s);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_SESSION_H */
