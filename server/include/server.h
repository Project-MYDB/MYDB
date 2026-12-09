#ifndef MYDB_SERVER_H
#define MYDB_SERVER_H

#include <signal.h>

#include "listener.h"
#include "tcp_listener.h"
#include "session.h"
#include "pg_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * server.h — the poll() event loop (server Layer 6).
 *
 * Single-threaded: one loop watches the listener fds and every active
 * session fd.  The MyDB listeners (Unix + TCP) are required; the two
 * PostgreSQL listeners are optional, and the server runs without whichever
 * of them cannot be opened.  Exactly one statement executes
 * at a time (a session is marked SESSION_BUSY only for the synchronous
 * duration of dispatch), so the engine needs no locking yet — concurrency
 * is a later layer.
 */

struct EngineState;

typedef struct {
    Listener            listener;
    TcpListener         tcp_listener;
    PgConfig            pg_cfg;           /* $MYDB_PG_*; outlives sessions */
    Listener            pg_listener;      /* .s.PGSQL.<port>; fd -1 if off */
    TcpListener         pg_tcp_listener;  /* $MYDB_PG_PORT;   fd -1 if off */
    SessionManager      sessions;
    struct EngineState *eng;       /* borrowed; owned by the caller */
    volatile sig_atomic_t running;
} Server;

/* Initialise the listener + session table.  `eng` must already be opened
 * (engine_init).  Returns 0 on success, -1 on error. */
int  server_init(Server *srv, struct EngineState *eng);

/* Install signal handlers and run the event loop until SIGINT/SIGTERM.
 * Returns 0 on clean shutdown. */
int  server_run(Server *srv);

/* Close the listener and destroy every session (engine_logout each first).
 * Does NOT close the engine — the caller owns that. */
void server_shutdown(Server *srv);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_SERVER_H */
