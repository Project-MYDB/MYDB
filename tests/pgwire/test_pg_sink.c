/* PgSink: the PostgreSQL messages written for a statement's result.
 * Part 1 feeds the callbacks directly and checks exact bytes.  Part 2 runs
 * real statements through engine_execute_sql_sink. */
#define _DEFAULT_SOURCE

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "engine.h"
#include "pg_io.h"
#include "pg_result_sink.h"

#define ROOT  "/tmp/mydb_test_pg_sink"
#define USER  "root"
#define PASS  "pass"

static int tests_run = 0, tests_passed = 0;
#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else      { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while (0)

static int sv[2];
static PgBuf out;
static PgSink sink;

static uint8_t *rx;            /* everything the client received */
static size_t   rx_n;

static void start(void)
{
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pgbuf_init(&out);
    pg_sink_init(&sink, &out, sv[0]);
    rx_n = 0;
}

static void finish(void)
{
    pgbuf_free(&out);
    close(sv[0]);
    close(sv[1]);
}

/* Send what is pending and read everything the client got. */
static void collect(void)
{
    pg_flush(&out, sv[0]);
    ssize_t n;
    free(rx);
    rx = malloc(1 << 20);
    rx_n = 0;
    while ((n = recv(sv[1], rx + rx_n, (1 << 20) - rx_n, MSG_DONTWAIT)) > 0)
        rx_n += (size_t)n;
}

typedef struct { uint8_t type; const uint8_t *body; uint32_t len; } Msg;

static int msg_at(int i, Msg *m)
{
    size_t p = 0;
    for (int k = 0;; k++) {
        if (p + 5 > rx_n) return 0;
        uint32_t len = ((uint32_t)rx[p + 1] << 24) | ((uint32_t)rx[p + 2] << 16) |
                       ((uint32_t)rx[p + 3] << 8)  |  (uint32_t)rx[p + 4];
        if (p + 1 + len > rx_n) return 0;
        if (k == i) { m->type = rx[p]; m->body = rx + p + 5; m->len = len - 4; return 1; }
        p += 1 + len;
    }
}

static int count(void) { Msg m; int n = 0; while (msg_at(n, &m)) n++; return n; }

static int types_are(const char *want)
{
    Msg m;
    size_t n = strlen(want);
    if ((size_t)count() != n) return 0;
    for (size_t i = 0; i < n; i++)
        if (!msg_at((int)i, &m) || m.type != (uint8_t)want[i]) return 0;
    return 1;
}

static int32_t be32(const uint8_t *p)
{
    return (int32_t)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                     ((uint32_t)p[2] << 8) | (uint32_t)p[3]);
}
static int16_t be16(const uint8_t *p) { return (int16_t)((p[0] << 8) | p[1]); }

/* The command tag of the last C message. */
static const char *last_tag(void)
{
    Msg m;
    int n = count();
    for (int i = n - 1; i >= 0; i--)
        if (msg_at(i, &m) && m.type == 'C') return (const char *)m.body;
    return "";
}

/* One field of RowDescription column `col` (the T message is message 0). */
typedef struct { const char *name; int32_t oid; int16_t len; int32_t typmod; } Field;
static int field(int col, Field *f)
{
    Msg m;
    if (!msg_at(0, &m) || m.type != 'T') return 0;
    const uint8_t *p = m.body + 2;
    for (int i = 0; i <= col; i++) {
        f->name = (const char *)p;
        p += strlen(f->name) + 1;
        f->oid    = be32(p + 6);
        f->len    = be16(p + 10);
        f->typmod = be32(p + 12);
        p += 18;
    }
    return 1;
}

static void test_direct(void)
{
    printf("\n[RowDescription: types]\n");
    start();
    SinkColumn cols[] = {
        { "a", SINK_INT4,      -1 },
        { "b", SINK_INT8,      -1 },
        { "c", SINK_NUMERIC,   (10 << 16) | 2 },
        { "d", SINK_NUMERIC,   -1 },
        { "e", SINK_VARCHAR,   30 },
        { "f", SINK_BOOL,      -1 },
        { "g", SINK_DATE,      -1 },
        { "h", SINK_TIMESTAMP, -1 },
        { "i", SINK_TEXT,      -1 },
    };
    sink.base.begin_rows(sink.base.ctx, cols, 9);
    collect();
    CHECK(types_are("T"), "one T message");
    Msg m;
    msg_at(0, &m);
    CHECK(be16(m.body) == 9, "nine fields");
    Field f;
    int ok = 1;
    const struct { int32_t oid; int16_t len; int32_t typmod; } want[] = {
        { 23, 4, -1 }, { 20, 8, -1 }, { 1700, -1, ((10 << 16) | 2) + 4 },
        { 1700, -1, -1 }, { 1043, -1, 34 }, { 16, 1, -1 }, { 1082, 4, -1 },
        { 1114, 8, -1 }, { 25, -1, -1 },
    };
    for (int i = 0; i < 9; i++)
        ok &= field(i, &f) && f.oid == want[i].oid && f.len == want[i].len &&
              f.typmod == want[i].typmod && f.name[0] == 'a' + i;
    CHECK(ok, "OID, length and typmod (+4 for varchar / numeric) of every type");
    finish();

    printf("\n[DataRow and CommandComplete]\n");
    start();
    SinkColumn two[] = { { "x", SINK_INT4, -1 }, { "y", SINK_VARCHAR, 10 } };
    SinkCell r1[2] = { { "42", 0 }, { "Ann", 0 } };
    SinkCell r2[2] = { { "", 1 },   { "", 0 } };
    sink.base.begin_rows(sink.base.ctx, two, 2);
    sink.base.row(sink.base.ctx, r1, 2);
    sink.base.row(sink.base.ctx, r2, 2);
    sink.base.complete(sink.base.ctx, "SELECT", -1, NULL);
    collect();
    CHECK(types_are("TDDC"), "T D D C");
    msg_at(1, &m);
    CHECK(be16(m.body) == 2 && be32(m.body + 2) == 2 && memcmp(m.body + 6, "42", 2) == 0 &&
          be32(m.body + 8) == 3 && memcmp(m.body + 12, "Ann", 3) == 0 &&
          m.len == 15, "row 1: two values, no trailing NUL");
    msg_at(2, &m);
    CHECK(be32(m.body + 2) == -1 && be32(m.body + 6) == 0 && m.len == 10,
          "NULL is length -1 with no bytes; an empty string is length 0");
    CHECK(strcmp(last_tag(), "SELECT 2") == 0, "SELECT n counts the rows sent");
    finish();

    printf("\n[command tags]\n");
    const struct { const char *tag; int64_t rows; const char *want; } tags[] = {
        { "INSERT", 3, "INSERT 0 3" }, { "INSERT", 0, "INSERT 0 0" },
        { "UPDATE", 2, "UPDATE 2" },   { "DELETE", 0, "DELETE 0" },
        { "CREATE TABLE", -1, "CREATE TABLE" }, { "SET", -1, "SET" },
        { "SHOW", -1, "SHOW" },        { "BEGIN", -1, "BEGIN" },
        { "SELECT", -1, "SELECT 0" },
    };
    int tok = 1;
    for (int i = 0; i < 9; i++) {
        start();
        sink.base.complete(sink.base.ctx, tags[i].tag, tags[i].rows, "OK  text");
        collect();
        if (!types_are("C") || strcmp(last_tag(), tags[i].want) != 0) {
            tok = 0;
            printf("    tag %s -> %s (wanted %s)\n", tags[i].tag, last_tag(), tags[i].want);
        }
        finish();
    }
    CHECK(tok, "tags: INSERT 0 n, UPDATE n, DELETE n, bare names, SELECT with no rows");

    printf("\n[errors and extra result sets]\n");
    start();
    sink.base.error(sink.base.ctx, -2, NULL, "table 'x' does not exist", NULL);
    collect();
    msg_at(0, &m);
    CHECK(types_are("E") && memmem(m.body, m.len, "SERROR", 6) &&
          memmem(m.body, m.len, "CXX000", 6) &&
          memmem(m.body, m.len, "table 'x' does not exist", 24), "ErrorResponse, default XX000");
    finish();

    start();
    sink.base.error(sink.base.ctx, -1, "42601", "bad", NULL);
    collect();
    msg_at(0, &m);
    CHECK(memmem(m.body, m.len, "C42601", 6) != NULL, "a given SQLSTATE is used");
    finish();

    start();
    sink.base.begin_rows(sink.base.ctx, two, 2);
    sink.base.row(sink.base.ctx, r1, 2);
    sink.base.begin_rows(sink.base.ctx, two, 2);      /* a second result set */
    sink.base.row(sink.base.ctx, r1, 2);
    sink.base.row(sink.base.ctx, r1, 2);
    sink.base.text(sink.base.ctx, "\n");
    sink.base.complete(sink.base.ctx, "SELECT", -1, NULL);
    collect();
    CHECK(types_are("TDC") && strcmp(last_tag(), "SELECT 1") == 0,
          "only the first result set is sent; the tag counts it");
    finish();

    printf("\n[a broken socket]\n");
    start();
    close(sv[1]);                                     /* the client is gone */
    SinkCell big[1];
    char *blob = malloc(PG_SINK_FLUSH_AT + 10);
    memset(blob, 'x', PG_SINK_FLUSH_AT + 9);
    blob[PG_SINK_FLUSH_AT + 9] = '\0';
    big[0].text = blob; big[0].is_null = 0;
    SinkColumn one[] = { { "v", SINK_TEXT, -1 } };
    sink.base.begin_rows(sink.base.ctx, one, 1);
    int rc = sink.base.row(sink.base.ctx, big, 1);
    CHECK(rc != 0 && sink.failed, "a failed send makes row() return non-zero");
    CHECK(sink.base.row(sink.base.ctx, big, 1) != 0 &&
          sink.base.complete(sink.base.ctx, "SELECT", -1, NULL) != 0,
          "and every later callback fails too");
    free(blob);
    pgbuf_free(&out);
    close(sv[0]);
}

static EngineState eng;

static int run(const char *sql)
{
    start();
    int rc = engine_execute_sql_sink(&eng, 0, sql, &sink.base);
    collect();
    finish();
    return rc;
}

static void test_engine(void)
{
    printf("\n[real statements]\n");
    CHECK(run("CREATE DATABASE shop;") == MYDB_OK && types_are("C") &&
          strcmp(last_tag(), "CREATE SCHEMA") == 0, "CREATE DATABASE -> C CREATE SCHEMA");
    CHECK(run("USE shop;") == MYDB_OK && strcmp(last_tag(), "SET") == 0, "USE -> SET");
    CHECK(run("CREATE TABLE t (id INT PRIMARY KEY, name VARCHAR(20), price DECIMAL(8,2), "
              "ok BOOL, born DATE);") == MYDB_OK && strcmp(last_tag(), "CREATE TABLE") == 0,
          "CREATE TABLE");
    CHECK(run("INSERT INTO t VALUES (1,'Ann',10.50,true,'2026-12-07');") == MYDB_OK &&
          strcmp(last_tag(), "INSERT 0 1") == 0, "INSERT -> INSERT 0 1");
    CHECK(run("INSERT INTO t VALUES (2,'Bob',0.05,false,NULL);") == MYDB_OK, "INSERT 2");
    CHECK(run("UPDATE t SET name = 'Bo' WHERE id = 2;") == MYDB_OK &&
          strcmp(last_tag(), "UPDATE 1") == 0, "UPDATE -> UPDATE 1");

    CHECK(run("SELECT * FROM t;") == MYDB_OK && types_are("TDDC") &&
          strcmp(last_tag(), "SELECT 2") == 0, "SELECT *: T D D C, SELECT 2");
    Field f;
    CHECK(field(2, &f) && f.oid == 1700 && f.typmod == ((8 << 16) | 2) + 4 &&
          field(1, &f) && f.oid == 1043 && f.typmod == 24 &&
          field(3, &f) && f.oid == 16 && field(4, &f) && f.oid == 1082,
          "column types: numeric(8,2), varchar(20), bool, date");
    Msg m;
    msg_at(1, &m);
    /* id=1 name=Ann price=10.50 ok=t born=2026-12-07 */
    CHECK(be16(m.body) == 5 && memmem(m.body, m.len, "10.50", 5) &&
          memmem(m.body, m.len, "2026-12-07", 10), "values in PostgreSQL text format");
    msg_at(2, &m);
    CHECK(memmem(m.body, m.len, "\xff\xff\xff\xff", 4) != NULL, "NULL date is length -1");

    CHECK(run("SELECT COUNT(*), AVG(id) FROM t;") == MYDB_OK && types_are("TDC") &&
          field(0, &f) && f.oid == 20 && f.len == 8 && field(1, &f) && f.oid == 1700,
          "COUNT is int8, AVG is numeric");
    CHECK(run("SELECT * FROM t WHERE id = 99;") == MYDB_OK && types_are("TC") &&
          strcmp(last_tag(), "SELECT 0") == 0, "no rows: T then SELECT 0");
    CHECK(run("SHOW TABLES;") == MYDB_OK && types_are("TDC") &&
          strcmp(last_tag(), "SHOW") == 0, "SHOW TABLES: T D C SHOW");
    CHECK(run("DESCRIBE t;") == MYDB_OK && types_are("TDDDDDC"), "DESCRIBE: one result set");
    CHECK(run("DESCRIBE SCHEMA;") == MYDB_OK && types_are("TDDDDDC") &&
          strcmp(last_tag(), "SELECT 5") == 0, "DESCRIBE SCHEMA: only the first of two sets");
    CHECK(run("DATABASE;") == MYDB_OK && types_are("TDC") &&
          field(0, &f) && strcmp(f.name, "current_database") == 0, "DATABASE: one row");
    msg_at(1, &m);
    CHECK(memmem(m.body, m.len, "shop", 4) != NULL, "...holding the schema name");

    CHECK(run("SELECT * FROM nope;") == MYDB_ERR_NOT_FOUND && types_are("E") &&
          memmem(rx, rx_n, "table 'nope' does not exist", 26) != NULL,
          "unknown table: one E, no \"Error:\" prefix");
    CHECK(run("SELEC 1;") == MYDB_ERR && types_are("E") &&
          memmem(rx, rx_n, "parse error", 11) != NULL, "parse error: one E");

    printf("\n[a large result]\n");
    run("CREATE TABLE big (id INT PRIMARY KEY, v VARCHAR(100));");
    run("BEGIN;");
    for (int i = 0; i < 2500; i++) {
        char q[160];
        snprintf(q, sizeof(q), "INSERT INTO big VALUES (%d, 'row number %d with some padding text to make it longer');", i, i);
        engine_execute_sql_sink(&eng, 0, q, (start(), &sink.base));
        finish();
    }
    run("COMMIT;");
    start();
    int brc = engine_execute_sql_sink(&eng, 0, "SELECT * FROM big;", &sink.base);
    size_t pending = out.len;      /* what was not flushed yet */
    collect();
    CHECK(brc == MYDB_OK && count() == 2502 && strcmp(last_tag(), "SELECT 2500") == 0,
          "2500 rows: T, 2500 D, C");
    CHECK(pending < PG_SINK_FLUSH_AT + 4096 && rx_n > PG_SINK_FLUSH_AT * 2,
          "output was sent in pieces, not held back");
    finish();
}

int main(void)
{
    printf("=== test_pg_sink ===\n");
    signal(SIGPIPE, SIG_IGN);
    test_direct();

    (void)!system("rm -rf " ROOT);
    if (engine_bootstrap(ROOT, USER, PASS) != MYDB_OK ||
        engine_start(ROOT, USER, PASS, &eng) != MYDB_OK) {
        printf("  FATAL: cannot start the engine\n");
        return 1;
    }
    test_engine();
    engine_close(&eng);
    (void)!system("rm -rf " ROOT);
    free(rx);

    printf("\n%d/%d checks passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
