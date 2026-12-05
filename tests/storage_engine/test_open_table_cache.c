/*
 * The open-table cache (review findings 5 and 6, 2026-12-04).
 *
 * The cache has MAX_TABLES entries. When they are all in use, opening
 * another table closes the least recently used one that has no open
 * cursor. Closing an entry does not touch the buffer pool: the table's
 * pages, dirty or not, stay there and are written by the commit,
 * eviction or shutdown, and its file stays in the files hash.
 *
 * These tests use more tables than the cache holds and check that:
 *   - every table can still be read and written;
 *   - a table with an open cursor is never closed under it;
 *   - a closed table's dirty pages reach the disk at shutdown;
 *   - DROP TABLE of a closed table drops its pages from the pool.
 *
 * Every table is t<n> (id INT PK, code INT UNIQUE), table_id n.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdalign.h>
#include <unistd.h>
#include <sys/stat.h>

#include "storage.h"

#define PART_DIR    "/tmp/mydb_test_open_table_cache"
#define SCHEMA      "s"
#define SCHEMA_DIR  PART_DIR "/" SCHEMA

#define N_TABLES    (MAX_TABLES + 6)
#define N_ROWS      300

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

static RelationDef rels[N_TABLES + 1];   /* rels[n] is t<n>; 0 unused */

static void rm_rf(void)
{
    (void)!system("rm -rf '" PART_DIR "'");
}

static RelationDef make_table(int n)
{
    RelationDef r;
    memset(&r, 0, sizeof(r));
    snprintf(r.relation_name, MAX_TABLE_NAME, "t%d", n);
    strncpy(r.owner_schema, SCHEMA, sizeof(r.owner_schema) - 1);
    r.table_id = (uint32_t)n;   /* ids start at 1; 0 marks an empty hash slot */
    r.num_columns = 2;
    strncpy(r.columns[0].name, "id", MAX_COLUMN_NAME - 1);
    r.columns[0].type           = TYPE_INT;
    r.columns[0].is_primary_key = 1;
    r.columns[0].is_not_null    = 1;
    strncpy(r.columns[1].name, "code", MAX_COLUMN_NAME - 1);
    r.columns[1].type      = TYPE_INT;
    r.columns[1].is_unique = 1;
    r.pk_col_idx = 0;
    r.num_secondary_indexes = 1;
    r.secondary_col_idx[0]  = 1;
    return r;
}

static Value int_val(int x)
{
    Value v;
    memset(&v, 0, sizeof(v));
    v.type = TYPE_INT;
    v.v.int_val = x;
    return v;
}

static int insert_row(StorageEngine *se, RelationDef *rel, int id)
{
    Row row;
    memset(&row, 0, sizeof(row));
    row.num_cols = 2;
    row.cols[0] = int_val(id);
    row.cols[1] = int_val(1000000 * (int)rel->table_id + id);
    RID rid;
    return storage_insert(se, rel, &row, 1, &rid);
}

/* rows 1..n */
static int load(StorageEngine *se, RelationDef *rel, int n)
{
    for (int i = 1; i <= n; i++)
        if (insert_row(se, rel, i) != MYDB_OK) return 0;
    return 1;
}

static long count_rows(StorageEngine *se, RelationDef *rel)
{
    Cursor *c = storage_scan(se, rel);
    if (!c) return -1;
    long n = 0;
    while (cursor_next(c)) n++;
    cursor_close(c);
    return n;
}

/* Every row of rel is there, by PK and by the UNIQUE index. */
static int table_ok(StorageEngine *se, RelationDef *rel, int n)
{
    if (count_rows(se, rel) != n) return 0;
    for (int i = 1; i <= n; i += 37) {
        Value k = int_val(i);
        if (!storage_get_by_pk(se, rel, &k)) return 0;
        Value c = int_val(1000000 * (int)rel->table_id + i);
        if (!storage_get_by_index(se, rel, 1, &c)) return 0;
    }
    return 1;
}

static OpenTable *find_open(StorageEngine *se, int table_id)
{
    for (int i = 0; i < MAX_TABLES; i++)
        if (se->open.entries[i].is_open &&
            se->open.entries[i].id == table_id)
            return &se->open.entries[i];
    return NULL;
}

static StorageEngine *start_engine(void)
{
    StorageEngine *se = aligned_alloc(alignof(StorageEngine), sizeof(StorageEngine));
    if (!se) return NULL;
    storage_init(se);
    storage_set_context(se, PART_DIR);
    return se;
}

static int stop_engine(StorageEngine *se)
{
    int rc = storage_shutdown(se);
    free(se);
    return rc;
}

/* A fresh partition with tables t1 .. t<N_TABLES>, each with N_ROWS rows. */
static StorageEngine *make_tables(void)
{
    rm_rf();
    mkdir(PART_DIR, 0755);
    mkdir(SCHEMA_DIR, 0755);
    StorageEngine *se = start_engine();
    if (!se) return NULL;
    for (int n = 1; n <= N_TABLES; n++) {
        rels[n] = make_table(n);
        if (storage_create_table(se, &rels[n]) != MYDB_OK) return se;
        if (!load(se, &rels[n], N_ROWS)) return se;
    }
    return se;
}

/* ------------------------------------------------------------------ */
/*  Tests                                                              */
/* ------------------------------------------------------------------ */

static void test_more_tables_than_entries(void)
{
    printf("\n[more tables than the cache holds]\n");
    StorageEngine *se = make_tables();

    int all_ok = 1;
    for (int n = 1; n <= N_TABLES; n++)
        if (!table_ok(se, &rels[n], N_ROWS)) all_ok = 0;
    CHECK(all_ok, "every table: all rows by scan, PK and UNIQUE index");
    CHECK(se->open.num_open == MAX_TABLES, "the cache is full, not over");
    CHECK(find_open(se, 1) == NULL, "t1, used least recently, was closed");
    CHECK(find_open(se, N_TABLES) != NULL, "the last table used is open");

    /* writes to a table that was closed and opened again */
    CHECK(insert_row(se, &rels[1], N_ROWS + 1) == MYDB_OK &&
          table_ok(se, &rels[1], N_ROWS + 1), "t1 opened again takes an insert");

    CHECK(stop_engine(se) == MYDB_OK, "shutdown writes every page");
    rm_rf();
}

static void test_cursor_keeps_its_table(void)
{
    printf("\n[an open cursor keeps its table open]\n");
    StorageEngine *se = make_tables();

    Cursor *c = storage_scan(se, &rels[1]);
    long n = 0;
    for (int i = 0; i < 10 && cursor_next(c); i++) n++;
    OpenTable *ot = find_open(se, 1);
    CHECK(ot && ot->n_cursors == 1, "t1 counts one cursor");

    /* use every other table, so t1 is the least recently used */
    for (int t = 2; t <= N_TABLES; t++)
        insert_row(se, &rels[t], N_ROWS + 1);
    CHECK(find_open(se, 1) == ot, "t1 stays open while its cursor is");

    while (cursor_next(c)) n++;
    CHECK(n == N_ROWS, "the cursor reads all of t1 after the others were used");
    cursor_close(c);
    CHECK(ot->n_cursors == 0, "closing the cursor counts it off");

    /* a cursor on every entry: no table can be closed for a new one */
    Cursor *cs[MAX_TABLES];
    for (int t = 1; t <= MAX_TABLES; t++)
        cs[t - 1] = storage_scan(se, &rels[t]);
    CHECK(storage_scan(se, &rels[MAX_TABLES + 1]) == NULL,
          "every entry has a cursor: another table cannot be opened");
    for (int t = 0; t < MAX_TABLES; t++)
        cursor_close(cs[t]);
    CHECK(count_rows(se, &rels[MAX_TABLES + 1]) == N_ROWS + 1,
          "after the cursors close it can");

    stop_engine(se);
    rm_rf();
}

static void test_closed_table_reaches_disk(void)
{
    printf("\n[a closed table's pages reach the disk]\n");
    StorageEngine *se = make_tables();

    /* t1 was closed with its dirty pages still in the pool */
    CHECK(find_open(se, 1) == NULL, "t1 is closed");
    CHECK(stop_engine(se) == MYDB_OK, "shutdown writes every page");

    se = start_engine();
    int all_ok = 1;
    for (int n = 1; n <= N_TABLES; n++)
        if (!table_ok(se, &rels[n], N_ROWS)) all_ok = 0;
    CHECK(all_ok, "after a restart every table has all its rows");

    stop_engine(se);
    rm_rf();
}

static void test_drop_closed_table(void)
{
    printf("\n[DROP TABLE of a closed table]\n");
    StorageEngine *se = make_tables();

    CHECK(find_open(se, 1) == NULL, "t1 is closed");
    CHECK(storage_drop_table(se, 1, SCHEMA, "t1") == MYDB_OK, "t1 dropped");
    CHECK(access(SCHEMA_DIR "/t1.mydb", F_OK) != 0, "its file is gone");

    /* t1's dirty pages left the pool with it: none is left to write to
     * a file that no longer exists */
    CHECK(stop_engine(se) == MYDB_OK, "shutdown has no page of t1 to write");

    /* the same id and name again: no page of the old t1 may show up */
    se = start_engine();
    rels[1] = make_table(1);
    CHECK(storage_create_table(se, &rels[1]) == MYDB_OK, "t1 created again");
    CHECK(count_rows(se, &rels[1]) == 0, "the new t1 is empty");
    CHECK(load(se, &rels[1], 50) && table_ok(se, &rels[1], 50),
          "the new t1 takes rows");

    CHECK(stop_engine(se) == MYDB_OK, "shutdown writes every page");
    se = start_engine();
    CHECK(table_ok(se, &rels[1], 50), "after a restart the new t1 has its rows");

    stop_engine(se);
    rm_rf();
}

int main(void)
{
    printf("=== test_open_table_cache ===\n");

    test_more_tables_than_entries();
    test_cursor_keeps_its_table();
    test_closed_table_reaches_disk();
    test_drop_closed_table();

    printf("\n%d/%d tests passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
