/*
 * test_quota.cpp — the quota and num_pages follow the real file size
 * (review finding 4, 2026-12-01).
 *
 * pm_insert / pm_update count the table's pages before and after the
 * write and charge the difference to __catalog.mydb used_bytes and to
 * RelationEntry.num_pages in __schema.mydb. The count used to return 0
 * for a table not opened yet, so the first write after a restart charged
 * the whole file again. CREATE INDEX charged a fixed 1 page, however many
 * pages the backfill took.
 *
 * Every check compares a change in used_bytes or num_pages with the
 * change in the table file's real size, read with stat().
 *
 * CREATE TABLE writes page 0 only, with no root page (review finding 5,
 * step 2a): it charges nothing, and the first insert charges the root.
 *
 * Drives the full engine through engine_execute_sql(), like test_insert.
 */

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdarg>
#include <cstdint>
#include <sys/stat.h>

extern "C" {
#include "engine.h"
#include "common.h"
#include "partition.h"
#include "schema_file.h"
#include "page.h"
}

#define TEST_ROOT  "/tmp/mydb_test_quota"
#define TEST_USER  "root"
#define TEST_PASS  "pass"
#define TEST_DB    "qdb"

static int tests_run    = 0;
static int tests_passed = 0;
static EngineState g_eng;
static char g_res[8192];
static char g_part[512];       /* the root user's partition directory */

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

/* What is on disk right now. Every statement in this test runs in
 * autocommit (or ends with COMMIT), which flushes the catalog and the
 * schema page 0, so the files are up to date when this reads them. */
struct Snap {
    uint64_t used;        /* __catalog.mydb used_bytes */
    uint32_t num_pages;   /* RelationEntry.num_pages of the table */
    long     file_pages;  /* the table file's size / PAGE_SIZE */
};

static Snap snap(const char *table)
{
    Snap s = { 0, 0, -1 };
    char path[1024];

    Catalog cat;
    snprintf(path, sizeof(path), "%s/__catalog.mydb", g_part);
    if (cat_open(path, &cat) == MYDB_OK) {
        s.used = cat.header.used_bytes;
        cat_close(&cat);
    }

    SchemaFile sf;
    snprintf(path, sizeof(path), "%s/%s/__schema.mydb", g_part, TEST_DB);
    if (schema_open(path, &sf) == MYDB_OK) {
        RelationEntry *e = schema_find_relation_stat(&sf, table);
        if (e) s.num_pages = e->num_pages;
        schema_close(&sf);
    }

    struct stat st;
    snprintf(path, sizeof(path), "%s/%s/%s.mydb", g_part, TEST_DB, table);
    if (stat(path, &st) == 0) s.file_pages = (long)(st.st_size / PAGE_SIZE);
    return s;
}

/* The table's root page numbers as saved in __schema.mydb: the
 * clustered root, then the first secondary root (or INVALID_PAGE). */
static void saved_roots(const char *table, uint32_t *clustered, uint32_t *secondary)
{
    *clustered = *secondary = INVALID_PAGE;
    char path[1024];
    SchemaFile sf;
    snprintf(path, sizeof(path), "%s/%s/__schema.mydb", g_part, TEST_DB);
    if (schema_open(path, &sf) != MYDB_OK) return;
    RelationEntry *e = schema_find_relation_stat(&sf, table);
    RelationDef def;
    if (e && schema_load_relation_page(&sf, e->page_no, &def) == MYDB_OK) {
        *clustered = def.root_page_no;
        if (def.num_secondary_indexes > 0) *secondary = def.secondary_root_page_no[0];
    }
    schema_close(&sf);
}

/* Page type of the newest index's root, read straight from the table's
 * file on disk (not through the buffer pool): 0 means the page there is
 * still zeros, i.e. it was never written. -1 if it cannot be read. */
static int saved_index_root_type(const char *table)
{
    char path[1024];
    SchemaFile sf;
    uint32_t root = INVALID_PAGE;
    snprintf(path, sizeof(path), "%s/%s/__schema.mydb", g_part, TEST_DB);
    if (schema_open(path, &sf) != MYDB_OK) return -1;
    RelationEntry *e = schema_find_relation_stat(&sf, table);
    RelationDef def;
    if (e && schema_load_relation_page(&sf, e->page_no, &def) == MYDB_OK &&
        def.num_secondary_indexes > 0)
        root = def.secondary_root_page_no[def.num_secondary_indexes - 1];
    schema_close(&sf);
    if (root == INVALID_PAGE) return -1;

    snprintf(path, sizeof(path), "%s/%s/%s.mydb", g_part, TEST_DB, table);
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    static uint8_t page[PAGE_SIZE];
    int ok = fseek(f, (long)root * PAGE_SIZE, SEEK_SET) == 0 &&
             fread(page, 1, PAGE_SIZE, f) == PAGE_SIZE;
    fclose(f);
    if (!ok) return -1;
    PageHeader h;
    page_read_header(page, &h);
    return h.page_type;
}

/* used_bytes and num_pages moved by exactly as much as the file did */
static void check_follows_file(const Snap &a, const Snap &b, const char *what)
{
    long grew = b.file_pages - a.file_pages;
    char m[200];
    snprintf(m, sizeof(m), "%s: used_bytes +%lld bytes = file growth %ld pages",
             what, (long long)(b.used - a.used), grew);
    CHECK((int64_t)(b.used - a.used) == (int64_t)grew * PAGE_SIZE, m);
    snprintf(m, sizeof(m), "%s: num_pages +%ld = file growth %ld pages",
             what, (long)b.num_pages - (long)a.num_pages, grew);
    CHECK((long)b.num_pages - (long)a.num_pages == grew, m);
}

static void restart(void)
{
    engine_close(&g_eng);
    if (engine_start(TEST_ROOT, TEST_USER, TEST_PASS, &g_eng) != MYDB_OK)
        printf("  FATAL: engine_start failed on restart\n");
    sql("USE " TEST_DB ";");
}

/* t (id PK, v VARCHAR(100)), n rows in one transaction */
static void load_t(int n)
{
    sql("DROP TABLE t;");
    sql("CREATE TABLE t (id INT PRIMARY KEY, g INT, v VARCHAR(100));");
    sql("BEGIN;");
    for (int i = 1; i <= n; i++)
        sqlf("INSERT INTO t VALUES (%d, %d, 'row-%d-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx');",
             i, i % 7, i);
    sql("COMMIT;");
}

static void test_growth_in_one_session(void)
{
    printf("\n[growth in one session]\n");
    sql("DROP TABLE t;");
    sql("CREATE TABLE t (id INT PRIMARY KEY, g INT, v VARCHAR(100));");
    Snap a = snap("t");
    sql("BEGIN;");
    for (int i = 1; i <= 3000; i++)
        sqlf("INSERT INTO t VALUES (%d, %d, 'row-%d-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx');",
             i, i % 7, i);
    sql("COMMIT;");
    Snap b = snap("t");
    CHECK(b.file_pages > a.file_pages + 5, "3000 rows grew the file by several pages");
    check_follows_file(a, b, "3000 inserts");
}

static void test_first_write_after_restart(void)
{
    printf("\n[first write after a restart]\n");
    load_t(3000);
    restart();

    Snap a = snap("t");
    CHECK(sql("INSERT INTO t VALUES (100000, 1, 'one more');") == MYDB_OK,
          "insert one row after restart");
    Snap b = snap("t");
    CHECK(b.file_pages == a.file_pages, "one row did not grow the file");
    check_follows_file(a, b, "INSERT after restart");

    restart();
    a = snap("t");
    CHECK(sql("UPDATE t SET g = 99 WHERE id = 5;") == MYDB_OK,
          "update one row after restart");
    b = snap("t");
    check_follows_file(a, b, "UPDATE after restart");

    restart();
    a = snap("t");
    CHECK(sql("INSERT INTO t VALUES (5, 1, 'duplicate');") != MYDB_OK,
          "duplicate insert after restart fails");
    b = snap("t");
    check_follows_file(a, b, "failed INSERT after restart");
}

static void test_many_restarts(void)
{
    printf("\n[five restarts, one insert each]\n");
    load_t(2000);
    Snap a = snap("t");
    for (int k = 0; k < 5; k++) {
        restart();
        sqlf("INSERT INTO t VALUES (%d, 1, 'after restart');", 200000 + k);
    }
    Snap b = snap("t");
    check_follows_file(a, b, "five restarts");
}

static void test_growth_after_restart(void)
{
    printf("\n[a write that grows the file, right after a restart]\n");
    load_t(500);
    restart();
    Snap a = snap("t");
    sql("BEGIN;");
    for (int i = 1; i <= 2000; i++)
        sqlf("INSERT INTO t VALUES (%d, %d, 'more-%d-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx');",
             10000 + i, i % 7, i);
    sql("COMMIT;");
    Snap b = snap("t");
    CHECK(b.file_pages > a.file_pages + 5, "2000 rows grew the file by several pages");
    check_follows_file(a, b, "2000 inserts after restart");
}

static void test_create_index(void)
{
    printf("\n[CREATE INDEX on a big table]\n");
    load_t(3000);
    Snap a = snap("t");
    CHECK(sql("CREATE INDEX ON t(v);") == MYDB_OK, "CREATE INDEX on v");
    /* the commit wrote the index pages, not only the definition */
    CHECK(saved_index_root_type("t") == PAGE_TYPE_INTERNAL,
          "the index root is on disk (internal: the backfill split it)");
    Snap b = snap("t");
    CHECK(b.file_pages > a.file_pages + 1, "the backfill took more than one page");
    check_follows_file(a, b, "CREATE INDEX (same session)");

    restart();
    a = snap("t");
    CHECK(sql("CREATE INDEX ON t(g);") == MYDB_OK, "CREATE INDEX on g, first statement after restart");
    b = snap("t");
    check_follows_file(a, b, "CREATE INDEX after restart");

    /* an empty table: only the new root page */
    sql("DROP TABLE e;");
    sql("CREATE TABLE e (id INT PRIMARY KEY, x INT);");
    a = snap("e");
    CHECK(sql("CREATE INDEX ON e(x);") == MYDB_OK, "CREATE INDEX on an empty table");
    CHECK(saved_index_root_type("e") == PAGE_TYPE_INDEX,
          "empty table: the index root is on disk (an empty index leaf)");
    b = snap("e");
    CHECK(b.file_pages == a.file_pages + 1, "empty table: one root page");
    check_follows_file(a, b, "CREATE INDEX, empty table");
}

static void test_create_table(void)
{
    printf("\n[CREATE TABLE: page 0 + an empty root per tree, charged at create]\n");
    sql("DROP TABLE c;");
    Snap a = snap("c");   /* no table yet: the catalog only */
    CHECK(sql("CREATE TABLE c (id INT PRIMARY KEY, a INT UNIQUE, v VARCHAR(100));") == MYDB_OK,
          "CREATE TABLE with a UNIQUE column");
    Snap b = snap("c");
    CHECK(b.file_pages == 3, "the new file is page 0 + two roots (clustered + UNIQUE)");
    CHECK((int64_t)(b.used - a.used) == 2 * PAGE_SIZE, "CREATE TABLE charges the two roots, not page 0");
    CHECK(b.num_pages == 2, "num_pages counts the two roots");

    a = b;
    CHECK(sql("INSERT INTO c VALUES (1, 1, 'x');") == MYDB_OK, "first insert");
    b = snap("c");
    CHECK(b.file_pages == 3, "first insert goes into the roots: the file does not grow");
    check_follows_file(a, b, "first insert");

    /* Both roots split (several times); their page numbers stay the ones
     * CREATE TABLE saved, also after a restart. */
    uint32_t c0, s0, c1, s1;
    saved_roots("c", &c0, &s0);
    for (int i = 2; i <= 3000; i++)
        sqlf("INSERT INTO c VALUES (%d, %d, 'xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx');", i, i);
    restart();
    saved_roots("c", &c1, &s1);
    CHECK(c0 != INVALID_PAGE && s0 != INVALID_PAGE, "CREATE TABLE saved both roots");
    CHECK(c1 == c0 && s1 == s0, "after 3000 inserts and a restart the saved roots are unchanged");
    CHECK(snap("c").file_pages > 10, "the trees grew past their roots");
}

int main(void)
{
    printf("=== test_quota ===\n");

    rm_rf(TEST_ROOT);
    if (engine_bootstrap(TEST_ROOT, TEST_USER, TEST_PASS) != MYDB_OK) {
        printf("  FATAL: engine_bootstrap failed\n");
        return 1;
    }
    if (engine_start(TEST_ROOT, TEST_USER, TEST_PASS, &g_eng) != MYDB_OK) {
        printf("  FATAL: engine_start failed\n");
        return 1;
    }
    sql("CREATE DATABASE " TEST_DB ";");
    sql("USE " TEST_DB ";");

    /* the partition directory is the one holding the new schema */
    snprintf(g_part, sizeof(g_part), "%s/root", TEST_ROOT);
    {
        char probe[600];
        struct stat st;
        snprintf(probe, sizeof(probe), "%s/" TEST_DB "/__schema.mydb", g_part);
        if (stat(probe, &st) != 0) {
            printf("  FATAL: no schema file at %s\n", probe);
            return 1;
        }
    }

    test_growth_in_one_session();
    test_first_write_after_restart();
    test_many_restarts();
    test_growth_after_restart();
    test_create_index();
    test_create_table();

    engine_close(&g_eng);
    rm_rf(TEST_ROOT);

    printf("\n%d/%d tests passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
