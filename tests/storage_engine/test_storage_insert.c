/*
 * storage_insert: a duplicate leaves nothing behind (review finding 2,
 * 2026-12-01).
 *
 * Each btree_insert checks only its own tree. storage_insert used to
 * insert the row into the clustered tree first and the index entries
 * after, so a duplicate found by a UNIQUE index came too late: the call
 * failed but the row (and the entries of the indexes before) stayed.
 * Now every tree is checked before any is changed.
 *
 * Table t (id INT PK, a INT UNIQUE, b INT UNIQUE, g INT indexed).
 * Index order: a, g, b, so a duplicate in b comes after two indexes
 * that would already have taken an entry.
 *
 * Also: the unused bytes of a VARCHAR column are written as zeros, not
 * as leftover stack memory (review finding 9). Table v (id INT PK,
 * name VARCHAR(150)).
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdalign.h>
#include <unistd.h>
#include <sys/stat.h>

#include "storage.h"
#include "page.h"

#define PART_DIR    "/tmp/mydb_test_storage_insert"
#define SCHEMA      "s"
#define SCHEMA_DIR  PART_DIR "/" SCHEMA

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

#define C_ID 0
#define C_A  1
#define C_B  2
#define C_G  3

static RelationDef make_t(void)
{
    RelationDef r;
    memset(&r, 0, sizeof(r));
    strncpy(r.relation_name, "t", MAX_TABLE_NAME - 1);
    strncpy(r.owner_schema, SCHEMA, sizeof(r.owner_schema) - 1);
    r.table_id = 1;   /* ids start at 1; 0 marks an empty hash slot */
    r.num_columns = 4;
    const char *names[4] = { "id", "a", "b", "g" };
    for (int i = 0; i < 4; i++) {
        strncpy(r.columns[i].name, names[i], MAX_COLUMN_NAME - 1);
        r.columns[i].type = TYPE_INT;
    }
    r.columns[C_ID].is_primary_key = 1;
    r.columns[C_ID].is_not_null    = 1;
    r.columns[C_A].is_unique = 1;
    r.columns[C_B].is_unique = 1;
    r.pk_col_idx = C_ID;
    r.num_secondary_indexes = 3;
    r.secondary_col_idx[0] = C_A;
    r.secondary_col_idx[1] = C_G;
    r.secondary_col_idx[2] = C_B;
    return r;
}

static Value iv(int x)
{
    Value v;
    memset(&v, 0, sizeof(v));
    v.type = TYPE_INT;
    v.v.int_val = x;
    return v;
}

#define NUL (-999999)   /* stands for NULL in ins() */

static int ins(StorageEngine *se, RelationDef *rel, int id, int a, int b, int g)
{
    Row row;
    memset(&row, 0, sizeof(row));
    row.num_cols = 4;
    int vals[4] = { id, a, b, g };
    for (int i = 0; i < 4; i++) {
        row.cols[i] = iv(vals[i]);
        if (vals[i] == NUL) row.cols[i].is_null = 1;
    }
    RID rid;
    return storage_insert(se, rel, &row, 1, &rid);
}

static long count_rows(StorageEngine *se, RelationDef *rel)
{
    Cursor *c = storage_scan(se, rel);
    long n = 0;
    while (cursor_next(c)) n++;
    cursor_close(c);
    return n;
}

/* id of the row an index lookup returns for column ci == value, or -1 */
static int id_by(StorageEngine *se, RelationDef *rel, int ci, int value)
{
    Value k = iv(value);
    Row *r = storage_get_by_index(se, rel, ci, &k);
    return r ? r->cols[C_ID].v.int_val : -1;
}

/* entries the index scan returns for column ci == value */
static long count_by(StorageEngine *se, RelationDef *rel, int ci, int value)
{
    Value lo = iv(value);
    Cursor *c = storage_scan_by_index(se, rel, ci, &lo);
    long n = 0;
    Row *r;
    while ((r = cursor_next(c)) != NULL && r->cols[ci].v.int_val == value) n++;
    cursor_close(c);
    return n;
}

static int exists(StorageEngine *se, RelationDef *rel, int id)
{
    Value k = iv(id);
    return storage_get_by_pk(se, rel, &k) != NULL;
}

static StorageEngine *open_engine(RelationDef *rel)
{
    (void)!system("rm -rf '" PART_DIR "'");
    mkdir(PART_DIR, 0755);
    mkdir(SCHEMA_DIR, 0755);
    StorageEngine *se = aligned_alloc(alignof(StorageEngine), sizeof(StorageEngine));
    if (!se) return NULL;
    storage_init(se);
    storage_set_context(se, PART_DIR);
    *rel = make_t();
    if (storage_create_table(se, rel) != MYDB_OK) { free(se); return NULL; }
    return se;
}

static void close_engine(StorageEngine *se)
{
    storage_shutdown(se);
    free(se);
    (void)!system("rm -rf '" PART_DIR "'");
}

static void test_duplicates_leave_nothing(int nrows)
{
    printf("\n[duplicates leave nothing behind, %d rows]\n", nrows);
    RelationDef rel;
    StorageEngine *se = open_engine(&rel);
    CHECK(se != NULL, "create t");

    /* id i, a = 1000000 + i, b = 2000000 + i, g = i % 5 */
    int ok = 1;
    for (int i = 1; i <= nrows; i++)
        if (ins(se, &rel, i, 1000000 + i, 2000000 + i, i % 5) != MYDB_OK) ok = 0;
    CHECK(ok, "rows loaded");
    long g3 = count_by(se, &rel, C_G, 3);

    int mid = nrows / 2, nid = nrows + 1;

    /* duplicate in a (the first index) */
    CHECK(ins(se, &rel, nid, 1000000 + mid, 7000001, 3) == MYDB_ERR_DUPLICATE,
          "duplicate a -> DUPLICATE");
    CHECK(!exists(se, &rel, nid), "row not in the table");
    CHECK(id_by(se, &rel, C_B, 7000001) == -1, "no b entry for it");
    CHECK(count_by(se, &rel, C_G, 3) == g3, "no g entry for it");
    CHECK(id_by(se, &rel, C_A, 1000000 + mid) == mid, "a entry still points at the old row");

    /* duplicate in b (the last index): a and g come first and pass */
    CHECK(ins(se, &rel, nid, 7000002, 2000000 + mid, 3) == MYDB_ERR_DUPLICATE,
          "duplicate b after a and g passed -> DUPLICATE");
    CHECK(!exists(se, &rel, nid), "row not in the table");
    CHECK(id_by(se, &rel, C_A, 7000002) == -1, "no a entry left behind");
    CHECK(count_by(se, &rel, C_G, 3) == g3, "no g entry left behind");
    CHECK(id_by(se, &rel, C_B, 2000000 + mid) == mid, "b entry still points at the old row");

    /* PK duplicate with new a, b values */
    CHECK(ins(se, &rel, mid, 7000003, 7000004, 3) == MYDB_ERR_DUPLICATE,
          "duplicate PK -> DUPLICATE");
    CHECK(id_by(se, &rel, C_A, 7000003) == -1 && id_by(se, &rel, C_B, 7000004) == -1,
          "no a or b entry for it");
    Value k = iv(mid);
    Row *r = storage_get_by_pk(se, &rel, &k);
    CHECK(r && r->cols[C_A].v.int_val == 1000000 + mid && r->cols[C_B].v.int_val == 2000000 + mid,
          "the existing row is unchanged");

    /* every failed value is free: the same id and values go in */
    CHECK(ins(se, &rel, nid, 7000001, 7000002, 3) == MYDB_OK,
          "the new id with fresh a, b inserts");
    CHECK(id_by(se, &rel, C_A, 7000001) == nid && id_by(se, &rel, C_B, 7000002) == nid,
          "its a and b entries point at it");
    CHECK(count_by(se, &rel, C_G, 3) == g3 + 1, "one g entry added");
    CHECK(count_rows(se, &rel) == nrows + 1, "one row added in all");
    close_engine(se);
}

static void test_nulls(void)
{
    printf("\n[NULL in a UNIQUE column is never a duplicate]\n");
    RelationDef rel;
    StorageEngine *se = open_engine(&rel);
    CHECK(ins(se, &rel, 1, NUL, 5, 0) == MYDB_OK, "a NULL");
    CHECK(ins(se, &rel, 2, NUL, 6, 0) == MYDB_OK, "a second NULL in a");
    CHECK(ins(se, &rel, 3, 0, NUL, 0) == MYDB_OK, "a = 0 (a NULL encodes as 0)");
    CHECK(ins(se, &rel, 4, 0, 7, 0) == MYDB_ERR_DUPLICATE, "a second a = 0 -> DUPLICATE");
    CHECK(!exists(se, &rel, 4) && id_by(se, &rel, C_B, 7) == -1, "and nothing left behind");
    CHECK(ins(se, &rel, 5, NUL, 5, 0) == MYDB_ERR_DUPLICATE, "NULL a but duplicate b -> DUPLICATE");
    CHECK(!exists(se, &rel, 5), "row 5 not in the table");
    CHECK(count_rows(se, &rel) == 3, "3 rows");
    close_engine(se);
}

static void test_many_failures(void)
{
    printf("\n[many failed inserts in a row]\n");
    RelationDef rel;
    StorageEngine *se = open_engine(&rel);
    for (int i = 1; i <= 500; i++) ins(se, &rel, i, i, -i, i % 3);
    int all_dup = 1;
    /* new ids, each with a taken a or b */
    for (int i = 1; i <= 500; i++) {
        int rc = (i % 2) ? ins(se, &rel, 1000 + i, i, 9000 + i, 1)
                         : ins(se, &rel, 1000 + i, 9000 + i, -i, 1);
        if (rc != MYDB_ERR_DUPLICATE) all_dup = 0;
    }
    CHECK(all_dup, "500 inserts with a taken a or b -> all DUPLICATE");
    CHECK(count_rows(se, &rel) == 500, "still 500 rows");
    CHECK(count_by(se, &rel, C_G, 1) == 167, "g index unchanged (167 rows with g = 1)");
    int none = 1;
    for (int i = 1; i <= 500; i++)
        if (id_by(se, &rel, C_A, 9000 + i) != -1 || id_by(se, &rel, C_B, 9000 + i) != -1) none = 0;
    CHECK(none, "no a or b entry from any failed insert");
    close_engine(se);
}

/* Fill a large part of the stack with 0xAA, so the buffers the next
 * call puts there start with non-zero bytes. */
static __attribute__((noinline)) void dirty_stack(void)
{
    volatile uint8_t junk[256 * 1024];
    for (size_t i = 0; i < sizeof(junk); i++) junk[i] = 0xAA;
}

static void test_varchar_padding_is_zero(void)
{
    printf("\n[VARCHAR padding is zeros]\n");
    (void)!system("rm -rf '" PART_DIR "'");
    mkdir(PART_DIR, 0755);
    mkdir(SCHEMA_DIR, 0755);
    StorageEngine *se = aligned_alloc(alignof(StorageEngine), sizeof(StorageEngine));
    if (!se) { CHECK(0, "engine"); return; }
    storage_init(se);
    storage_set_context(se, PART_DIR);

    RelationDef rel;
    memset(&rel, 0, sizeof(rel));
    strncpy(rel.relation_name, "v", MAX_TABLE_NAME - 1);
    strncpy(rel.owner_schema, SCHEMA, sizeof(rel.owner_schema) - 1);
    rel.table_id = 2;
    rel.num_columns = 2;
    strncpy(rel.columns[0].name, "id", MAX_COLUMN_NAME - 1);
    rel.columns[0].type           = TYPE_INT;
    rel.columns[0].is_primary_key = 1;
    rel.columns[0].is_not_null    = 1;
    strncpy(rel.columns[1].name, "name", MAX_COLUMN_NAME - 1);
    rel.columns[1].type    = TYPE_VARCHAR;
    rel.columns[1].max_len = 150;
    rel.pk_col_idx = 0;
    CHECK(storage_create_table(se, &rel) == MYDB_OK, "create v");

    Row row;
    memset(&row, 0, sizeof(row));
    row.num_cols = 2;
    row.cols[0] = iv(1);
    row.cols[1].type = TYPE_VARCHAR;
    row.cols[1].v.varchar_val.len = 3;
    memcpy(row.cols[1].v.varchar_val.data, "ali", 3);
    RID rid;
    dirty_stack();
    CHECK(storage_insert(se, &rel, &row, 1, &rid) == MYDB_OK, "insert (1, 'ali')");

    /* The raw record: [klen:2BE][key][vlen:2BE][value]; the value is
     * DB_TRX_ID (6) + DB_ROLL_PTR (7) + null bitmap (4) + id (4), then
     * name: [len:2][150 bytes]. */
    Value k = iv(1);
    Row *got = storage_get_by_pk(se, &rel, &k);
    CHECK(got && got->cols[1].v.varchar_val.len == 3 &&
          memcmp(got->cols[1].v.varchar_val.data, "ali", 3) == 0, "the row reads back");

    int zeros = 0;
    int fi_page = -1;
    uint8_t *page = got ? bp_fetch_page(&se->bp, (int)rel.table_id, got->rid.page_no,
                                        BP_LATCH_S, BP_FETCH_READ, &fi_page) : NULL;
    if (page) {
        uint16_t off, sz;
        if (page_get_record(page, got->rid.slot_no, &off, &sz) == MYDB_OK) {
            const uint8_t *rec  = page + off;
            uint16_t       klen = (uint16_t)((rec[0] << 8) | rec[1]);
            const uint8_t *name = rec + 2 + klen + 2 + 6 + 7 + 4 + 4;
            zeros = (name + 2 + 150 == rec + sz);   /* name is the last column */
            for (int i = 2 + 3; i < 2 + 150; i++)
                if (name[i] != 0) zeros = 0;
        }
        bp_release_page(&se->bp, fi_page, BP_LATCH_S, 0);
    }
    CHECK(zeros, "the 147 bytes after 'ali' are all zeros");

    storage_shutdown(se);
    free(se);
    (void)!system("rm -rf '" PART_DIR "'");
}

int main(void)
{
    printf("=== test_storage_insert ===\n");
    test_duplicates_leave_nothing(10);      /* one page */
    test_duplicates_leave_nothing(5000);    /* several levels */
    test_nulls();
    test_many_failures();
    test_varchar_padding_is_zero();
    printf("\n%d/%d tests passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
