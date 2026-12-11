#include "server.h"
#include "protocol.h"
#include "auth.h"
#include "dispatch.h"
#include "engine.h"      /* engine_logout */
#include "pg_config.h"
#include "pg_conn.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>

/* The poll() loop is single-threaded, so a file-static pointer is enough for
 * the signal handler to ask the loop to stop. */
static Server *g_server = NULL;

#define NLISTENERS  4

static void signal_handler(int sig)
{
    (void)sig;
    if (g_server) g_server->running = 0;
}

/* Is a server accepting on this Unix socket path right now? */
static int unix_socket_in_use(const char *path)
{
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) return 0;
    memcpy(addr.sun_path, path, strlen(path) + 1);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    int in_use = connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0;
    close(fd);
    return in_use;
}

/* Open the PostgreSQL listeners.  Neither is required: a failure is logged
 * and leaves that listener's fd at -1. */
static void open_pg_listeners(Server *srv)
{
    const PgConfig *cfg = &srv->pg_cfg;

    if (tcp_listener_init_ex(&srv->pg_tcp_listener,
                             srv->tcp_listener.bind_addr, cfg->port) != 0)
        fprintf(stderr, "mydb-server: pgwire: cannot listen on TCP %s:%u\n",
                srv->tcp_listener.bind_addr, cfg->port);
    else if (cfg->auth_host == PG_AUTH_PASSWORD &&
             strncmp(srv->tcp_listener.bind_addr, "127.", 4) != 0)
        /* No TLS: the password crosses the network readable. */
        fprintf(stderr, "mydb-server: pgwire: WARNING: cleartext passwords "
                        "accepted on TCP %s; bind to 127.0.0.1 or set "
                        "MYDB_PG_AUTH_HOST=reject\n",
                srv->tcp_listener.bind_addr);

    /* The socket sits beside mydb.sock; psql expects exactly this name. */
    const char *mydb = srv->listener.socket_path;
    const char *slash = strrchr(mydb, '/');
    char path[sizeof(srv->listener.socket_path) + 32];
    snprintf(path, sizeof(path), "%.*s/.s.PGSQL.%u",
             slash ? (int)(slash - mydb) : 1, slash ? mydb : ".", cfg->port);

    /* listener_init_path removes an existing file, which in a shared
     * directory could be a running PostgreSQL's socket. */
    if (unix_socket_in_use(path))
        fprintf(stderr, "mydb-server: pgwire: %s is in use\n", path);
    else if (listener_init_path(&srv->pg_listener, path) != 0)
        fprintf(stderr, "mydb-server: pgwire: cannot listen on %s\n", path);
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
    srv->listener.fd        = -1;
    srv->tcp_listener.fd    = -1;
    srv->pg_listener.fd     = -1;
    srv->pg_tcp_listener.fd = -1;
    if (listener_init(&srv->listener) != 0) return -1;
    if (tcp_listener_init(&srv->tcp_listener) != 0) {
        listener_close(&srv->listener);
        return -1;
    }
    open_pg_listeners(srv);
    return 0;
}

/* Detach a session from the engine and free its slot. */
static void drop_session(Server *srv, Session *s)
{
    if (s->conn_id >= 0) {
        engine_logout(srv->eng, s->conn_id);
        s->conn_id = -1;
    }
    pg_conn_free(s->pg);
    s->pg = NULL;
    session_destroy(&srv->sessions, s);
}

/* Take a freshly accepted fd into a session of the given protocol. */
static void accept_client(Server *srv, int cfd, SessionProto proto,
                          int is_local)
{
    if (cfd < 0) return;
    Session *s = session_create(&srv->sessions, cfd);
    if (!s) {
        close(cfd);             /* session table full */
        return;
    }
    s->proto = proto;
    if (proto == PROTO_PG) {
        /* The PostgreSQL client speaks first: send nothing. */
        pg_conn_set_timeouts(cfd);
        s->pg = pg_conn_create(&srv->pg_cfg, is_local);
        if (!s->pg) drop_session(srv, s);
    } else if (auth_send_handshake(s) != 0) {
        drop_session(srv, s);
    }
}

/* Read and act on one ready session.  Drops the session on any failure. */
static void service_session(Server *srv, Session *s)
{
    PacketHeader hdr;
    uint8_t payload[PROTO_MAX_PAYLOAD];

    if (s->proto == PROTO_PG) {
        int rc = pg_conn_service(s->pg, s->client_fd, srv->eng);
        /* The engine session, if the login got that far; drop_session logs
         * it out, so this must be copied whether or not rc is 0. */
        s->conn_id = s->pg->conn_id;
        if (rc != 0) drop_session(srv, s);
        return;
    }

    if (session_recv(s, &hdr, payload, sizeof(payload)) != 0) {
        /* Dead socket, EOF, or bad sequence number → client gone / hostile. */
        drop_session(srv, s);
        return;
    }

    int rc = 0;
    switch (hdr.type) {
        case PKT_AUTH_INIT:
            rc = auth_handle_init(s, srv->eng, payload, hdr.length);
            break;
        case PKT_AUTH_RESPONSE:
            rc = auth_handle_response(s, srv->eng, payload, hdr.length);
            break;
        case PKT_QUERY:
            rc = dispatch_query(s, srv->eng, payload, hdr.length);
            break;
        case PKT_QUIT:
            rc = -1;                 /* graceful close */
            break;
        default:
            rc = -1;                 /* unexpected packet type */
            break;
    }
    if (rc != 0) drop_session(srv, s);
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
    if (srv->pg_listener.fd >= 0)
        printf("mydb-server: pgwire listening on %s\n",
               srv->pg_listener.socket_path);
    if (srv->pg_tcp_listener.fd >= 0)
        printf("mydb-server: pgwire listening on TCP %s:%u\n",
               srv->pg_tcp_listener.bind_addr, srv->pg_tcp_listener.port);
    fflush(stdout);

    while (srv->running) {
        struct pollfd fds[NLISTENERS + MAX_SESSIONS];
        Session      *owner[NLISTENERS + MAX_SESSIONS];
        nfds_t        nfds = 0;

        /* The first NLISTENERS entries, in this order.  poll() skips an
         * entry whose fd is -1 (a PostgreSQL listener that is off). */
        const int listen_fds[NLISTENERS] = {
            srv->listener.fd, srv->tcp_listener.fd,
            srv->pg_listener.fd, srv->pg_tcp_listener.fd
        };
        for (int i = 0; i < NLISTENERS; i++) {
            fds[nfds].fd      = listen_fds[i];
            fds[nfds].events  = POLLIN;
            fds[nfds].revents = 0;
            owner[nfds]       = NULL;
            nfds++;
        }

        /* One entry per active session not currently executing. */
        for (int i = 0; i < MAX_SESSIONS; i++) {
            Session *s = &srv->sessions.slots[i];
            if (s->active && s->state != SESSION_BUSY && s->client_fd >= 0) {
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

        /* Close PostgreSQL clients that have taken too long to log in.
         * poll() times out every 5 s, so this runs at least that often. */
        for (int i = 0; i < MAX_SESSIONS; i++) {
            Session *s = &srv->sessions.slots[i];
            if (s->active && s->proto == PROTO_PG && s->pg &&
                pg_conn_check_timeout(s->pg, s->client_fd) != 0)
                drop_session(srv, s);
        }

        if (n == 0) continue;               /* timeout — re-check running */

        /* New connections. */
        if (fds[0].revents & POLLIN)
            accept_client(srv, listener_accept(&srv->listener), PROTO_MYDB, 1);
        if (fds[1].revents & POLLIN)
            accept_client(srv, tcp_listener_accept(&srv->tcp_listener),
                          PROTO_MYDB, 0);
        if (fds[2].revents & POLLIN)
            accept_client(srv, listener_accept(&srv->pg_listener), PROTO_PG, 1);
        if (fds[3].revents & POLLIN)
            accept_client(srv, tcp_listener_accept(&srv->pg_tcp_listener),
                          PROTO_PG, 0);

        /* Existing sessions with data (or hangup) waiting. */
        for (nfds_t k = NLISTENERS; k < nfds; k++) {
            if (!owner[k]) continue;
            if (fds[k].revents & (POLLIN | POLLHUP | POLLERR))
                service_session(srv, owner[k]);
        }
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
    listener_close(&srv->pg_listener);
    tcp_listener_close(&srv->pg_tcp_listener);
    g_server = NULL;
}
