#ifndef MYDB_LISTENER_H
#define MYDB_LISTENER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * listener.h — Unix domain socket listener (server Layer 1).
 *
 * Creates the socket, binds it, and accepts client connections.  The
 * socket is named as PostgreSQL names its own, <dir>/.s.PGSQL.<port>, so
 * that `psql -h <dir> -p <port>` finds it.  The listener fd lives for the
 * whole server lifetime; each accept() yields a fresh per-client fd.
 */

#define LISTENER_BACKLOG  8

typedef struct {
    int  fd;                 /* listening socket fd, -1 when closed */
    char socket_path[256];   /* bound path, for unlink on close     */
} Listener;

/* The socket path for `port`: <dir>/.s.PGSQL.<port>, where <dir> is
 * $MYDB_SOCKET_DIR, else $MYDB_HOME, else /run/mydb.  Returns 0, or -1 if
 * it does not fit in `cap`. */
int  listener_socket_path(char *buf, size_t cap, uint16_t port);

/* Create + bind + listen on listener_socket_path(port).  Returns 0 on
 * success, -1 on error. */
int  listener_init(Listener *l, uint16_t port);

/* The same, on an explicit socket path.  A stale socket file is removed
 * first, but one a running server is accepting on is not: that fails.  On
 * failure returns -1 with l->fd == -1 and l->socket_path empty, so a later
 * listener_close does not unlink a file this listener never created. */
int  listener_init_path(Listener *l, const char *path);

/* Block until a client connects; returns the new client fd, or -1. */
int  listener_accept(Listener *l);

/* Close the listening fd and unlink the socket file. */
void listener_close(Listener *l);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_LISTENER_H */
