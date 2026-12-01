/*
 * test_delete.cpp — functional tests for DELETE (finding 1 of the storage
 * engine review, 2026-12-01).
 *
 * The bug: a row's RID (page, slot) changes when a delete on its page
 * shifts the slots after it. DELETE through a cursor deleted while the
 * cursor was open, so the cursor skipped the row that slid into the slot
 * it had just read (DELETE FROM t deleted every other row). The FK
 * cascade saved RIDs first and deleted them in a loop, so after the first
 * delete the saved RIDs pointed at the wrong rows.
 *
 * The fix: rows are deleted by PK (the RID is only a hint), and a
 * DELETE through a cursor collects the matching rows first, closes the
 * cursor, then deletes them.
 *
 * Every table here holds enough rows to fill several pages, so deletes
 * shift slots on many pages. Drives the full engine through
 * engine_execute_sql(), like test_joins.
 */

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdarg>

extern "C" {
#include "engine.h"
#include "common.h"
}

#define TEST_ROOT  "/tmp/mydb_test_delete"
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

/* Execute one SQL string; result lands in g_res; returns the rc. */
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

/* Run a SELECT COUNT(*) and return the count, or -1 if it failed. */
static long count_of(const char *query)
{
    if (sql(query) != MYDB_OK) return -1;
    const char *p = strstr(g_res, "--------\n");
    return p ? atol(p + 9) : -1;
}

/* Did the last DML report exactly n rows affected? */
static int affected(long n)
{
    char want[64];
    snprintf(want, sizeof(want), "OK  %ld row%s affected", n, n == 1 ? "" : "s");
    return strstr(g_res, want) != NULL;
}

/* ------------------------------------------------------------------ */
/*  DELETE through a cursor                                            */
/* ------------------------------------------------------------------ */

/* t: 3000 rows, id 1..3000, grp = id % 10 (non-unique index),
 * tag = id % 7 (no index), code = id + 100000 (UNIQUE). */
static void load_t(void)
{
    sql("DROP TABLE t;");
    sql("CREATE TABLE t (id INT PRIMARY KEY, grp INT, tag INT, code INT UNIQUE);");
    sql("CREATE INDEX ON t(grp);");
    sql("BEGIN;");
    for (int i = 1; i <= 3000; i++)
        sqlf("INSERT INTO t VALUES (%d, %d, %d, %d);", i, i % 10, i % 7, i + 100000);
    sql("COMMIT;");
}

static void test_pk_range(void)
{
    printf("\n[PK range]\n");
    load_t();
    CHECK(count_of("SELECT COUNT(*) FROM t;") == 3000, "3000 rows loaded");

    int rc = sql("DELETE FROM t WHERE id > 1000;");
    CHECK(rc == MYDB_OK && affected(2000), "DELETE id > 1000 -> 2000 rows affected");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE id > 1000;") == 0,
          "no row with id > 1000 left (none skipped)");
    CHECK(count_of("SELECT COUNT(*) FROM t;") == 1000, "rows 1..1000 untouched");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE id = 1000;") == 1,
          "boundary row 1000 kept");

    rc = sql("DELETE FROM t WHERE id >= 200 AND id < 300;");
    CHECK(rc == MYDB_OK && affected(100), "range in the middle -> 100 rows affected");
    CHECK(count_of("SELECT COUNT(*) FROM t;") == 900, "900 left");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE id = 199;") == 1 &&
          count_of("SELECT COUNT(*) FROM t WHERE id = 300;") == 1,
          "rows on both sides of the range kept");
}

static void test_secondary_index(void)
{
    printf("\n[non-unique secondary index]\n");
    load_t();

    int rc = sql("DELETE FROM t WHERE grp = 3;");
    CHECK(rc == MYDB_OK && affected(300), "DELETE grp = 3 -> 300 rows affected");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE grp = 3;") == 0, "no grp = 3 left");
    CHECK(count_of("SELECT COUNT(*) FROM t;") == 2700, "other groups untouched");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE grp = 4;") == 300, "grp = 4 still complete");

    /* the index must not hold entries for the deleted rows */
    rc = sql("INSERT INTO t VALUES (5003, 3, 0, 5003);");
    CHECK(rc == MYDB_OK, "insert a new grp = 3 row");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE grp = 3;") == 1,
          "index lookup grp = 3 finds only the new row");
}

static void test_full_scan(void)
{
    printf("\n[full scan with WHERE]\n");
    load_t();

    /* ids 1..3000 with id % 7 == 2: 2, 9, ..., 2996 -> 429 rows */
    long want = count_of("SELECT COUNT(*) FROM t WHERE tag = 2;");
    CHECK(want == 429, "429 rows with tag = 2");

    int rc = sql("DELETE FROM t WHERE tag = 2;");
    CHECK(rc == MYDB_OK && affected(429), "DELETE tag = 2 -> 429 rows affected");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE tag = 2;") == 0, "no tag = 2 left");
    CHECK(count_of("SELECT COUNT(*) FROM t;") == 3000 - 429, "only those rows deleted");

    /* adjacent rows: every 7th row was deleted, its neighbours stay */
    rc = sql("DELETE FROM t WHERE tag = 3 OR tag = 4;");
    CHECK(rc == MYDB_OK && affected(429 + 429),
          "DELETE tag 3 or 4 (adjacent rows) -> 858 rows affected");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE tag = 3 OR tag = 4;") == 0,
          "no tag 3 or 4 left");
}

static void test_whole_table(void)
{
    printf("\n[whole table]\n");
    load_t();

    int rc = sql("DELETE FROM t;");
    CHECK(rc == MYDB_OK && affected(3000), "DELETE FROM t -> 3000 rows affected");
    CHECK(count_of("SELECT COUNT(*) FROM t;") == 0, "table is empty");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE grp = 5;") == 0,
          "secondary index is empty too");

    /* PK and UNIQUE values are free again */
    rc = sql("INSERT INTO t VALUES (1, 1, 1, 100001);");
    CHECK(rc == MYDB_OK, "re-insert id 1 with its old UNIQUE code");
}

static void test_inside_transaction(void)
{
    printf("\n[inside BEGIN ... COMMIT]\n");
    load_t();

    sql("BEGIN;");
    int rc = sql("DELETE FROM t WHERE id <= 1500;");
    CHECK(rc == MYDB_OK && affected(1500), "DELETE id <= 1500 -> 1500 rows affected");
    rc = sql("INSERT INTO t VALUES (10, 0, 0, 100010);");
    CHECK(rc == MYDB_OK, "re-insert a deleted PK in the same transaction");
    sql("COMMIT;");
    CHECK(count_of("SELECT COUNT(*) FROM t;") == 1501, "1500 + 1 rows after COMMIT");
}

/* ------------------------------------------------------------------ */
/*  Point deletes                                                      */
/* ------------------------------------------------------------------ */

static void test_point(void)
{
    printf("\n[point delete]\n");
    load_t();

    int rc = sql("DELETE FROM t WHERE id = 1500;");
    CHECK(rc == MYDB_OK && affected(1), "DELETE id = 1500 -> 1 row");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE id = 1500;") == 0, "row 1500 gone");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE id = 1501;") == 1, "row 1501 kept");

    rc = sql("DELETE FROM t WHERE code = 101600;");
    CHECK(rc == MYDB_OK && affected(1), "DELETE by UNIQUE code -> 1 row");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE id = 1600;") == 0, "row 1600 gone");

    rc = sql("DELETE FROM t WHERE id = 99999;");
    CHECK(rc == MYDB_OK && affected(0), "DELETE missing id -> 0 rows");

    rc = sql("INSERT INTO t VALUES (1600, 0, 0, 101600);");
    CHECK(rc == MYDB_OK, "UNIQUE code of the deleted row is free again");
    CHECK(count_of("SELECT COUNT(*) FROM t;") == 2999, "2999 rows");
}

/* ------------------------------------------------------------------ */
/*  Foreign keys                                                       */
/* ------------------------------------------------------------------ */

/* p: parents 1 and 2. c (CASCADE) and n (SET NULL): 1000 children
 * each, alternating between the two parents, so every page holds
 * children of both and a delete shifts the slots of the other's. */
static void load_fk(void)
{
    sql("DROP TABLE c;");
    sql("DROP TABLE n;");
    sql("DROP TABLE r;");
    sql("DROP TABLE p;");
    sql("CREATE TABLE p (id INT PRIMARY KEY);");
    sql("CREATE TABLE c (id INT PRIMARY KEY, pid INT, "
        "FOREIGN KEY (pid) REFERENCES p(id) ON DELETE CASCADE);");
    sql("CREATE TABLE n (id INT PRIMARY KEY, pid INT, "
        "FOREIGN KEY (pid) REFERENCES p(id) ON DELETE SET NULL);");
    sql("BEGIN;");
    sql("INSERT INTO p VALUES (1);");
    sql("INSERT INTO p VALUES (2);");
    sql("INSERT INTO p VALUES (3);");
    for (int i = 1; i <= 1000; i++) {
        sqlf("INSERT INTO c VALUES (%d, %d);", i, (i % 2) ? 1 : 2);
        sqlf("INSERT INTO n VALUES (%d, %d);", i, (i % 2) ? 1 : 2);
    }
    sql("COMMIT;");
}

static void test_fk_cascade(void)
{
    printf("\n[FK ON DELETE CASCADE / SET NULL]\n");
    load_fk();

    int rc = sql("DELETE FROM p WHERE id = 1;");
    CHECK(rc == MYDB_OK && affected(1), "DELETE parent 1 -> 1 row");
    CHECK(count_of("SELECT COUNT(*) FROM c WHERE pid = 1;") == 0,
          "CASCADE: every child of parent 1 deleted");
    CHECK(count_of("SELECT COUNT(*) FROM c WHERE pid = 2;") == 500,
          "CASCADE: no child of parent 2 deleted");
    CHECK(count_of("SELECT COUNT(*) FROM c;") == 500, "CASCADE: 500 children left");
    CHECK(count_of("SELECT COUNT(*) FROM n WHERE pid IS NULL;") == 500,
          "SET NULL: every child of parent 1 set to NULL");
    CHECK(count_of("SELECT COUNT(*) FROM n WHERE pid = 2;") == 500,
          "SET NULL: children of parent 2 untouched");

    /* a range delete of parents cascades for each of them */
    rc = sql("DELETE FROM p WHERE id >= 2;");
    CHECK(rc == MYDB_OK && affected(2), "DELETE parents 2 and 3 -> 2 rows");
    CHECK(count_of("SELECT COUNT(*) FROM c;") == 0, "CASCADE: all children gone");
    CHECK(count_of("SELECT COUNT(*) FROM n WHERE pid IS NULL;") == 1000,
          "SET NULL: all children set to NULL");
}

static void test_fk_restrict(void)
{
    printf("\n[FK ON DELETE RESTRICT]\n");
    load_fk();
    sql("CREATE TABLE r (id INT PRIMARY KEY, pid INT, "
        "FOREIGN KEY (pid) REFERENCES p(id));");
    sql("INSERT INTO r VALUES (1, 3);");

    int rc = sql("DELETE FROM p WHERE id = 3;");
    CHECK(rc != MYDB_OK, "DELETE a referenced parent is refused");
    CHECK(count_of("SELECT COUNT(*) FROM p WHERE id = 3;") == 1, "parent 3 still there");

    /* a range that includes the referenced parent stops at it; rows
     * before it may already be deleted (no undo before WAL), but the
     * referenced one must survive */
    rc = sql("DELETE FROM p;");
    CHECK(rc != MYDB_OK, "DELETE FROM p is refused");
    CHECK(count_of("SELECT COUNT(*) FROM p WHERE id = 3;") == 1,
          "referenced parent 3 survives");
    sql("DROP TABLE r;");
}

/* ------------------------------------------------------------------ */
/*  Edge cases                                                         */
/* ------------------------------------------------------------------ */

static void test_empty_and_no_match(void)
{
    printf("\n[empty table, no match]\n");
    sql("DROP TABLE e;");
    sql("CREATE TABLE e (id INT PRIMARY KEY, v INT);");

    int rc = sql("DELETE FROM e;");
    CHECK(rc == MYDB_OK && affected(0), "DELETE FROM empty table -> 0 rows");
    rc = sql("DELETE FROM e WHERE id > 5;");
    CHECK(rc == MYDB_OK && affected(0), "range on empty table -> 0 rows");
    rc = sql("DELETE FROM e WHERE id = 5;");
    CHECK(rc == MYDB_OK && affected(0), "point on empty table -> 0 rows");

    load_t();
    rc = sql("DELETE FROM t WHERE id > 5000;");
    CHECK(rc == MYDB_OK && affected(0), "range above all keys -> 0 rows");
    rc = sql("DELETE FROM t WHERE id < 0;");
    CHECK(rc == MYDB_OK && affected(0), "range below all keys -> 0 rows");
    rc = sql("DELETE FROM t WHERE grp = 77;");
    CHECK(rc == MYDB_OK && affected(0), "index value with no rows -> 0 rows");
    rc = sql("DELETE FROM t WHERE tag = 9;");
    CHECK(rc == MYDB_OK && affected(0), "full scan, no match -> 0 rows");
    CHECK(count_of("SELECT COUNT(*) FROM t;") == 3000, "nothing deleted");
    sql("DROP TABLE e;");
}

static void test_predicates(void)
{
    printf("\n[BETWEEN, IN, OR, NOT, mixed columns]\n");
    load_t();

    int rc = sql("DELETE FROM t WHERE id BETWEEN 100 AND 199;");
    CHECK(rc == MYDB_OK && affected(100), "BETWEEN 100 AND 199 -> 100 rows");
    rc = sql("DELETE FROM t WHERE id IN (1, 2, 3, 500, 2999, 4000);");
    CHECK(rc == MYDB_OK && affected(5), "IN with one missing key -> 5 rows");
    /* PK range OR a non-PK column: a full scan */
    rc = sql("DELETE FROM t WHERE id > 2900 OR grp = 0;");
    /* 2901..3000 without 2999 (99) + grp 0 without 100..190 and 500 (289)
     * - grp 0 above 2900 (10) */
    long want = 99 + 289 - 10;
    CHECK(rc == MYDB_OK && affected(want), "PK range OR grp = 0 -> 378 rows");
    /* PK range AND another column: only rows matching both */
    rc = sql("DELETE FROM t WHERE id < 1000 AND tag = 1;");
    long left_tag1 = count_of("SELECT COUNT(*) FROM t WHERE id < 1000 AND tag = 1;");
    CHECK(rc == MYDB_OK && left_tag1 == 0, "PK range AND tag = 1 -> none left");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE id >= 1000 AND tag = 1;") > 0,
          "tag = 1 rows outside the range kept");
    rc = sql("DELETE FROM t WHERE NOT (id < 2800);");
    CHECK(rc == MYDB_OK && count_of("SELECT COUNT(*) FROM t WHERE id >= 2800;") == 0,
          "NOT (id < 2800) -> none >= 2800 left");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE id = 2799;") == 1, "2799 kept");
}

static void test_index_value_on_many_pages(void)
{
    printf("\n[one index value spread over several index pages]\n");
    sql("DROP TABLE w;");
    sql("CREATE TABLE w (id INT PRIMARY KEY, half INT);");
    sql("CREATE INDEX ON w(half);");
    sql("BEGIN;");
    for (int i = 1; i <= 8000; i++) sqlf("INSERT INTO w VALUES (%d, %d);", i, i % 2);
    sql("COMMIT;");

    int rc = sql("DELETE FROM w WHERE half = 1;");
    CHECK(rc == MYDB_OK && affected(4000), "DELETE half = 1 -> 4000 rows");
    CHECK(count_of("SELECT COUNT(*) FROM w WHERE half = 1;") == 0, "none left");
    CHECK(count_of("SELECT COUNT(*) FROM w WHERE half = 0;") == 4000, "half = 0 complete");
    rc = sql("DELETE FROM w WHERE half > 0;");
    CHECK(rc == MYDB_OK && affected(0), "index range with nothing left -> 0 rows");
    rc = sql("DELETE FROM w WHERE half >= 0;");
    CHECK(rc == MYDB_OK && affected(4000), "index range over the rest -> 4000 rows");
    CHECK(count_of("SELECT COUNT(*) FROM w;") == 0, "table empty");
    sql("DROP TABLE w;");
}

static void test_null_column(void)
{
    printf("\n[NULLs in the WHERE column]\n");
    sql("DROP TABLE nl;");
    sql("CREATE TABLE nl (id INT PRIMARY KEY, k INT);");
    sql("CREATE INDEX ON nl(k);");
    sql("BEGIN;");
    for (int i = 1; i <= 2000; i++) {
        if (i % 3 == 0) sqlf("INSERT INTO nl VALUES (%d, NULL);", i);
        else            sqlf("INSERT INTO nl VALUES (%d, %d);", i, i % 2);
    }
    sql("COMMIT;");

    int rc = sql("DELETE FROM nl WHERE k IS NULL;");
    CHECK(rc == MYDB_OK && affected(666), "DELETE k IS NULL -> 666 rows");
    CHECK(count_of("SELECT COUNT(*) FROM nl WHERE k IS NULL;") == 0, "no NULLs left");
    rc = sql("DELETE FROM nl WHERE k = 0;");
    CHECK(rc == MYDB_OK && affected(667), "DELETE k = 0 -> 667 rows (NULLs were not 0)");
    CHECK(count_of("SELECT COUNT(*) FROM nl;") == 667, "667 left, all k = 1");
    sql("DROP TABLE nl;");
}

static void test_repeated_cycles(void)
{
    printf("\n[delete and re-insert, several rounds]\n");
    load_t();
    int ok = 1;
    for (int round = 0; round < 4; round++) {
        if (sql("DELETE FROM t WHERE id > 500;") != MYDB_OK || !affected(2500)) ok = 0;
        sql("BEGIN;");
        for (int i = 501; i <= 3000; i++)
            sqlf("INSERT INTO t VALUES (%d, %d, %d, %d);", i, i % 10, i % 7, i + 100000);
        sql("COMMIT;");
        if (count_of("SELECT COUNT(*) FROM t;") != 3000) ok = 0;
    }
    CHECK(ok, "4 rounds: 2500 deleted and re-inserted each time");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE grp = 3;") == 300, "index still right");
    int rc = sql("DELETE FROM t;");
    CHECK(rc == MYDB_OK && affected(3000), "then DELETE FROM t -> 3000 rows");
}

static void test_varchar_pk_sql(void)
{
    printf("\n[VARCHAR primary key]\n");
    sql("DROP TABLE vs;");
    sql("CREATE TABLE vs (name VARCHAR(60) PRIMARY KEY, n INT);");
    sql("BEGIN;");
    for (int i = 0; i < 3000; i++)
        sqlf("INSERT INTO vs VALUES ('user_%05d_xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx', %d);", i, i);
    sql("COMMIT;");

    int rc = sql("DELETE FROM vs WHERE name >= 'user_01000' AND name < 'user_02000';");
    CHECK(rc == MYDB_OK && affected(1000), "VARCHAR range -> 1000 rows");
    rc = sql("DELETE FROM vs WHERE name = 'user_00005_xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx';");
    CHECK(rc == MYDB_OK && affected(1), "VARCHAR point -> 1 row");
    rc = sql("DELETE FROM vs WHERE name = 'user_00006';");
    CHECK(rc == MYDB_OK && affected(0), "prefix of a key -> 0 rows");
    rc = sql("DELETE FROM vs WHERE n >= 2500;");
    CHECK(rc == MYDB_OK && affected(500), "full scan on n -> 500 rows");
    CHECK(count_of("SELECT COUNT(*) FROM vs;") == 1499, "1499 left");
    sql("DROP TABLE vs;");
}

static void test_survives_restart(void)
{
    printf("\n[deletes survive a restart]\n");
    load_t();
    sql("DELETE FROM t WHERE id > 1000;");
    sql("DELETE FROM t WHERE grp = 4;");

    engine_close(&g_eng);
    int rc = engine_start(TEST_ROOT, TEST_USER, TEST_PASS, &g_eng);
    CHECK(rc == MYDB_OK, "engine restarted");
    sql("USE ddb;");
    CHECK(count_of("SELECT COUNT(*) FROM t;") == 900, "900 rows after restart");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE id > 1000;") == 0, "range stays deleted");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE grp = 4;") == 0, "index delete stays deleted");
    CHECK(count_of("SELECT COUNT(*) FROM t WHERE grp = 5;") == 100, "index intact after restart");
}

static void test_fk_chain(void)
{
    printf("\n[FK: three-level cascade, indexed child columns]\n");
    sql("DROP TABLE g3;");
    sql("DROP TABLE g2;");
    sql("DROP TABLE g1;");
    sql("CREATE TABLE g1 (id INT PRIMARY KEY);");
    sql("CREATE TABLE g2 (id INT PRIMARY KEY, p INT, code INT UNIQUE, "
        "FOREIGN KEY (p) REFERENCES g1(id) ON DELETE CASCADE);");
    sql("CREATE INDEX ON g2(p);");
    sql("CREATE TABLE g3 (id INT PRIMARY KEY, p INT, "
        "FOREIGN KEY (p) REFERENCES g2(id) ON DELETE CASCADE);");
    sql("BEGIN;");
    for (int i = 1; i <= 4; i++) sqlf("INSERT INTO g1 VALUES (%d);", i);
    /* g2: 400 rows, parent = id % 4 + 1 (interleaved) */
    for (int i = 1; i <= 400; i++)
        sqlf("INSERT INTO g2 VALUES (%d, %d, %d);", i, i % 4 + 1, i + 5000);
    /* g3: 2 children per g2 row */
    for (int i = 1; i <= 800; i++)
        sqlf("INSERT INTO g3 VALUES (%d, %d);", i, (i + 1) / 2);
    sql("COMMIT;");

    int rc = sql("DELETE FROM g1 WHERE id = 2;");
    CHECK(rc == MYDB_OK && affected(1), "delete g1 row 2");
    CHECK(count_of("SELECT COUNT(*) FROM g2 WHERE p = 2;") == 0, "its 100 g2 children gone");
    CHECK(count_of("SELECT COUNT(*) FROM g2;") == 300, "other g2 rows kept");
    CHECK(count_of("SELECT COUNT(*) FROM g3;") == 600, "their 200 g3 grandchildren gone");

    /* the deleted g2 rows' UNIQUE codes are free again: index cleaned */
    rc = sql("INSERT INTO g2 VALUES (1001, 1, 5001);");
    CHECK(rc == MYDB_OK, "UNIQUE code of a cascaded row is free again");

    rc = sql("DELETE FROM g1 WHERE id >= 1;");
    CHECK(rc == MYDB_OK && affected(3), "range delete of the other 3 parents");
    CHECK(count_of("SELECT COUNT(*) FROM g2;") == 0 &&
          count_of("SELECT COUNT(*) FROM g3;") == 0, "whole chain empty");

    rc = sql("DELETE FROM g1 WHERE id = 9;");
    CHECK(rc == MYDB_OK && affected(0), "missing parent -> 0 rows");
    sql("DROP TABLE g3;");
    sql("DROP TABLE g2;");
    sql("DROP TABLE g1;");
}

static void test_fk_self_reference(void)
{
    printf("\n[FK referencing its own table]\n");
    sql("DROP TABLE emp;");
    int rc = sql("CREATE TABLE emp (id INT PRIMARY KEY, mgr INT, "
                 "FOREIGN KEY (mgr) REFERENCES emp(id) ON DELETE CASCADE);");
    if (rc != MYDB_OK) {
        printf("  SKIP: self-referencing FK not supported: %s\n", g_res);
        return;
    }
    /* 1 is the root; 2..50 report to 1; 51..300 report to 2..50 */
    sql("BEGIN;");
    sql("INSERT INTO emp VALUES (1, NULL);");
    for (int i = 2; i <= 50; i++)   sqlf("INSERT INTO emp VALUES (%d, 1);", i);
    for (int i = 51; i <= 300; i++) sqlf("INSERT INTO emp VALUES (%d, %d);", i, 2 + (i % 49));
    sql("COMMIT;");

    rc = sql("DELETE FROM emp WHERE id = 7;");
    CHECK(rc == MYDB_OK && affected(1), "delete one manager");
    CHECK(count_of("SELECT COUNT(*) FROM emp WHERE mgr = 7;") == 0, "its reports gone");
    long after_one = count_of("SELECT COUNT(*) FROM emp;");
    /* reports of 7: i in 51..300 with i % 49 == 5: 54, 103, 152, 201, 250, 299 */
    CHECK(after_one == 300 - 1 - 6, "300 - manager - its 6 reports");

    /* a range that includes rows a cascade removes first */
    rc = sql("DELETE FROM emp WHERE id <= 2;");
    CHECK(rc == MYDB_OK, "range over the root and a manager");
    CHECK(count_of("SELECT COUNT(*) FROM emp;") == 0, "everything cascaded away");
    sql("DROP TABLE emp;");
}

int main(void)
{
    printf("=== test_delete ===\n");

    rm_rf(TEST_ROOT);
    if (engine_bootstrap(TEST_ROOT, TEST_USER, TEST_PASS) != MYDB_OK) {
        printf("  FATAL: engine_bootstrap failed\n");
        return 1;
    }
    if (engine_start(TEST_ROOT, TEST_USER, TEST_PASS, &g_eng) != MYDB_OK) {
        printf("  FATAL: engine_start failed\n");
        return 1;
    }
    sql("CREATE DATABASE ddb;");
    sql("USE ddb;");

    test_pk_range();
    test_secondary_index();
    test_full_scan();
    test_whole_table();
    test_inside_transaction();
    test_point();
    test_fk_cascade();
    test_fk_restrict();
    test_empty_and_no_match();
    test_predicates();
    test_index_value_on_many_pages();
    test_null_column();
    test_repeated_cycles();
    test_varchar_pk_sql();
    test_fk_chain();
    test_fk_self_reference();
    test_survives_restart();

    engine_close(&g_eng);
    rm_rf(TEST_ROOT);

    printf("\n%d/%d tests passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
