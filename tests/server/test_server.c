/* The event loop's listeners and routing.  No engine is needed: nothing
 * here gets as far as logging in. */

/* mkdtemp, setenv, kill */
#define _DEFAULT_SOURCE

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "server.h"

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

static char tmp_dir[] = "/tmp/mydb_server_XXXXXX";
static int  fake_engine;        /* only its address is used */

/* A port nothing is listening on right now. */
static uint16_t free_port(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    socklen_t len = sizeof(a);
    uint16_t port = 0;
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0 &&
        getsockname(fd, (struct sockaddr *)&a, &len) == 0)
        port = ntohs(a.sin_port);
    close(fd);
    return port;
}

static int connect_tcp(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int connect_unix(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    memcpy(a.sun_path, path, strlen(path) + 1);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Does fd become readable (data or EOF) within `ms`? */
static int readable(int fd, int ms)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    return poll(&p, 1, ms) == 1;
}

/* A PostgreSQL connection hears nothing until it speaks.  It gets 'N' for
 * an SSLRequest, and is then refused (login is not written yet) with an
 * ErrorResponse before the connection is closed. */
static void check_pg_connection(int fd, const char *what)
{
    char msg[64], reply;
    static const char ssl_request[] = { 0, 0, 0, 8, 0x04, (char)0xD2, 0x16, 0x2F };
    static const char startup[] = {
        0, 0, 0, 16,  0, 3, 0, 0,  'u', 's', 'e', 'r', 0, 'u', 0, 0 };
    /* length 16 = 4 + 4 (version) + 5 ("user") + 2 ("u") + 1 (final 0) */
    char packet[sizeof(startup)];
    memcpy(packet, startup, sizeof(packet));

    snprintf(msg, sizeof(msg), "%s: server does not speak first", what);
    CHECK(fd >= 0 && !readable(fd, 300), msg);

    snprintf(msg, sizeof(msg), "%s: SSLRequest answered with 'N'", what);
    CHECK(write(fd, ssl_request, sizeof(ssl_request)) == sizeof(ssl_request) &&
          readable(fd, 2000) && read(fd, &reply, 1) == 1 && reply == 'N', msg);

    snprintf(msg, sizeof(msg), "%s: StartupMessage gets an ErrorResponse", what);
    CHECK(write(fd, packet, sizeof(packet)) == (ssize_t)sizeof(packet) &&
          readable(fd, 2000) && read(fd, &reply, 1) == 1 && reply == 'E', msg);

    char rest[256];
    ssize_t n;
    while (readable(fd, 2000) && (n = read(fd, rest, sizeof(rest))) > 0) { }
    snprintf(msg, sizeof(msg), "%s: then closed", what);
    CHECK(readable(fd, 2000) && read(fd, rest, 1) == 0, msg);
    close(fd);
}

static void set_port(uint16_t port)
{
    char buf[8];
    snprintf(buf, sizeof(buf), "%u", port);
    setenv("MYDB_TCP_PORT", buf, 1);
}

static void test_routing(void)
{
    uint16_t port = free_port();
    char pg_path[128];
    set_port(port);
    snprintf(pg_path, sizeof(pg_path), "%s/.s.PGSQL.%u", tmp_dir, port);

    Server srv;
    CHECK(server_init(&srv, (struct EngineState *)&fake_engine) == 0,
          "server_init");
    CHECK(srv.tcp_listener.fd >= 0 && srv.tcp_listener.port == port,
          "TCP listener on $MYDB_TCP_PORT");
    CHECK(srv.listener.fd >= 0 &&
          strcmp(srv.listener.socket_path, pg_path) == 0,
          "socket $MYDB_SOCKET_DIR/.s.PGSQL.<port>");

    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        if (!freopen("/dev/null", "w", stdout)) _exit(1);
        server_run(&srv);
        _exit(0);
    }

    check_pg_connection(connect_tcp(port), "TCP");
    check_pg_connection(connect_unix(pg_path), "Unix");

    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);

    server_shutdown(&srv);
    CHECK(access(pg_path, F_OK) != 0, "shutdown removes the socket");
}

static void test_default_port(void)
{
    unsetenv("MYDB_TCP_PORT");
    TcpListener l;
    int up = tcp_listener_init(&l) == 0;
    CHECK(l.port == 4442, "default port 4442, not PostgreSQL's 5432");
    if (up) tcp_listener_close(&l);
}

static void test_port_in_use(void)
{
    /* Someone else already owns the port. */
    uint16_t port = free_port();
    set_port(port);
    TcpListener tcp;
    CHECK(tcp_listener_init(&tcp) == 0, "occupy a port");

    Server srv;
    char pg_path[128];
    snprintf(pg_path, sizeof(pg_path), "%s/.s.PGSQL.%u", tmp_dir, port);
    fprintf(stderr, "(an expected error follows)\n");
    CHECK(server_init(&srv, (struct EngineState *)&fake_engine) == -1,
          "server does not start");
    CHECK(access(pg_path, F_OK) != 0, "and leaves no socket behind");
    tcp_listener_close(&tcp);
}

static void test_socket_in_use(void)
{
    /* Someone else (PostgreSQL, say) is serving on the socket path. */
    uint16_t port = free_port();
    set_port(port);
    char pg_path[128];
    snprintf(pg_path, sizeof(pg_path), "%s/.s.PGSQL.%u", tmp_dir, port);
    Listener sock;
    CHECK(listener_init_path(&sock, pg_path) == 0, "occupy the socket path");

    Server srv;
    fprintf(stderr, "(an expected error follows)\n");
    CHECK(server_init(&srv, (struct EngineState *)&fake_engine) == -1,
          "server does not start");
    int fd = connect_unix(pg_path);
    CHECK(fd >= 0, "the other server's socket is left alone");
    if (fd >= 0) close(fd);

    /* ... and the port was given back. */
    TcpListener tcp;
    CHECK(tcp_listener_init(&tcp) == 0, "the TCP port is released");
    tcp_listener_close(&tcp);
    listener_close(&sock);
}

int main(void)
{
    printf("test_server\n");
    if (!mkdtemp(tmp_dir)) { perror("mkdtemp"); return 1; }

    setenv("MYDB_SOCKET_DIR", tmp_dir, 1);
    setenv("MYDB_TCP_BIND_ADDR", "127.0.0.1", 1);
    /* No engine here, so every login must be refused. */
    setenv("MYDB_PG_AUTH_LOCAL", "reject", 1);
    setenv("MYDB_PG_AUTH_HOST", "reject", 1);

    test_routing();
    test_default_port();
    test_port_in_use();
    test_socket_in_use();

    rmdir(tmp_dir);
    printf("%d/%d checks passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
