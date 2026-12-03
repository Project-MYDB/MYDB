/*
 * test_insert.cpp — INSERT that breaks a UNIQUE constraint (review
 * finding 2, 2026-12-01).
 *
 * A UNIQUE duplicate used to be found after the row was already in the
 * table. In autocommit the rollback hid it; inside BEGIN ... COMMIT the
 * row stayed and COMMIT wrote it. Now nothing is changed.
 *
 * A new table (step 2a of review finding 5, 2026-12-03): CREATE TABLE
 * makes one empty root per tree, under the table's real id, and the
 * commit writes them. The empty table must read correctly, take its first
 * insert, and keep its roots across a restart.
 *
 * Drives the full engine through engine_execute_sql(), like test_joins.
 */

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdarg>

extern "C" {
#include "engine.h"
#include "common.h"
}

#define TEST_ROOT  "/tmp/mydb_test_insert"
#define TEST_USER  "root"
#define TEST_PASS  "pass"

static int tests_run    = 0;
static int tests_passed = 0;
static EngineState g_eng;
static char g_res[8192];

#define CHECK(cond, msg) do {                                          \
    tests_run++;                                                       \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); }         \
    else      { printf("  FAIL: %s  (line %d)\n      result: %s\n",    \
                       msg, __LINE__, g_res); }                        \
} while (0)

static void rm_rf(const char *path)
{
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", path);
    (void)!system(cmd);
}

static int sql(const char *query)
{
    memset(g_res, 0, sizeof(g_res));
    /* Embedded single-session path: engine_start logged into conn slot 0. */
    return engine_execute_sql(&g_eng, 0, query, g_res, sizeof(g_res));
}

static int sqlf(const char *fmt, ...)
{
    char q[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(q, sizeof(q), fmt, ap);
    va_end(ap);
    return sql(q);
}

static long count_of(const char *query)
{
    if (sql(query) != MYDB_OK) return -1;
    const char *p = strstr(g_res, "--------\n");
    return p ? atol(p + 9) : -1;
}

/* u (id PK, a UNIQUE, b UNIQUE, g indexed), 2000 rows */
static void load_u(void)
{
    sql("DROP TABLE u;");
    sql("CREATE TABLE u (id INT PRIMARY KEY, a INT UNIQUE, b INT UNIQUE, g INT);");
    sql("CREATE INDEX ON u(g);");
    sql("BEGIN;");
    for (int i = 1; i <= 2000; i++)
        sqlf("INSERT INTO u VALUES (%d, %d, %d, %d);", i, 100000 + i, 200000 + i, i % 4);
    sql("COMMIT;");
}

static void check_untouched(const char *when)
{
    char m[128];
    snprintf(m, sizeof(m), "%s: still 2000 rows", when);
    CHECK(count_of("SELECT COUNT(*) FROM u;") == 2000, m);
    snprintf(m, sizeof(m), "%s: no row 5000", when);
    CHECK(count_of("SELECT COUNT(*) FROM u WHERE id = 5000;") == 0, m);
    snprintf(m, sizeof(m), "%s: g index unchanged", when);
    CHECK(count_of("SELECT COUNT(*) FROM u WHERE g = 1;") == 500, m);
    snprintf(m, sizeof(m), "%s: no a/b entry from the failed rows", when);
    CHECK(count_of("SELECT COUNT(*) FROM u WHERE a = 900001;") == 0 &&
          count_of("SELECT COUNT(*) FROM u WHERE b = 900002;") == 0, m);
}

static void test_autocommit(void)
{
    printf("\n[autocommit]\n");
    load_u();
    CHECK(sql("INSERT INTO u VALUES (5000, 100007, 900002, 1);") != MYDB_OK,
          "duplicate a -> error");
    CHECK(sql("INSERT INTO u VALUES (5000, 900001, 200007, 1);") != MYDB_OK,
          "duplicate b -> error");
    check_untouched("autocommit");
}

static void test_in_transaction(void)
{
    printf("\n[inside BEGIN ... COMMIT]\n");
    load_u();
    sql("BEGIN;");
    CHECK(sql("INSERT INTO u VALUES (5000, 100007, 900002, 1);") != MYDB_OK,
          "duplicate a -> error");
    CHECK(sql("INSERT INTO u VALUES (5000, 900001, 200007, 1);") != MYDB_OK,
          "duplicate b -> error");
    CHECK(sql("INSERT INTO u VALUES (2001, 300001, 400001, 1);") == MYDB_OK,
          "a good insert after them in the same transaction");
    sql("COMMIT;");
    CHECK(count_of("SELECT COUNT(*) FROM u;") == 2001, "COMMIT: 2000 + the good row");
    CHECK(count_of("SELECT COUNT(*) FROM u WHERE id = 5000;") == 0,
          "COMMIT wrote no row from the failed inserts");
    CHECK(count_of("SELECT COUNT(*) FROM u WHERE g = 1;") == 501, "g index: only the good row added");

    CHECK(sql("INSERT INTO u VALUES (5000, 900001, 900002, 1);") == MYDB_OK,
          "the failed id and values insert cleanly later");
}

static void test_survives_restart(void)
{
    printf("\n[after a restart]\n");
    load_u();
    sql("BEGIN;");
    sql("INSERT INTO u VALUES (5000, 100007, 900002, 1);");
    sql("INSERT INTO u VALUES (5000, 900001, 200007, 1);");
    sql("COMMIT;");

    engine_close(&g_eng);
    CHECK(engine_start(TEST_ROOT, TEST_USER, TEST_PASS, &g_eng) == MYDB_OK, "engine restarted");
    sql("USE idb;");
    check_untouched("after restart");
}

/* n (id PK, a UNIQUE, g indexed), created empty: no root page yet */
static void create_n(void)
{
    sql("DROP TABLE n;");
    sql("CREATE TABLE n (id INT PRIMARY KEY, a INT UNIQUE, g INT);");
    sql("CREATE INDEX ON n(g);");
}

static void test_new_table_first_insert(void)
{
    printf("\n[a new table: empty roots made at CREATE TABLE]\n");
    create_n();
    CHECK(count_of("SELECT COUNT(*) FROM n;") == 0, "new table: full scan finds nothing");
    CHECK(count_of("SELECT COUNT(*) FROM n WHERE id = 1;") == 0, "new table: PK lookup finds nothing");
    CHECK(count_of("SELECT COUNT(*) FROM n WHERE a = 10;") == 0, "new table: UNIQUE lookup finds nothing");
    CHECK(count_of("SELECT COUNT(*) FROM n WHERE g = 1;") == 0, "new table: index lookup finds nothing");

    /* the first insert goes into the empty roots */
    CHECK(sql("INSERT INTO n VALUES (1, 10, 1);") == MYDB_OK, "first insert");
    CHECK(sql("INSERT INTO n VALUES (2, 10, 1);") != MYDB_OK, "UNIQUE still enforced");
    for (int i = 3; i <= 500; i++)
        sqlf("INSERT INTO n VALUES (%d, %d, %d);", i, 10 * i, i % 4);
    CHECK(count_of("SELECT COUNT(*) FROM n;") == 499, "499 rows");
    CHECK(count_of("SELECT COUNT(*) FROM n WHERE a = 2500;") == 1, "UNIQUE lookup finds a row");
    CHECK(count_of("SELECT COUNT(*) FROM n WHERE g = 1;") == 125, "index lookup finds 125 rows");

    /* the roots were saved with the inserts */
    engine_close(&g_eng);
    CHECK(engine_start(TEST_ROOT, TEST_USER, TEST_PASS, &g_eng) == MYDB_OK, "engine restarted");
    sql("USE idb;");
    CHECK(count_of("SELECT COUNT(*) FROM n;") == 499, "after restart: 499 rows");
    CHECK(count_of("SELECT COUNT(*) FROM n WHERE id = 7;") == 1 &&
          count_of("SELECT COUNT(*) FROM n WHERE a = 70;") == 1 &&
          count_of("SELECT COUNT(*) FROM n WHERE g = 3;") == 125,
          "after restart: PK, UNIQUE and index lookups work");

    /* a new table whose first insert comes only after a restart */
    sql("DROP TABLE m;");
    sql("CREATE TABLE m (id INT PRIMARY KEY, a INT UNIQUE);");
    engine_close(&g_eng);
    engine_start(TEST_ROOT, TEST_USER, TEST_PASS, &g_eng);
    sql("USE idb;");
    CHECK(count_of("SELECT COUNT(*) FROM m;") == 0, "empty table read after a restart");
    CHECK(sql("INSERT INTO m VALUES (1, 1);") == MYDB_OK &&
          count_of("SELECT COUNT(*) FROM m WHERE a = 1;") == 1,
          "first insert after a restart");
}

int main(void)
{
    printf("=== test_insert ===\n");

    rm_rf(TEST_ROOT);
    if (engine_bootstrap(TEST_ROOT, TEST_USER, TEST_PASS) != MYDB_OK) {
        printf("  FATAL: engine_bootstrap failed\n");
        return 1;
    }
    if (engine_start(TEST_ROOT, TEST_USER, TEST_PASS, &g_eng) != MYDB_OK) {
        printf("  FATAL: engine_start failed\n");
        return 1;
    }
    sql("CREATE DATABASE idb;");
    sql("USE idb;");

    test_autocommit();
    test_in_transaction();
    test_survives_restart();
    test_new_table_first_insert();

    engine_close(&g_eng);
    rm_rf(TEST_ROOT);

    printf("\n%d/%d tests passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
