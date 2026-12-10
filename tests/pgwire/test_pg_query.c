/* The Simple Query flow over pgwire against a real engine, driven over a
 * socketpair. */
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
#include "pg_query.h"
#include "pg_protocol.h"

#define ROOT  "/tmp/mydb_test_pg_query"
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
static PgConn  conn;
static PgConn *pc = &conn;

static const PgConfig CFG_PASSWORD = { PG_AUTH_PASSWORD, PG_AUTH_PASSWORD };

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
    pg_conn_init(pc, cfg, is_local);
}

static void close_conn(void)
{
    if (pc->conn_id >= 0) engine_logout(&eng, pc->conn_id);
    pg_conn_release(pc);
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


/* ---- tests ---- */

/* Send Query `sql` and collect the reply. */
static int query(const char *sql)
{
    send_msg('Q', sql, strlen(sql) + 1);
    return service();
}

static int error_contains(const char *needle)
{
    Msg m;
    int n = msg_count();
    return n >= 2 && msg_at(n - 2, &m) && m.type == 'E' &&
           memmem(m.body, m.len, needle, strlen(needle)) != NULL;
}

static void test_blank(void)
{
    printf("\n[empty queries]\n");
    const char *blank[] = { "", "   ", ";", " ; ;\n", "\t" };
    int ok = 1;
    for (int i = 0; i < 5; i++)
        ok &= query(blank[i]) == 0 && types_are("IZ");
    CHECK(ok, "blank and semicolon-only strings: EmptyQueryResponse then Z");
}

/* The text of value `col` in the DataRow at message index `i`. */
static int cell_is(int i, int col, const char *want)
{
    Msg m;
    if (!msg_at(i, &m) || m.type != 'D') return 0;
    const uint8_t *p = m.body + 2;
    for (int c = 0; c <= col; c++) {
        int32_t n = (int32_t)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                              ((uint32_t)p[2] << 8) | (uint32_t)p[3]);
        p += 4;
        if (c == col) {
            if (want == NULL) return n == -1;
            return n == (int32_t)strlen(want) && memcmp(p, want, (size_t)n) == 0;
        }
        if (n > 0) p += n;
    }
    return 0;
}

/* Column `col` of RowDescription: its name and type OID. */
static int column_is(int col, const char *name, int oid)
{
    Msg m;
    if (!msg_at(0, &m) || m.type != 'T') return 0;
    const uint8_t *p = m.body + 2;
    for (int c = 0; c <= col; c++) {
        const char *nm = (const char *)p;
        p += strlen(nm) + 1;
        int o = (int)(((uint32_t)p[6] << 24) | ((uint32_t)p[7] << 16) |
                      ((uint32_t)p[8] << 8) | (uint32_t)p[9]);
        if (c == col) return strcmp(nm, name) == 0 && o == oid;
        p += 18;
    }
    return 0;
}

static int tag_is(const char *want)
{
    Msg m;
    int n = msg_count();
    for (int i = n - 1; i >= 0; i--)
        if (msg_at(i, &m) && m.type == 'C') return strcmp((const char *)m.body, want) == 0;
    return 0;
}

static void test_result(void)
{
    printf("\n[results]\n");
    CHECK(query("CREATE DATABASE shop;") == 0 && types_are("CZ") &&
          tag_is("CREATE SCHEMA"), "CREATE DATABASE: C CREATE SCHEMA, Z");
    Msg m;
    CHECK(msg_at(1, &m) && m.type == 'Z' && m.body[0] == 'I', "ReadyForQuery I");

    CHECK(query("SHOW DATABASES;") == 0 && types_are("TDCZ") && tag_is("SHOW") &&
          column_is(0, "Database", 25) && cell_is(1, 0, "shop"),
          "SHOW DATABASES: T D C Z, a text column holding shop");
    CHECK(query("USE shop;") == 0 && types_are("CZ") && tag_is("SET"), "USE shop: SET");
    CHECK(query("CREATE TABLE t (id INT PRIMARY KEY, name VARCHAR(20), "
                "price DECIMAL(8,2), ok BOOL, born DATE);") == 0 &&
          types_are("CZ") && tag_is("CREATE TABLE"), "CREATE TABLE");
    CHECK(query("INSERT INTO t VALUES (1, 'ann', 10.50, true, '2026-12-07');") == 0 &&
          types_are("CZ") && tag_is("INSERT 0 1"), "INSERT 0 1");
    CHECK(query("INSERT INTO t VALUES (2, 'bob', 0.05, false, NULL);") == 0 &&
          tag_is("INSERT 0 1"), "INSERT with a NULL");
    CHECK(query("UPDATE t SET name = 'bo' WHERE id = 2;") == 0 && tag_is("UPDATE 1"),
          "UPDATE 1");

    CHECK(query("SELECT * FROM t;") == 0 && types_are("TDDCZ") && tag_is("SELECT 2"),
          "SELECT *: T D D C Z, SELECT 2");
    CHECK(column_is(0, "id", 23) && column_is(1, "name", 1043) &&
          column_is(2, "price", 1700) && column_is(3, "ok", 16) &&
          column_is(4, "born", 1082), "column names and types: int4, varchar, numeric, bool, date");
    CHECK(cell_is(1, 0, "1") && cell_is(1, 1, "ann") && cell_is(1, 2, "10.50") &&
          cell_is(1, 3, "t") && cell_is(1, 4, "2026-12-07"),
          "row 1 in PostgreSQL text format");
    CHECK(cell_is(2, 3, "f") && cell_is(2, 4, NULL), "row 2: f, and a NULL date");
    CHECK(query("SELECT COUNT(*) FROM t;") == 0 && column_is(0, "COUNT(*)", 20) &&
          cell_is(1, 0, "2") && tag_is("SELECT 1"), "COUNT(*): int8");
    CHECK(query("SELECT * FROM t WHERE id = 99;") == 0 && types_are("TCZ") &&
          tag_is("SELECT 0"), "no rows: T, SELECT 0");
    CHECK(query("DELETE FROM t WHERE id = 2;") == 0 && tag_is("DELETE 1"), "DELETE 1");
}

static void test_error(void)
{
    printf("\n[errors]\n");
    CHECK(query("SELEC nonsense;") == 0 && types_are("EZ"),
          "a syntax error: E then Z");
    Msg m;
    int n = msg_count();
    CHECK(msg_at(n - 2, &m) && memmem(m.body, m.len, "SERROR", 6) &&
          memmem(m.body, m.len, "CXX000", 6) &&
          memmem(m.body, m.len, "Error:", 6) == NULL,
          "ERROR XX000, without the engine's \"Error:\" prefix");
    CHECK(msg_at(n - 1, &m) && m.type == 'Z' && m.body[0] == 'I', "then ReadyForQuery");
    CHECK(query("SELECT * FROM missing_table;") == 0 && types_are("EZ") &&
          error_contains("missing_table"), "unknown table names the table");
    CHECK(query("SHOW DATABASES;") == 0 && types_are("TDCZ"),
          "the connection works after an error");
    CHECK(query("INSERT INTO t VALUES (1, 'dup', 1.00, true, NULL);") == 0 &&
          types_are("EZ") && error_contains("duplicate"),
          "a failed INSERT: E then Z, no C");
}

static void test_bad_message(void)
{
    printf("\n[malformed Query messages]\n");
    close_conn();
    login(&CFG_PASSWORD, 1, USER, NULL, PASS);
    send_msg('Q', "SELECT", 6);                 /* no terminating NUL */
    CHECK(service() == -1 && last_is_fatal("08P01", "invalid message format"),
          "no NUL at the end");
    close_conn();

    login(&CFG_PASSWORD, 1, USER, NULL, PASS);
    send_msg('Q', "SEL\0ECT\0", 8);             /* NUL in the middle */
    CHECK(service() == -1 && last_is_fatal("08P01", "invalid message format"),
          "a NUL inside the string");
    close_conn();

    login(&CFG_PASSWORD, 1, USER, NULL, PASS);
    uint8_t h[5] = { 'Q' };
    be32(h + 1, 3);                              /* length below the minimum */
    send_raw(h, 5);
    CHECK(service() == -1 && last_is_fatal("08P01", "invalid message length"),
          "length field under 4");
    close_conn();

    login(&CFG_PASSWORD, 1, USER, NULL, PASS);
    size_t big_n = PG_MAX_QUERY_LEN + 2;
    char *big = malloc(big_n);
    memset(big, ' ', big_n);
    big[big_n - 1] = '\0';
    big[10] = 'x';
    send_msg('Q', big, big_n);
    CHECK(service() == 0 && types_are("EZ") && error_contains("too long"),
          "over-long SQL: an error, connection kept");
    free(big);
}

static void test_extended(void)
{
    printf("\n[extended protocol]\n");
    send_msg('P', "s\0SELECT 1\0\0\0", 14);
    CHECK(service() == 0 && types_are("E") && last_is_error("0A000") &&
          pc->skip_to_sync, "Parse: ERROR 0A000, now skipping");
    Msg m;
    int n = msg_count();
    CHECK(msg_at(n - 1, &m) && memmem(m.body, m.len, "C0A000", 6), "code 0A000");
    send_msg('B', "\0\0\0\0\0\0\0\0", 8);
    send_msg('E', "\0\0\0\0\0", 5);
    CHECK(service() == 0 && out_n == 0 && service() == 0 && out_n == 0,
          "Bind and Execute are ignored silently");
    send_msg('Q', "SHOW DATABASES;", 16);
    CHECK(service() == 0 && out_n == 0, "even a Query is ignored until Sync");
    send_msg('S', NULL, 0);
    CHECK(service() == 0 && types_are("Z") && !pc->skip_to_sync, "Sync: Z, back to normal");
    CHECK(query("SHOW DATABASES;") == 0 && types_are("TDCZ"), "Query works again");
}

static void test_terminate(void)
{
    printf("\n[terminate]\n");
    send_msg('X', NULL, 0);
    CHECK(service() == -1 && out_n == 0, "X closes quietly");
    close_conn();
    CHECK(eng.conn_pool.n_active == 0, "session logged out");
}

int main(void)
{
    printf("=== test_pg_query ===\n");
    signal(SIGPIPE, SIG_IGN);
    (void)!system("rm -rf " ROOT);
    if (engine_bootstrap(ROOT, USER, PASS) != MYDB_OK ||
        engine_init(ROOT, &eng) != MYDB_OK) {
        printf("  FATAL: cannot set up the engine\n");
        return 1;
    }

    login(&CFG_PASSWORD, 1, USER, NULL, PASS);
    CHECK(pc && pc->state == PG_ST_READY, "logged in");
    test_blank();
    test_result();
    test_error();
    test_extended();
    test_terminate();
    test_bad_message();
    close_conn();

    engine_close(&eng);
    (void)!system("rm -rf " ROOT);
    printf("\n%d/%d checks passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
