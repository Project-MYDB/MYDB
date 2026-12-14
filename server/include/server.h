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
 * Single-threaded: one loop watches the two listener fds (Unix socket and
 * TCP, both required) and every active session fd.  Clients speak the
 * PostgreSQL wire protocol on both.  Exactly one statement executes at a
 * time, so the engine needs no locking yet — concurrency is a later layer.
 */

struct EngineState;

typedef struct {
    Listener            listener;      /* <dir>/.s.PGSQL.<port>            */
    TcpListener         tcp_listener;  /* $MYDB_TCP_BIND_ADDR:$MYDB_TCP_PORT */
    PgConfig            pg_cfg;        /* $MYDB_PG_AUTH_*; outlives sessions */
    SessionManager      sessions;
    struct EngineState *eng;           /* borrowed; owned by the caller     */
    volatile sig_atomic_t running;
} Server;

/* Open both listeners and the session table.  `eng` must already be
 * opened (engine_init).  Returns 0 on success, -1 on error (reported on
 * stderr), with nothing left open. */
int  server_init(Server *srv, struct EngineState *eng);

/* Install signal handlers and run the event loop until SIGINT/SIGTERM.
 * Returns 0 on clean shutdown. */
int  server_run(Server *srv);

/* Close the listeners and destroy every session (engine_logout each first).
 * Does NOT close the engine — the caller owns that. */
void server_shutdown(Server *srv);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_SERVER_H */
