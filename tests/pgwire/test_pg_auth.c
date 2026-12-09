/* Logging in over pgwire against a real engine: pg_conn_service driven over
 * a socketpair. */
#define _DEFAULT_SOURCE

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "engine.h"
#include "pg_conn.h"
#include "pg_io.h"
#include "pg_protocol.h"

#define ROOT  "/tmp/mydb_test_pg_auth"
#define USER  "root"
#define PASS  "s3cret"

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

/* What a successful login sends: R, the 14 ParameterStatus, K, Z. */
#define LOGIN_OK  "RSSSSSSSSSSSSSSKZ"

static EngineState eng;
static int sv[2];
static PgConn *pc;

static const PgConfig CFG_PASSWORD = { 0, PG_AUTH_PASSWORD, PG_AUTH_PASSWORD };
static const PgConfig CFG_SCRAM    = { 0, PG_AUTH_SCRAM,    PG_AUTH_SCRAM };
static const PgConfig CFG_REJECT   = { 0, PG_AUTH_REJECT,   PG_AUTH_REJECT };

/* ---- building what the client sends ---- */

static void be32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i));
}

static void send_raw(const void *b, size_t n)
{
    if (write(sv[1], b, n) != (ssize_t)n) perror("write");
}

/* A typed message: type, length (counting itself), body. */
static void send_msg(char type, const void *body, size_t n)
{
    uint8_t h[5] = { (uint8_t)type };
    be32(h + 1, (uint32_t)(n + 4));
    send_raw(h, sizeof(h));
    if (n) send_raw(body, n);
}

static void send_startup(const char *user, const char *db, const char *app)
{
    uint8_t b[512];
    size_t n = 4;
    be32(b + 4, PG_PROTOCOL(3, 0));
    n = 8;
    #define KV(k, v) do { n += (size_t)sprintf((char *)b + n, "%s%c%s%c", k, 0, v, 0); } while (0)
    if (user) KV("user", user);
    if (db)   KV("database", db);
    if (app)  KV("application_name", app);
    b[n++] = 0;
    be32(b, (uint32_t)n);
    send_raw(b, n);
}

/* ---- reading what the server sent ---- */

static uint8_t out[4096];
static size_t  out_n;

static void collect(void)
{
    ssize_t n = recv(sv[1], out, sizeof(out), MSG_DONTWAIT);
    out_n = n > 0 ? (size_t)n : 0;
}

typedef struct { uint8_t type; const uint8_t *body; uint32_t len; } Msg;

/* The i-th message in `out`; false if there is none. */
static int msg_at(int i, Msg *m)
{
    size_t p = 0;
    for (int k = 0; ; k++) {
        if (p + 5 > out_n) return 0;
        uint32_t len = ((uint32_t)out[p + 1] << 24) | ((uint32_t)out[p + 2] << 16) |
                       ((uint32_t)out[p + 3] << 8)  |  (uint32_t)out[p + 4];
        if (p + 1 + len > out_n) return 0;
        if (k == i) {
            m->type = out[p];
            m->body = out + p + 5;
            m->len  = len - 4;
            return 1;
        }
        p += 1 + len;
    }
}

static int msg_count(void)
{
    Msg m;
    int n = 0;
    while (msg_at(n, &m)) n++;
    return n;
}

static int types_are(const char *want)
{
    Msg m;
    size_t n = strlen(want);
    if ((size_t)msg_count() != n) return 0;
    for (size_t i = 0; i < n; i++)
        if (!msg_at((int)i, &m) || m.type != (uint8_t)want[i]) return 0;
    return 1;
}

/* Value of the ParameterStatus `name`, or NULL. */
static const char *param_value(const char *name)
{
    Msg m;
    for (int i = 0; msg_at(i, &m); i++)
        if (m.type == 'S' && strcmp((const char *)m.body, name) == 0)
            return (const char *)m.body + strlen(name) + 1;
    return NULL;
}

/* The last message is `FATAL <state> ... <text> ...`. */
static int last_is_fatal(const char *state, const char *text)
{
    Msg m;
    int n = msg_count();
    if (n == 0 || !msg_at(n - 1, &m) || m.type != 'E') return 0;
    char c[8];
    snprintf(c, sizeof(c), "C%s", state);
    /* the fields hold NULs, so search with memmem, not strstr */
    return memmem(m.body, m.len, "SFATAL", 6) && memmem(m.body, m.len, c, 6) &&
           (!text || memmem(m.body, m.len, text, strlen(text)));
}

static int last_is_error(const char *state)
{
    Msg m;
    int n = msg_count();
    if (n == 0 || !msg_at(n - 1, &m) || m.type != 'E') return 0;
    char c[8];
    snprintf(c, sizeof(c), "C%s", state);
    return memmem(m.body, m.len, "SERROR", 6) && memmem(m.body, m.len, c, 6);
}

/* ---- one connection ---- */

static void open_conn(const PgConfig *cfg, int is_local)
{
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pc = pg_conn_create(cfg, is_local);
}

static void close_conn(void)
{
    if (pc && pc->conn_id >= 0) engine_logout(&eng, pc->conn_id);
    pg_conn_free(pc);
    pc = NULL;
    close(sv[0]);
    close(sv[1]);
}

static int service(void)
{
    int rc = pg_conn_service(pc, sv[0], &eng);
    collect();
    return rc;
}

/* Startup, then (password method) the password. */
static int login(const PgConfig *cfg, int is_local, const char *user,
                 const char *db, const char *password)
{
    open_conn(cfg, is_local);
    send_startup(user, db, "tester");
    int rc = service();
    if (rc == 0 && pc->state == PG_ST_AUTH_PASSWORD && password) {
        send_msg('p', password, strlen(password) + 1);
        rc = service();
    }
    return rc;
}

static void set_root_active(int on)
{
    UserSlot u;
    users_find_by_name(&eng.system_schema.users, USER, &u);
    u.is_active = (uint8_t)on;
    users_update(&eng.system_schema.users, &u);
}

/* ---- tests ---- */

static void test_login(void)
{
    printf("\n[password login]\n");
    CHECK(login(&CFG_PASSWORD, 1, USER, NULL, PASS) == 0, "login succeeds");
    CHECK(types_are(LOGIN_OK), "R, 14 ParameterStatus, K, Z");
    Msg m;
    CHECK(msg_at(0, &m) && m.len == 4 && m.body[3] == 0, "AuthenticationOk");
    CHECK(msg_at(16, &m) && m.len == 1 && m.body[0] == 'I', "ReadyForQuery 'I'");
    CHECK(pc->state == PG_ST_READY && pc->conn_id >= 0 &&
          eng.conn_pool.n_active == 1, "session open, state READY");

    CHECK(strcmp(param_value("server_version") ?: "", "17.0 (MyDB 1.0)") == 0,
          "server_version");
    CHECK(strcmp(param_value("DateStyle") ?: "", "ISO, MDY") == 0, "DateStyle ISO");
    CHECK(strcmp(param_value("client_encoding") ?: "", "UTF8") == 0 &&
          strcmp(param_value("standard_conforming_strings") ?: "", "on") == 0 &&
          strcmp(param_value("integer_datetimes") ?: "", "on") == 0,
          "client_encoding, standard_conforming_strings, integer_datetimes");
    CHECK(strcmp(param_value("is_superuser") ?: "", "on") == 0, "root is superuser");
    CHECK(strcmp(param_value("session_authorization") ?: "", USER) == 0 &&
          strcmp(param_value("application_name") ?: "", "tester") == 0,
          "session_authorization and application_name");

    CHECK(msg_at(15, &m) && m.type == 'K' && m.len == 8 &&
          pc->cancel_pid == pc->conn_id + 1, "BackendKeyData");

    /* Logged in: Query, Sync and Terminate. */
    send_msg('Q', "SELECT 1;", 10);
    CHECK(service() == 0 && types_are("EZ") && last_is_error("0A000") == 0,
          "Query: ErrorResponse then ReadyForQuery");
    send_msg('S', NULL, 0);
    CHECK(service() == 0 && types_are("Z"), "Sync: ReadyForQuery");
    send_msg('H', NULL, 0);
    CHECK(service() == -1 && last_is_fatal("0A000", "not supported yet"),
          "an unsupported message ends the connection");
    close_conn();

    login(&CFG_PASSWORD, 1, USER, NULL, PASS);
    send_msg('X', NULL, 0);
    CHECK(service() == -1 && out_n == 0, "Terminate: closed quietly");
    close_conn();

}

static void test_password(void)
{
    printf("\n[password]\n");
    open_conn(&CFG_PASSWORD, 0);
    send_startup(USER, NULL, "tester");
    CHECK(service() == 0 && pc->state == PG_ST_AUTH_PASSWORD, "asks for a password");
    static const uint8_t r3[] = { 'R', 0, 0, 0, 8, 0, 0, 0, 3 };
    CHECK(out_n == sizeof(r3) && memcmp(out, r3, sizeof(r3)) == 0,
          "AuthenticationCleartextPassword bytes");
    send_msg('p', PASS, sizeof(PASS));
    CHECK(service() == 0 && types_are(LOGIN_OK) && pc->conn_id >= 0,
          "right password: logged in");
    close_conn();

    CHECK(login(&CFG_PASSWORD, 0, USER, NULL, "wrong") == -1 &&
          last_is_fatal("28P01", "password authentication failed for user \"root\"") &&
          pc->conn_id == -1 && eng.conn_pool.n_active == 0,
          "wrong password: 28P01, no session");
    close_conn();
    CHECK(login(&CFG_PASSWORD, 0, "nobody", NULL, "wrong") == -1 &&
          last_is_fatal("28P01", "password authentication failed for user \"nobody\""),
          "unknown user: the same 28P01");
    close_conn();
    CHECK(login(&CFG_PASSWORD, 0, USER, NULL, "") == -1 &&
          last_is_fatal("28P01", NULL), "empty password");
    close_conn();
    set_root_active(0);
    CHECK(login(&CFG_PASSWORD, 0, USER, NULL, PASS) == -1 &&
          last_is_fatal("28P01", NULL), "inactive user, right password");
    close_conn();
    set_root_active(1);

    open_conn(&CFG_PASSWORD, 0);
    send_startup(USER, NULL, NULL);
    service();
    send_msg('X', NULL, 0);
    CHECK(service() == -1 && out_n == 0, "Terminate during login: closed quietly");
    close_conn();

    open_conn(&CFG_PASSWORD, 0);
    send_startup(USER, NULL, NULL);
    service();
    send_msg('Q', "SELECT 1;", 10);
    CHECK(service() == -1 && last_is_fatal("08P01", "got message type 81"),
          "a Query instead of a password");
    close_conn();

    open_conn(&CFG_PASSWORD, 0);
    send_startup(USER, NULL, NULL);
    service();
    send_msg('p', "nonul", 5);
    CHECK(service() == -1 && last_is_fatal("08P01", "invalid password packet size"),
          "password without its terminator");
    close_conn();

    open_conn(&CFG_PASSWORD, 0);
    send_startup(USER, NULL, NULL);
    service();
    send_msg('p', "a\0b\0", 4);
    CHECK(service() == -1 && last_is_fatal("08P01", "invalid password packet size"),
          "password with a NUL inside");
    close_conn();

    open_conn(&CFG_PASSWORD, 0);
    send_startup(USER, NULL, NULL);
    service();
    uint8_t big[5] = { 'p' };
    be32(big + 1, 10001);
    send_raw(big, sizeof(big));
    CHECK(service() == -1 && last_is_fatal("08P01", "invalid password packet size"),
          "password message over 10000 bytes");
    close_conn();
    set_root_active(1);

    CHECK(login(&CFG_REJECT, 1, USER, NULL, NULL) == -1 &&
          last_is_fatal("28000", "rejects connection"), "method reject");
    close_conn();
    CHECK(login(&CFG_SCRAM, 1, USER, NULL, NULL) == -1 &&
          last_is_fatal("28000", "SCRAM"), "method scram: not available yet");
    close_conn();
}

static void test_methods_by_transport(void)
{
    printf("\n[method per transport]\n");
    PgConfig c = { 0, PG_AUTH_PASSWORD, PG_AUTH_REJECT };
    CHECK(login(&c, 1, USER, NULL, PASS) == 0 && pc->state == PG_ST_READY,
          "Unix socket uses auth_local (password)");
    close_conn();
    CHECK(login(&c, 0, USER, NULL, NULL) == -1 && last_is_fatal("28000", "rejects"),
          "TCP uses auth_host (reject)");
    close_conn();
}

static void test_database(void)
{
    printf("\n[database -> schema]\n");
    int id;
    engine_login_password(&eng, USER, PASS, &id);
    char r[256];
    engine_execute_sql(&eng, id, "CREATE DATABASE shop;", r, sizeof(r));
    engine_logout(&eng, id);

    CHECK(login(&CFG_PASSWORD, 1, USER, "shop", PASS) == 0 &&
          eng.conn_pool.conns[pc->conn_id].schema_active &&
          strcmp(eng.conn_pool.conns[pc->conn_id].current_schema_name, "shop") == 0,
          "database=shop selects the schema");
    close_conn();

    CHECK(login(&CFG_PASSWORD, 1, USER, "nope", PASS) == -1 &&
          types_are("RE") && last_is_fatal("3D000", "database \"nope\" does not exist") &&
          eng.conn_pool.n_active == 0 && pc->conn_id == -1,
          "unknown database: AuthenticationOk, then 3D000, session closed");
    close_conn();

    int ok = 1;
    const char *none[] = { USER, "postgres" };
    for (int i = 0; i < 2; i++) {
        ok &= login(&CFG_PASSWORD, 1, USER, none[i], PASS) == 0 &&
              !eng.conn_pool.conns[pc->conn_id].schema_active;
        close_conn();
    }
    CHECK(ok, "the user's name and \"postgres\" mean no schema");
}

static void test_pool_full(void)
{
    printf("\n[too many clients]\n");
    int ids[MAX_CONNECTIONS];
    for (int i = 0; i < MAX_CONNECTIONS; i++) engine_login_password(&eng, USER, PASS, &ids[i]);
    CHECK(login(&CFG_PASSWORD, 1, USER, NULL, PASS) == -1 &&
          last_is_fatal("53300", "sorry, too many clients already"),
          "53300");
    close_conn();
    CHECK(eng.conn_pool.n_active == MAX_CONNECTIONS, "no extra session");
    for (int i = 0; i < MAX_CONNECTIONS; i++) engine_logout(&eng, ids[i]);
}

static void test_timeout(void)
{
    printf("\n[login timeout]\n");
    open_conn(&CFG_PASSWORD, 1);
    CHECK(pc->auth_deadline > pg_now() + PG_AUTH_TIMEOUT_SEC - 5 &&
          pg_conn_check_timeout(pc, sv[0]) == 0, "not overdue at first");
    pc->auth_deadline = pg_now() - 1;
    CHECK(pg_conn_check_timeout(pc, sv[0]) == -1, "overdue in STARTUP");
    collect();
    CHECK(last_is_fatal("57014", "timeout"), "FATAL 57014");
    close_conn();

    open_conn(&CFG_PASSWORD, 1);
    send_startup(USER, NULL, NULL);
    service();
    pc->auth_deadline = pg_now() - 1;
    CHECK(pg_conn_check_timeout(pc, sv[0]) == -1, "overdue while asked for a password");
    close_conn();

    login(&CFG_PASSWORD, 1, USER, NULL, PASS);
    pc->auth_deadline = pg_now() - 1;
    CHECK(pg_conn_check_timeout(pc, sv[0]) == 0, "a logged-in session is never overdue");
    close_conn();
}

static void test_config(void)
{
    printf("\n[pg_config]\n");
    PgConfig c;
    unsetenv("MYDB_PG_AUTH_LOCAL");
    unsetenv("MYDB_PG_AUTH_HOST");
    unsetenv("MYDB_PG_PORT");
    pg_config_load(&c);
    CHECK(c.port == 5432 && c.auth_local == PG_AUTH_PASSWORD &&
          c.auth_host == PG_AUTH_PASSWORD, "defaults");
    setenv("MYDB_PG_AUTH_LOCAL", "reject", 1);
    setenv("MYDB_PG_AUTH_HOST", "reject", 1);
    pg_config_load(&c);
    CHECK(c.auth_local == PG_AUTH_REJECT && c.auth_host == PG_AUTH_REJECT,
          "reject for both");
    setenv("MYDB_PG_AUTH_HOST", "trust", 1);
    pg_config_load(&c);
    CHECK(c.auth_host == PG_AUTH_PASSWORD, "trust is no longer a method");
    setenv("MYDB_PG_AUTH_LOCAL", "scram", 1);
    setenv("MYDB_PG_AUTH_HOST", "bogus", 1);
    pg_config_load(&c);
    CHECK(c.auth_local == PG_AUTH_SCRAM && c.auth_host == PG_AUTH_PASSWORD,
          "scram accepted, a bad value falls back");
    unsetenv("MYDB_PG_AUTH_LOCAL");
    unsetenv("MYDB_PG_AUTH_HOST");
}

int main(void)
{
    printf("=== test_pg_auth ===\n");
    signal(SIGPIPE, SIG_IGN);
    (void)!system("rm -rf " ROOT);
    if (engine_bootstrap(ROOT, USER, PASS) != MYDB_OK ||
        engine_init(ROOT, &eng) != MYDB_OK) {
        printf("  FATAL: cannot set up the engine\n");
        return 1;
    }

    test_login();
    test_password();
    test_methods_by_transport();
    test_database();
    test_pool_full();
    test_timeout();
    test_config();

    engine_close(&eng);
    (void)!system("rm -rf " ROOT);
    printf("\n%d/%d checks passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
