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

static uint16_t free_port(void)
{
    TcpListener l;
    if (tcp_listener_init_ex(&l, "127.0.0.1", 0) != 0) return 0;
    tcp_listener_close(&l);
    return l.port;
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

static void test_routing(void)
{
    uint16_t mydb_port = free_port(), pg_port = free_port();
    char port[8], pg_path[128];
    snprintf(port, sizeof(port), "%u", mydb_port);
    setenv("MYDB_TCP_PORT", port, 1);
    snprintf(port, sizeof(port), "%u", pg_port);
    setenv("MYDB_PG_PORT", port, 1);
    snprintf(pg_path, sizeof(pg_path), "%s/.s.PGSQL.%u", tmp_dir, pg_port);

    Server srv;
    CHECK(server_init(&srv, (struct EngineState *)&fake_engine) == 0,
          "server_init");
    CHECK(srv.pg_tcp_listener.fd >= 0 && srv.pg_tcp_listener.port == pg_port,
          "pgwire TCP listener on $MYDB_PG_PORT");
    CHECK(srv.pg_listener.fd >= 0 &&
          strcmp(srv.pg_listener.socket_path, pg_path) == 0,
          "pgwire socket .s.PGSQL.<port> beside mydb.sock");

    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        if (!freopen("/dev/null", "w", stdout)) _exit(1);
        server_run(&srv);
        _exit(0);
    }

    check_pg_connection(connect_tcp(pg_port), "pg TCP");
    check_pg_connection(connect_unix(pg_path), "pg Unix");

    int fd = connect_tcp(mydb_port);
    CHECK(fd >= 0 && readable(fd, 2000), "MyDB TCP still gets the handshake");
    close(fd);

    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);

    server_shutdown(&srv);
    CHECK(access(pg_path, F_OK) != 0, "shutdown removes the pgwire socket");
}

static void test_pg_unavailable(void)
{
    /* Someone else already owns both the port and the socket path. */
    TcpListener tcp;
    Listener    sock;
    char port[8], pg_path[128];
    setenv("MYDB_TCP_PORT", "", 1);
    CHECK(tcp_listener_init_ex(&tcp, "127.0.0.1", 0) == 0, "occupy a port");
    snprintf(pg_path, sizeof(pg_path), "%s/.s.PGSQL.%u", tmp_dir, tcp.port);
    CHECK(listener_init_path(&sock, pg_path) == 0, "occupy the socket path");

    snprintf(port, sizeof(port), "%u", tcp.port);
    setenv("MYDB_PG_PORT", port, 1);
    snprintf(port, sizeof(port), "%u", free_port());
    setenv("MYDB_TCP_PORT", port, 1);

    Server srv;
    CHECK(server_init(&srv, (struct EngineState *)&fake_engine) == 0,
          "server starts without pgwire");
    CHECK(srv.pg_listener.fd == -1 && srv.pg_tcp_listener.fd == -1,
          "both pgwire listeners are off");
    server_shutdown(&srv);

    int fd = connect_unix(pg_path);
    CHECK(fd >= 0, "the other server's socket is left alone");
    if (fd >= 0) close(fd);

    listener_close(&sock);
    tcp_listener_close(&tcp);
}

int main(void)
{
    printf("test_server\n");
    if (!mkdtemp(tmp_dir)) { perror("mkdtemp"); return 1; }

    char path[128];
    snprintf(path, sizeof(path), "%s/mydb.sock", tmp_dir);
    setenv("MYDB_SOCKET", path, 1);
    setenv("MYDB_TCP_BIND_ADDR", "127.0.0.1", 1);
    /* No engine here, so every PostgreSQL login must be refused. */
    setenv("MYDB_PG_AUTH_LOCAL", "reject", 1);
    setenv("MYDB_PG_AUTH_HOST", "reject", 1);

    test_routing();
    test_pg_unavailable();

    rmdir(tmp_dir);
    printf("%d/%d checks passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
