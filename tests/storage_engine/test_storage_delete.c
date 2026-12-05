/*
 * storage_delete: delete by PK, with the row's rid as a hint (review
 * finding 1, 2026-12-01).
 *
 * A rid (page, slot) goes stale when slots shift (a delete or insert on
 * its page) or the row moves (a split). storage_delete uses the rid only
 * if that slot is a clustered leaf slot still holding the PK, and
 * otherwise finds the row by a search. These tests feed it every kind of
 * stale or wrong rid and check that the right row, and only that row,
 * goes, with its secondary entries.
 *
 * Table t (id INT PK, code INT UNIQUE, grp INT, indexed, non-unique).
 * Table v (name VARCHAR(140) PK, n INT): long keys, so the tree gets
 * internal levels with few rows.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdalign.h>
#include <unistd.h>
#include <sys/stat.h>

#include "storage.h"
#include "btree.h"

#define PART_DIR    "/tmp/mydb_test_storage_delete"
#define SCHEMA      "s"
#define SCHEMA_DIR  PART_DIR "/" SCHEMA

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

static const RID NO_RID = { INVALID_PAGE, 0 };

static void rm_rf(void)
{
    (void)!system("rm -rf '" PART_DIR "'");
}

/* ------------------------------------------------------------------ */
/*  Table t                                                            */
/* ------------------------------------------------------------------ */

#define T_ID   0
#define T_CODE 1
#define T_GRP  2

static RelationDef make_t(void)
{
    RelationDef r;
    memset(&r, 0, sizeof(r));
    strncpy(r.relation_name, "t", MAX_TABLE_NAME - 1);
    strncpy(r.owner_schema, SCHEMA, sizeof(r.owner_schema) - 1);
    r.table_id = 1;   /* ids start at 1; 0 marks an empty hash slot */
    r.num_columns = 3;
    strncpy(r.columns[T_ID].name, "id", MAX_COLUMN_NAME - 1);
    r.columns[T_ID].type           = TYPE_INT;
    r.columns[T_ID].is_primary_key = 1;
    r.columns[T_ID].is_not_null    = 1;
    strncpy(r.columns[T_CODE].name, "code", MAX_COLUMN_NAME - 1);
    r.columns[T_CODE].type      = TYPE_INT;
    r.columns[T_CODE].is_unique = 1;
    strncpy(r.columns[T_GRP].name, "grp", MAX_COLUMN_NAME - 1);
    r.columns[T_GRP].type = TYPE_INT;
    r.pk_col_idx = T_ID;
    r.num_secondary_indexes = 2;
    r.secondary_col_idx[0]  = T_CODE;
    r.secondary_col_idx[1]  = T_GRP;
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

static Value null_int(void)
{
    Value v = int_val(0);
    v.is_null = 1;
    return v;
}

static int insert_t(StorageEngine *se, RelationDef *rel, Value id, Value code, Value grp)
{
    Row row;
    memset(&row, 0, sizeof(row));
    row.num_cols = 3;
    row.cols[T_ID] = id; row.cols[T_CODE] = code; row.cols[T_GRP] = grp;
    RID rid;
    return storage_insert(se, rel, &row, 1, &rid);
}

/* rows 1..n, code = 100000 + id, grp = id % groups */
static int load_t(StorageEngine *se, RelationDef *rel, int n, int groups)
{
    for (int i = 1; i <= n; i++)
        if (insert_t(se, rel, int_val(i), int_val(100000 + i), int_val(i % groups)) != MYDB_OK)
            return 0;
    return 1;
}

static int exists(StorageEngine *se, RelationDef *rel, int id)
{
    Value k = int_val(id);
    return storage_get_by_pk(se, rel, &k) != NULL;
}

static RID rid_of(StorageEngine *se, RelationDef *rel, int id)
{
    Value k = int_val(id);
    Row *r = storage_get_by_pk(se, rel, &k);
    return r ? r->rid : NO_RID;
}

static int del(StorageEngine *se, RelationDef *rel, int id, RID rid)
{
    Value k = int_val(id);
    return storage_delete(se, rel, &k, rid);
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

/* Rows the index scan returns for column ci == value. */
static long count_by_index(StorageEngine *se, RelationDef *rel, int ci, int value)
{
    Value lo = int_val(value);
    Cursor *c = storage_scan_by_index(se, rel, ci, &lo);
    if (!c) return -1;
    long n = 0;
    Row *r;
    while ((r = cursor_next(c)) != NULL && r->cols[ci].v.int_val == value) n++;
    cursor_close(c);
    return n;
}

/* id of the row the UNIQUE index gives for code, or -1 */
static int id_by_code(StorageEngine *se, RelationDef *rel, int code)
{
    Value k = int_val(code);
    Row *r = storage_get_by_index(se, rel, T_CODE, &k);
    return r ? r->cols[T_ID].v.int_val : -1;
}

/* Every row reachable by PK has its code entry, and the index holds
 * exactly as many grp entries as there are rows. */
static int indexes_match(StorageEngine *se, RelationDef *rel, int groups)
{
    long rows = count_rows(se, rel), in_grp = 0;
    for (int g = 0; g < groups; g++) in_grp += count_by_index(se, rel, T_GRP, g);
    if (in_grp != rows) return 0;

    Cursor *c = storage_scan(se, rel);
    Row *r;
    int ok = 1;
    int ids[20000], n = 0;
    while ((r = cursor_next(c)) != NULL && n < 20000)
        ids[n++] = r->cols[T_ID].v.int_val;
    cursor_close(c);
    for (int i = 0; i < n; i++)
        if (id_by_code(se, rel, 100000 + ids[i]) != ids[i]) { ok = 0; break; }
    return ok;
}

/* The open table with this table_id (the cache is keyed by id). */
static OpenTable *find_open(StorageEngine *se, int table_id)
{
    for (int i = 0; i < MAX_TABLES; i++)
        if (se->open.entries[i].is_open &&
            se->open.entries[i].id == table_id)
            return &se->open.entries[i];
    return NULL;
}

static StorageEngine *open_engine(void)
{
    rm_rf();
    mkdir(PART_DIR, 0755);
    mkdir(SCHEMA_DIR, 0755);
    StorageEngine *se = aligned_alloc(alignof(StorageEngine), sizeof(StorageEngine));
    if (!se) return NULL;
    storage_init(se);
    storage_set_context(se, PART_DIR);
    return se;
}

static void close_engine(StorageEngine *se)
{
    storage_shutdown(se);
    free(se);
    rm_rf();
}

/* ------------------------------------------------------------------ */
/*  Tests                                                              */
/* ------------------------------------------------------------------ */

static void test_valid_and_stale_rid(void)
{
    printf("\n[valid and stale rid on one page]\n");
    StorageEngine *se = open_engine();
    RelationDef rel = make_t();
    CHECK(storage_create_table(se, &rel) == MYDB_OK && load_t(se, &rel, 10, 3),
          "10 rows on one page");

    RID r3 = rid_of(se, &rel, 3), r4 = rid_of(se, &rel, 4);
    CHECK(del(se, &rel, 3, r3) == MYDB_OK, "delete 3 with its rid");
    /* 4 slid into 3's slot; r4 now points at row 5 */
    CHECK(del(se, &rel, 4, r4) == MYDB_OK, "delete 4 with its stale rid");
    CHECK(!exists(se, &rel, 3) && !exists(se, &rel, 4), "3 and 4 gone");
    CHECK(exists(se, &rel, 5), "5 kept (the stale rid pointed at it)");

    /* a rid that points at another live row: must not delete that row */
    RID r6 = rid_of(se, &rel, 6);
    CHECK(del(se, &rel, 7, r6) == MYDB_OK, "delete 7 with 6's rid");
    CHECK(exists(se, &rel, 6) && !exists(se, &rel, 7), "6 kept, 7 gone");

    /* rid past the last slot */
    RID past = rid_of(se, &rel, 10);
    past.slot_no = (uint16_t)(past.slot_no + 50);
    CHECK(del(se, &rel, 10, past) == MYDB_OK && !exists(se, &rel, 10),
          "rid past the last slot: search finds 10");

    CHECK(count_rows(se, &rel) == 6, "6 rows left");
    CHECK(indexes_match(se, &rel, 3), "both indexes match the rows");
    close_engine(se);
}

static void test_bad_rids(void)
{
    printf("\n[rids that are not clustered leaf slots]\n");
    StorageEngine *se = open_engine();
    RelationDef rel = make_t();
    /* code = 100000 + id; make the clustered tree several levels deep */
    CHECK(storage_create_table(se, &rel) == MYDB_OK && load_t(se, &rel, 5000, 7),
          "5000 rows");

    OpenTable *ot = find_open(se, (int)rel.table_id);
    CHECK(ot != NULL, "table is open");
    uint32_t croot = ot->clustered.root_page_no;
    uint32_t sroot = ot->secondary[0].root_page_no;
    printf("  (clustered root page %u, code index root page %u, %u pages)\n",
           croot, sroot, storage_table_page_count(se, &rel));

    RID r;
    r = NO_RID;
    CHECK(del(se, &rel, 100, r) == MYDB_OK && !exists(se, &rel, 100), "no rid: search");
    r.page_no = 0; r.slot_no = 0;
    CHECK(del(se, &rel, 101, r) == MYDB_OK && !exists(se, &rel, 101), "rid on page 0 (file header)");
    r.page_no = storage_table_page_count(se, &rel); r.slot_no = 0;
    CHECK(del(se, &rel, 102, r) == MYDB_OK && !exists(se, &rel, 102), "rid one past the last page");
    r.page_no = 0xFFFFFFF0u; r.slot_no = 3;
    CHECK(del(se, &rel, 103, r) == MYDB_OK && !exists(se, &rel, 103), "rid far past the end");
    r.page_no = croot; r.slot_no = 0;
    CHECK(del(se, &rel, 104, r) == MYDB_OK && !exists(se, &rel, 104), "rid on an internal page");
    r.page_no = sroot; r.slot_no = 0;
    CHECK(del(se, &rel, 105, r) == MYDB_OK && !exists(se, &rel, 105), "rid on a secondary index page");

    CHECK(count_rows(se, &rel) == 4994, "exactly 6 rows deleted");
    CHECK(indexes_match(se, &rel, 7), "indexes match after the bad rids");
    close_engine(se);
}

static void test_secondary_page_with_same_bytes(void)
{
    printf("\n[rid on a secondary leaf whose entry holds the same value]\n");
    StorageEngine *se = open_engine();
    RelationDef rel = make_t();
    CHECK(storage_create_table(se, &rel) == MYDB_OK, "create t");
    /* code == id, so the code index's first entry holds the value 1,
     * the same as PK 1. A rid on that slot must not count as row 1. */
    for (int i = 1; i <= 20; i++)
        insert_t(se, &rel, int_val(i), int_val(i), int_val(0));

    OpenTable *ot = find_open(se, (int)rel.table_id);
    RID r = { ot->secondary[0].root_page_no, 0 };
    Value k = int_val(1);
    CHECK(storage_delete(se, &rel, &k, r) == MYDB_OK, "delete 1 with a rid on the code index");
    CHECK(!exists(se, &rel, 1), "row 1 gone");
    Value c = int_val(1);
    CHECK(storage_get_by_index(se, &rel, T_CODE, &c) == NULL, "code 1 entry gone");
    c = int_val(2);
    Row *x = storage_get_by_index(se, &rel, T_CODE, &c);
    CHECK(x && x->cols[T_ID].v.int_val == 2, "code 2 entry intact");
    CHECK(count_rows(se, &rel) == 19, "19 rows");
    close_engine(se);
}

static void test_rid_after_split(void)
{
    printf("\n[rid taken before the row moved to another page]\n");
    StorageEngine *se = open_engine();
    RelationDef rel = make_t();
    CHECK(storage_create_table(se, &rel) == MYDB_OK, "create t");
    /* even ids first, then odd ids between them: the leaves fill and
     * split, so rows move to new pages after their rid was taken */
    for (int i = 2; i <= 4000; i += 2)
        insert_t(se, &rel, int_val(i), int_val(100000 + i), int_val(i % 5));
    RID before[4001];
    for (int i = 2; i <= 4000; i += 2) before[i] = rid_of(se, &rel, i);
    for (int i = 1; i <= 3999; i += 2)
        insert_t(se, &rel, int_val(i), int_val(100000 + i), int_val(i % 5));

    int moved = 0;
    for (int i = 2; i <= 4000; i += 2) {
        RID now = rid_of(se, &rel, i);
        if (now.page_no != before[i].page_no || now.slot_no != before[i].slot_no) moved++;
    }
    printf("  (%d of 2000 rows moved after their rid was taken)\n", moved);
    CHECK(moved > 1000, "most rows moved");

    int ok = 1;
    for (int i = 2; i <= 4000; i += 2)
        if (del(se, &rel, i, before[i]) != MYDB_OK) ok = 0;
    CHECK(ok, "every even row deleted with its old rid");
    CHECK(count_rows(se, &rel) == 2000, "2000 rows left");
    int odd_ok = 1;
    for (int i = 1; i <= 3999; i += 2) if (!exists(se, &rel, i)) { odd_ok = 0; break; }
    CHECK(odd_ok, "every odd row kept");
    CHECK(indexes_match(se, &rel, 5), "indexes match");
    close_engine(se);
}

static void test_missing_and_repeat(void)
{
    printf("\n[missing keys, repeat deletes, empty table]\n");
    StorageEngine *se = open_engine();
    RelationDef rel = make_t();
    CHECK(storage_create_table(se, &rel) == MYDB_OK, "create t");

    CHECK(del(se, &rel, 1, NO_RID) == MYDB_ERR_NOT_FOUND, "delete from an empty table: NOT_FOUND");
    load_t(se, &rel, 5, 2);
    RID r2 = rid_of(se, &rel, 2);
    CHECK(del(se, &rel, 2, r2) == MYDB_OK, "delete 2");
    CHECK(del(se, &rel, 2, r2) == MYDB_ERR_NOT_FOUND, "delete 2 again: NOT_FOUND");
    CHECK(del(se, &rel, 99, NO_RID) == MYDB_ERR_NOT_FOUND, "missing key above the range");
    CHECK(del(se, &rel, -5, NO_RID) == MYDB_ERR_NOT_FOUND, "missing key below the range");
    CHECK(count_rows(se, &rel) == 4, "4 rows");

    for (int i = 1; i <= 5; i++) del(se, &rel, i, NO_RID);
    CHECK(count_rows(se, &rel) == 0, "last row deleted: table empty");
    CHECK(id_by_code(se, &rel, 100001) == -1, "code index empty");
    CHECK(insert_t(se, &rel, int_val(1), int_val(100001), int_val(0)) == MYDB_OK,
          "insert into the emptied table");
    CHECK(exists(se, &rel, 1) && id_by_code(se, &rel, 100001) == 1, "row and entry back");
    close_engine(se);
}

static void test_nulls(void)
{
    printf("\n[NULLs in indexed columns]\n");
    StorageEngine *se = open_engine();
    RelationDef rel = make_t();
    CHECK(storage_create_table(se, &rel) == MYDB_OK, "create t");
    insert_t(se, &rel, int_val(1), int_val(0), int_val(0));
    insert_t(se, &rel, int_val(2), null_int(), null_int());
    insert_t(se, &rel, int_val(3), null_int(), int_val(0));

    CHECK(del(se, &rel, 2, rid_of(se, &rel, 2)) == MYDB_OK, "delete a row with NULL code and grp");
    CHECK(id_by_code(se, &rel, 0) == 1, "code 0 entry of row 1 kept");
    CHECK(count_by_index(se, &rel, T_GRP, 0) == 2, "grp 0 entries of rows 1 and 3 kept");
    CHECK(del(se, &rel, 3, rid_of(se, &rel, 3)) == MYDB_OK, "delete a row with NULL code only");
    CHECK(count_by_index(se, &rel, T_GRP, 0) == 1, "its grp entry gone, row 1's kept");
    close_engine(se);
}

static void test_page_emptied(void)
{
    printf("\n[every row of some leaves deleted]\n");
    StorageEngine *se = open_engine();
    RelationDef rel = make_t();
    CHECK(storage_create_table(se, &rel) == MYDB_OK && load_t(se, &rel, 6000, 4), "6000 rows");

    /* a block in the middle, deleted from the last to the first, with
     * rids taken before (as DELETE does) */
    RID rids[6001];
    for (int i = 2000; i <= 4000; i++) rids[i] = rid_of(se, &rel, i);
    int ok = 1;
    for (int i = 4000; i >= 2000; i--) if (del(se, &rel, i, rids[i]) != MYDB_OK) ok = 0;
    CHECK(ok, "2001 rows deleted in reverse order");
    CHECK(count_rows(se, &rel) == 6000 - 2001, "the rest remain");
    CHECK(exists(se, &rel, 1999) && exists(se, &rel, 4001), "neighbours of the block kept");

    Value lo = int_val(1990);
    Cursor *c = storage_scan_from(se, &rel, &lo);
    Row *r = cursor_next(c); int a = r ? r->cols[T_ID].v.int_val : -1;
    for (int i = 0; i < 9; i++) r = cursor_next(c);
    r = cursor_next(c); int b = r ? r->cols[T_ID].v.int_val : -1;
    cursor_close(c);
    CHECK(a == 1990 && b == 4001, "a scan steps over the emptied leaves");

    ok = 1;
    for (int i = 2000; i <= 4000; i += 3)
        if (insert_t(se, &rel, int_val(i), int_val(100000 + i), int_val(i % 4)) != MYDB_OK) ok = 0;
    CHECK(ok, "re-insert into the emptied key range");
    CHECK(indexes_match(se, &rel, 4), "indexes match");
    close_engine(se);
}

static void test_forward_order(void)
{
    printf("\n[rids used in forward order (all stale after the first)]\n");
    StorageEngine *se = open_engine();
    RelationDef rel = make_t();
    CHECK(storage_create_table(se, &rel) == MYDB_OK && load_t(se, &rel, 3000, 6), "3000 rows");
    RID rids[3001];
    for (int i = 1; i <= 3000; i++) rids[i] = rid_of(se, &rel, i);
    int ok = 1;
    for (int i = 1; i <= 3000; i += 2) if (del(se, &rel, i, rids[i]) != MYDB_OK) ok = 0;
    CHECK(ok, "every odd row deleted with stale rids");
    int even_ok = 1;
    for (int i = 2; i <= 3000; i += 2) if (!exists(se, &rel, i)) { even_ok = 0; break; }
    CHECK(even_ok && count_rows(se, &rel) == 1500, "every even row kept");
    CHECK(indexes_match(se, &rel, 6), "indexes match");
    close_engine(se);
}

static void test_dangling_index_entry(void)
{
    printf("\n[secondary scan over an entry whose row is gone]\n");
    StorageEngine *se = open_engine();
    RelationDef rel = make_t();
    CHECK(storage_create_table(se, &rel) == MYDB_OK && load_t(se, &rel, 30, 1),
          "30 rows, all grp 0");

    /* remove rows 10 and 11 from the clustered tree only, leaving their
     * grp entries: what a failed secondary delete would leave */
    OpenTable *ot = find_open(se, (int)rel.table_id);
    Value k10 = int_val(10), k11 = int_val(11);
    CHECK(btree_delete(&ot->clustered, &k10, NULL) == MYDB_OK &&
          btree_delete(&ot->clustered, &k11, NULL) == MYDB_OK,
          "rows 10, 11 removed from the clustered tree only");

    CHECK(count_by_index(se, &rel, T_GRP, 0) == 28,
          "index scan skips the 2 entries and returns the other 28");
    close_engine(se);
}

/* ------------------------------------------------------------------ */
/*  VARCHAR primary key                                                */
/* ------------------------------------------------------------------ */

#define V_ROWS 12000

static RelationDef make_v(void)
{
    RelationDef r;
    memset(&r, 0, sizeof(r));
    strncpy(r.relation_name, "v", MAX_TABLE_NAME - 1);
    strncpy(r.owner_schema, SCHEMA, sizeof(r.owner_schema) - 1);
    r.table_id = 2;
    r.num_columns = 2;
    strncpy(r.columns[0].name, "name", MAX_COLUMN_NAME - 1);
    r.columns[0].type           = TYPE_VARCHAR;
    r.columns[0].max_len        = 140;
    r.columns[0].is_primary_key = 1;
    r.columns[0].is_not_null    = 1;
    strncpy(r.columns[1].name, "n", MAX_COLUMN_NAME - 1);
    r.columns[1].type = TYPE_INT;
    r.pk_col_idx = 0;
    return r;
}

/* keys of different lengths that share long prefixes */
static Value vkey(int i)
{
    Value v;
    memset(&v, 0, sizeof(v));
    v.type = TYPE_VARCHAR;
    int pad = 40 + (i % 90);
    memset(v.v.varchar_val.data, 'k', (size_t)pad);
    int len = pad + snprintf(v.v.varchar_val.data + pad, sizeof(v.v.varchar_val.data) - (size_t)pad,
                             "%06d", i);
    v.v.varchar_val.len = (uint16_t)len;
    return v;
}

static void test_varchar_pk(void)
{
    printf("\n[VARCHAR primary key, deep tree]\n");
    StorageEngine *se = open_engine();
    RelationDef rel = make_v();
    CHECK(storage_create_table(se, &rel) == MYDB_OK, "create v");

    int ok = 1;
    for (int i = 0; i < V_ROWS; i++) {
        Row row;
        memset(&row, 0, sizeof(row));
        row.num_cols = 2;
        row.cols[0] = vkey(i);
        row.cols[1] = int_val(i);
        RID rid;
        if (storage_insert(se, &rel, &row, 1, &rid) != MYDB_OK) ok = 0;
    }
    CHECK(ok, "12000 rows with long keys");
    OpenTable *ot = find_open(se, (int)rel.table_id);
    uint8_t height = btree_compute_height(&ot->clustered);
    printf("  (tree height %u, %u pages)\n", height, storage_table_page_count(se, &rel));
    CHECK(height >= 3, "tree has a middle internal level");

    /* take every rid, delete every third row in forward order (stale rids) */
    static RID rids[V_ROWS];
    for (int i = 0; i < V_ROWS; i++) {
        Value k = vkey(i);
        Row *r = storage_get_by_pk(se, &rel, &k);
        rids[i] = r ? r->rid : NO_RID;
    }
    ok = 1;
    for (int i = 0; i < V_ROWS; i += 3) {
        Value k = vkey(i);
        if (storage_delete(se, &rel, &k, rids[i]) != MYDB_OK) ok = 0;
    }
    CHECK(ok, "every third row deleted");
    CHECK(count_rows(se, &rel) == V_ROWS - V_ROWS / 3, "8000 rows left");

    int right = 1;
    for (int i = 0; i < V_ROWS; i++) {
        Value k = vkey(i);
        int there = storage_get_by_pk(se, &rel, &k) != NULL;
        if (there != (i % 3 != 0)) { right = 0; break; }
    }
    CHECK(right, "exactly the right rows are gone");

    /* a key that is a prefix of a stored key is a different key */
    Value k1 = vkey(1);
    Value prefix = k1;
    prefix.v.varchar_val.len = (uint16_t)(k1.v.varchar_val.len - 1);
    CHECK(storage_delete(se, &rel, &prefix, rids[1]) == MYDB_ERR_NOT_FOUND,
          "a prefix of a key with that key's rid: NOT_FOUND");
    CHECK(storage_get_by_pk(se, &rel, &k1) != NULL, "the longer key's row kept");
    close_engine(se);
}

int main(void)
{
    printf("=== test_storage_delete ===\n");
    test_valid_and_stale_rid();
    test_bad_rids();
    test_secondary_page_with_same_bytes();
    test_rid_after_split();
    test_missing_and_repeat();
    test_nulls();
    test_page_emptied();
    test_forward_order();
    test_dangling_index_entry();
    test_varchar_pk();
    printf("\n%d/%d tests passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
