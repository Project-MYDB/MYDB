#include "server.h"
#include "engine.h"      /* engine_logout */
#include "pg_config.h"
#include "pg_conn.h"

#include <poll.h>
#include <signal.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>

/* The poll() loop is single-threaded, so a file-static pointer is enough for
 * the signal handler to ask the loop to stop. */
static Server *g_server = NULL;

#define NLISTENERS  2

static void signal_handler(int sig)
{
    (void)sig;
    if (g_server) g_server->running = 0;
}

int server_init(Server *srv, struct EngineState *eng)
{
    if (!srv || !eng) return -1;
    memset(srv, 0, sizeof(*srv));
    srv->eng     = eng;
    srv->running = 0;
    session_mgr_init(&srv->sessions);
    pg_config_load(&srv->pg_cfg);
    /* 0 is a real fd: closing an unopened listener must not close stdin. */
    srv->listener.fd     = -1;
    srv->tcp_listener.fd = -1;

    if (tcp_listener_init(&srv->tcp_listener) != 0) {
        fprintf(stderr, "mydb-server: cannot listen on TCP %s:%u\n",
                srv->tcp_listener.bind_addr, srv->tcp_listener.port);
        return -1;
    }
    /* The socket is named after the TCP port, as PostgreSQL's is. */
    if (listener_init(&srv->listener, srv->tcp_listener.port) != 0) {
        char path[sizeof(srv->listener.socket_path)];
        if (listener_socket_path(path, sizeof(path),
                                 srv->tcp_listener.port) != 0)
            snprintf(path, sizeof(path), "(path too long)");
        fprintf(stderr, "mydb-server: cannot listen on %s "
                        "(in use, or the directory is missing)\n", path);
        tcp_listener_close(&srv->tcp_listener);
        return -1;
    }

    if (srv->pg_cfg.auth_host == PG_AUTH_PASSWORD &&
        strncmp(srv->tcp_listener.bind_addr, "127.", 4) != 0)
        /* No TLS: the password crosses the network readable. */
        fprintf(stderr, "mydb-server: WARNING: cleartext passwords "
                        "accepted on TCP %s; bind to 127.0.0.1 or set "
                        "MYDB_PG_AUTH_HOST=reject\n",
                srv->tcp_listener.bind_addr);
    return 0;
}

/* Detach a session from the engine and free its slot. */
static void drop_session(Server *srv, Session *s)
{
    if (s->pg.conn_id >= 0) {
        engine_logout(srv->eng, s->pg.conn_id);
        s->pg.conn_id = -1;
    }
    session_destroy(&srv->sessions, s);
}

/* Take a freshly accepted fd into a session. */
static void accept_client(Server *srv, int cfd, int is_local)
{
    if (cfd < 0) return;
    Session *s = session_create(&srv->sessions, cfd, &srv->pg_cfg, is_local);
    if (!s) {
        close(cfd);             /* session table full */
        return;
    }
    /* The PostgreSQL client speaks first: send nothing. */
    pg_conn_set_timeouts(cfd);
}

/* Read and act on one ready session.  Drops the session on any failure. */
static void service_session(Server *srv, Session *s)
{
    /* On failure s->pg.conn_id is still the engine session, if the login
     * got that far, and drop_session logs it out. */
    if (pg_conn_service(&s->pg, s->client_fd, srv->eng) != 0)
        drop_session(srv, s);
}

int server_run(Server *srv)
{
    if (!srv) return -1;

    g_server = srv;
    signal(SIGINT,  signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);        /* a dead client must not kill us */

    srv->running = 1;
    printf("mydb-server: listening on %s\n", srv->listener.socket_path);
    printf("mydb-server: listening on TCP %s:%u\n",
           srv->tcp_listener.bind_addr, srv->tcp_listener.port);
    fflush(stdout);

    while (srv->running) {
        struct pollfd fds[NLISTENERS + MAX_SESSIONS];
        Session      *owner[NLISTENERS + MAX_SESSIONS];
        nfds_t        nfds = 0;

        /* The first NLISTENERS entries, in this order. */
        const int listen_fds[NLISTENERS] = {
            srv->listener.fd, srv->tcp_listener.fd
        };
        for (int i = 0; i < NLISTENERS; i++) {
            fds[nfds].fd      = listen_fds[i];
            fds[nfds].events  = POLLIN;
            fds[nfds].revents = 0;
            owner[nfds]       = NULL;
            nfds++;
        }

        /* One entry per active session. */
        for (int i = 0; i < MAX_SESSIONS; i++) {
            Session *s = &srv->sessions.slots[i];
            if (s->active && s->client_fd >= 0) {
                fds[nfds].fd      = s->client_fd;
                fds[nfds].events  = POLLIN;
                fds[nfds].revents = 0;
                owner[nfds]       = s;
                nfds++;
            }
        }

        int n = poll(fds, nfds, 5000);
        if (n < 0) {
            if (errno == EINTR) continue;   /* interrupted by a signal */
            break;
        }

        /* Close clients that have taken too long to log in.  poll() times
         * out every 5 s, so this runs at least that often. */
        for (int i = 0; i < MAX_SESSIONS; i++) {
            Session *s = &srv->sessions.slots[i];
            if (s->active && pg_conn_check_timeout(&s->pg, s->client_fd) != 0)
                drop_session(srv, s);
        }

        if (n == 0) continue;               /* timeout — re-check running */

        /* Existing sessions with data (or hangup) waiting.  A session the
         * timeout check just dropped is no longer active.  This comes
         * before accepting, so a freed slot is not reused by a new client
         * while its old fds[] entry is still being read. */
        for (nfds_t k = NLISTENERS; k < nfds; k++) {
            Session *s = owner[k];
            if (!s || !s->active) continue;
            if (fds[k].revents & (POLLIN | POLLHUP | POLLERR))
                service_session(srv, s);
        }

        /* New connections. */
        if (fds[0].revents & POLLIN)
            accept_client(srv, listener_accept(&srv->listener), 1);
        if (fds[1].revents & POLLIN)
            accept_client(srv, tcp_listener_accept(&srv->tcp_listener), 0);
    }

    printf("mydb-server: shutting down\n");
    fflush(stdout);
    return 0;
}

void server_shutdown(Server *srv)
{
    if (!srv) return;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        Session *s = &srv->sessions.slots[i];
        if (s->active) drop_session(srv, s);
    }
    listener_close(&srv->listener);
    tcp_listener_close(&srv->tcp_listener);
    g_server = NULL;
}
