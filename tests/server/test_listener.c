/* mkdtemp, setenv */
#define _DEFAULT_SOURCE

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "listener.h"
#include "tcp_listener.h"

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

static char tmp_dir[] = "/tmp/mydb_listener_XXXXXX";

/* Connect to the Unix listener and accept; true if both ends came up. */
static int unix_accepts(Listener *l)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    memcpy(a.sun_path, l->socket_path, strlen(l->socket_path) + 1);
    int ok = connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0;
    if (ok) {
        int cfd = listener_accept(l);
        ok = cfd >= 0;
        if (cfd >= 0) close(cfd);
    }
    close(fd);
    return ok;
}

static int tcp_accepts(TcpListener *l)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET,
                             .sin_port   = htons(l->port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    int ok = connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0;
    if (ok) {
        int cfd = tcp_listener_accept(l);
        ok = cfd >= 0;
        if (cfd >= 0) close(cfd);
    }
    close(fd);
    return ok;
}

static void test_unix_path(void)
{
    char path[108];
    snprintf(path, sizeof(path), "%s/a.sock", tmp_dir);

    Listener l;
    struct stat st;
    CHECK(listener_init_path(&l, path) == 0, "listen on a given path");
    CHECK(strcmp(l.socket_path, path) == 0, "path is recorded");
    CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0666, "mode 0666");
    CHECK(unix_accepts(&l), "connection accepted");
    listener_close(&l);
    CHECK(l.fd == -1 && access(path, F_OK) != 0, "close removes the file");

    FILE *f = fopen(path, "w");
    if (f) fclose(f);
    CHECK(listener_init_path(&l, path) == 0 && unix_accepts(&l),
          "stale file is replaced");
    listener_close(&l);
}

static void test_unix_failure(void)
{
    char long_path[200];
    memset(long_path, 'x', sizeof(long_path) - 1);
    long_path[0] = '/';
    long_path[sizeof(long_path) - 1] = '\0';

    Listener l;
    CHECK(listener_init_path(&l, long_path) == -1 &&
          l.fd == -1 && l.socket_path[0] == '\0',
          "path too long: nothing left behind");

    char path[108];
    snprintf(path, sizeof(path), "%s/no_such_dir/a.sock", tmp_dir);
    CHECK(listener_init_path(&l, path) == -1 &&
          l.fd == -1 && l.socket_path[0] == '\0',
          "bind failure: nothing left behind");
}

static void test_unix_default(void)
{
    char path[108], want[108];
    setenv("MYDB_SOCKET_DIR", tmp_dir, 1);
    snprintf(want, sizeof(want), "%s/.s.PGSQL.4442", tmp_dir);
    CHECK(listener_socket_path(path, sizeof(path), 4442) == 0 &&
          strcmp(path, want) == 0, "$MYDB_SOCKET_DIR/.s.PGSQL.<port>");

    Listener l;
    CHECK(listener_init(&l, 4442) == 0 && strcmp(l.socket_path, want) == 0 &&
          unix_accepts(&l), "listener_init listens there");

    Listener other;
    CHECK(listener_init(&other, 4442) == -1 && other.fd == -1 &&
          unix_accepts(&l), "a live socket is not taken over");
    listener_close(&l);

    unsetenv("MYDB_SOCKET_DIR");
    setenv("MYDB_HOME", "/srv/home", 1);
    CHECK(listener_socket_path(path, sizeof(path), 5) == 0 &&
          strcmp(path, "/srv/home/.s.PGSQL.5") == 0, "else $MYDB_HOME");
    unsetenv("MYDB_HOME");
    CHECK(listener_socket_path(path, sizeof(path), 4442) == 0 &&
          strcmp(path, "/run/mydb/.s.PGSQL.4442") == 0, "else /run/mydb");
    CHECK(listener_socket_path(path, 10, 4442) == -1, "too long for the buffer");
}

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

static void test_tcp(void)
{
    TcpListener a, b;
    char port[8];
    snprintf(port, sizeof(port), "%u", free_port());
    setenv("MYDB_TCP_BIND_ADDR", "127.0.0.1", 1);
    setenv("MYDB_TCP_PORT", port, 1);
    CHECK(tcp_listener_init(&a) == 0 && strcmp(a.bind_addr, "127.0.0.1") == 0 &&
          a.port == (uint16_t)atoi(port), "follows the environment");
    CHECK(tcp_accepts(&a), "connection accepted");
    CHECK(tcp_listener_init(&b) == -1 && b.fd == -1,
          "busy port fails, fd is -1");

    setenv("MYDB_TCP_PORT", "70000", 1);
    TcpListener c;
    int up = tcp_listener_init(&c) == 0;
    CHECK(c.port == TCP_LISTENER_DEFAULT_PORT, "a bad port falls back to 4442");
    if (up) tcp_listener_close(&c);

    setenv("MYDB_TCP_PORT", port, 1);
    setenv("MYDB_TCP_BIND_ADDR", "not-an-address", 1);
    tcp_listener_close(&a);
    CHECK(tcp_listener_init(&b) == -1 && b.fd == -1,
          "bad address fails, fd is -1");
    unsetenv("MYDB_TCP_BIND_ADDR");
    unsetenv("MYDB_TCP_PORT");
}

int main(void)
{
    printf("test_listener\n");
    if (!mkdtemp(tmp_dir)) { perror("mkdtemp"); return 1; }

    test_unix_path();
    test_unix_failure();
    test_unix_default();
    test_tcp();

    rmdir(tmp_dir);
    printf("%d/%d checks passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
