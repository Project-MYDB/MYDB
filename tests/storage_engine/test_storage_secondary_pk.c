/*
 * Secondary index entries hold the row's primary key (T-033).
 *
 * Before, an entry held the row's RID (page, slot). The RID goes stale
 * when slots shift (insert or delete of another row in the same leaf),
 * when a leaf splits, and when the PK changes, so an index lookup
 * returned the wrong row or none. Now the entry holds the PK and a
 * lookup searches the clustered tree for it.
 *
 * Also CREATE INDEX on a unique column whose rows already hold a
 * duplicate value (review finding 8): it must fail and leave the
 * RelationDef unchanged.
 *
 * Table t (id INT PRIMARY KEY, code INT UNIQUE, val INT).
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>

#include "storage.h"

#define PART_DIR    "/tmp/mydb_test_secondary_pk"
#define SCHEMA      "s"
#define SCHEMA_DIR  PART_DIR "/" SCHEMA
#define TABLE       "t"
#define TABLE_FILE  SCHEMA_DIR "/" TABLE ".mydb"

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

static void cleanup(void)
{
    unlink(TABLE_FILE);
    rmdir(SCHEMA_DIR);
    rmdir(PART_DIR);
}

/* with_index = 0: no secondary index yet (for the CREATE INDEX test) */
static RelationDef make_def(int with_index)
{
    RelationDef r;
    memset(&r, 0, sizeof(r));
    strncpy(r.relation_name, TABLE, MAX_TABLE_NAME - 1);
    strncpy(r.owner_schema, SCHEMA, sizeof(r.owner_schema) - 1);
    r.table_id = 1;   /* ids start at 1; 0 marks an empty hash slot */
    r.num_columns = 3;
    strncpy(r.columns[0].name, "id", MAX_COLUMN_NAME - 1);
    r.columns[0].type           = TYPE_INT;
    r.columns[0].is_primary_key = 1;
    r.columns[0].is_not_null    = 1;
    strncpy(r.columns[1].name, "code", MAX_COLUMN_NAME - 1);
    r.columns[1].type      = TYPE_INT;
    r.columns[1].is_unique = 1;
    strncpy(r.columns[2].name, "val", MAX_COLUMN_NAME - 1);
    r.columns[2].type = TYPE_INT;
    r.pk_col_idx = 0;
    if (with_index) {
        r.num_secondary_indexes = 1;
        r.secondary_col_idx[0]  = 1;
    }
    return r;
}

static Row make_row(int id, int code, int val)
{
    Row row;
    memset(&row, 0, sizeof(row));
    row.num_cols = 3;
    row.cols[0].type = TYPE_INT; row.cols[0].v.int_val = id;
    row.cols[1].type = TYPE_INT; row.cols[1].v.int_val = code;
    row.cols[2].type = TYPE_INT; row.cols[2].v.int_val = val;
    return row;
}

static StorageEngine *open_engine(RelationDef *rel, int with_index)
{
    cleanup();
    mkdir(PART_DIR, 0755);
    mkdir(SCHEMA_DIR, 0755);
    StorageEngine *se = aligned_alloc(alignof(StorageEngine), sizeof(StorageEngine));
    if (!se) return NULL;
    storage_init(se);
    storage_set_context(se, PART_DIR);
    *rel = make_def(with_index);
    if (storage_create_table(se, rel) != MYDB_OK) { free(se); return NULL; }
    return se;
}

static void close_engine(StorageEngine *se)
{
    storage_shutdown(se);
    free(se);
    cleanup();
}

static int insert(StorageEngine *se, RelationDef *rel, int id, int code, int val)
{
    Row row = make_row(id, code, val);
    RID rid;
    return storage_insert(se, rel, &row, 1, &rid);
}

static int rid_of(StorageEngine *se, RelationDef *rel, int id, RID *out)
{
    Value k; memset(&k, 0, sizeof(k));
    k.type = TYPE_INT; k.v.int_val = id;
    Row *r = storage_get_by_pk(se, rel, &k);
    if (!r) return 0;
    *out = r->rid;
    return 1;
}

static int delete_id(StorageEngine *se, RelationDef *rel, int id)
{
    Value k; memset(&k, 0, sizeof(k));
    k.type = TYPE_INT; k.v.int_val = id;
    RID no_rid = { INVALID_PAGE, 0 };
    return storage_delete(se, rel, &k, no_rid);
}

/* id of the row the index returns for code, or -1 if none */
static int id_by_code(StorageEngine *se, RelationDef *rel, int code)
{
    Value k; memset(&k, 0, sizeof(k));
    k.type = TYPE_INT; k.v.int_val = code;
    Row *r = storage_get_by_index(se, rel, 1, &k);
    return r ? r->cols[0].v.int_val : -1;
}

/*
 * The index lookup for code returns row id, and its rid is the row's
 * current place (the same rid a PK lookup gives), so an update or delete
 * by that rid acts on this row.
 */
static int index_row_ok(StorageEngine *se, RelationDef *rel, int code, int id)
{
    Value k; memset(&k, 0, sizeof(k));
    k.type = TYPE_INT; k.v.int_val = code;
    Row *r = storage_get_by_index(se, rel, 1, &k);
    if (!r || r->cols[0].v.int_val != id) return 0;
    RID by_index = r->rid, by_pk;
    if (!rid_of(se, rel, id, &by_pk)) return 0;
    return by_index.page_no == by_pk.page_no && by_index.slot_no == by_pk.slot_no;
}

/* ------------------------------------------------------------------ */

/* The repro from the tracker: deleting id 2 shifted the slots of 3..5. */
static void test_delete_shifts_slots(void)
{
    printf("\n[test_delete_shifts_slots]\n");
    RelationDef rel;
    StorageEngine *se = open_engine(&rel, 1);
    if (!se) { CHECK(0, "open engine"); return; }

    for (int id = 1; id <= 5; id++)
        insert(se, &rel, id, 100 + id, 0);
    CHECK(delete_id(se, &rel, 2) == MYDB_OK, "delete id 2");
    CHECK(id_by_code(se, &rel, 102) == -1, "code 102 is gone");
    CHECK(index_row_ok(se, &rel, 103, 3), "code 103 -> id 3 (was id 4)");
    CHECK(index_row_ok(se, &rel, 105, 5), "code 105 -> id 5 (was none)");
    CHECK(index_row_ok(se, &rel, 101, 1), "code 101 -> id 1");

    close_engine(se);
}

/* An insert into the middle of a leaf shifts the slots after it. */
static void test_middle_insert_shifts_slots(void)
{
    printf("\n[test_middle_insert_shifts_slots]\n");
    RelationDef rel;
    StorageEngine *se = open_engine(&rel, 1);
    if (!se) { CHECK(0, "open engine"); return; }

    for (int id = 10; id <= 50; id += 10)
        insert(se, &rel, id, id + 1000, 0);
    CHECK(insert(se, &rel, 5,  2000, 0) == MYDB_OK, "insert id 5 (first slot)");
    CHECK(insert(se, &rel, 25, 2001, 0) == MYDB_OK, "insert id 25 (middle)");

    int ok = 1;
    for (int id = 10; id <= 50; id += 10)
        if (!index_row_ok(se, &rel, id + 1000, id)) ok = 0;
    CHECK(ok, "codes 1010..1050 still find ids 10..50");
    CHECK(index_row_ok(se, &rel, 2000, 5),  "code 2000 -> id 5");
    CHECK(index_row_ok(se, &rel, 2001, 25), "code 2001 -> id 25");

    close_engine(se);
}

/* Descending ids split leaves in the middle, moving rows to new pages. */
static void test_leaf_splits_move_rows(void)
{
    printf("\n[test_leaf_splits_move_rows]\n");
    RelationDef rel;
    StorageEngine *se = open_engine(&rel, 1);
    if (!se) { CHECK(0, "open engine"); return; }

    const int N = 5000;
    int ins_ok = 1;
    for (int id = N; id >= 1; id--)
        if (insert(se, &rel, id, id + 100000, 0) != MYDB_OK) ins_ok = 0;
    CHECK(ins_ok, "insert 5000 rows, descending ids");

    int bad = 0;
    for (int id = 1; id <= N; id++)
        if (!index_row_ok(se, &rel, id + 100000, id)) bad++;
    CHECK(bad == 0, "every code finds its row after the splits");

    /* delete every third row, then check the rest again */
    for (int id = 3; id <= N; id += 3) delete_id(se, &rel, id);
    bad = 0;
    for (int id = 1; id <= N; id++) {
        int want = (id % 3 == 0) ? -1 : id;
        if (want < 0) { if (id_by_code(se, &rel, id + 100000) != -1) bad++; }
        else if (!index_row_ok(se, &rel, id + 100000, id)) bad++;
    }
    CHECK(bad == 0, "after deleting every third row, every code is right");

    close_engine(se);
}

static int update_row(StorageEngine *se, RelationDef *rel, int old_id,
                      int id, int code, int val)
{
    RID rid;
    if (!rid_of(se, rel, old_id, &rid)) return MYDB_ERR;
    Row row = make_row(id, code, val);
    return storage_update(se, rel, rid, &row, 2);
}

/* Updates: another column, the indexed column, and the PK. */
static void test_updates(void)
{
    printf("\n[test_updates]\n");
    RelationDef rel;
    StorageEngine *se = open_engine(&rel, 1);
    if (!se) { CHECK(0, "open engine"); return; }

    for (int id = 1; id <= 5; id++)
        insert(se, &rel, id, 100 + id, 0);

    CHECK(update_row(se, &rel, 3, 3, 103, 77) == MYDB_OK, "update id 3: val 0 -> 77");
    Value k; memset(&k, 0, sizeof(k));
    k.type = TYPE_INT; k.v.int_val = 103;
    Row *r = storage_get_by_index(se, &rel, 1, &k);
    CHECK(r && r->cols[0].v.int_val == 3 && r->cols[2].v.int_val == 77,
          "code 103 -> id 3 with the new val");

    CHECK(update_row(se, &rel, 4, 4, 900, 0) == MYDB_OK, "update id 4: code 104 -> 900");
    CHECK(id_by_code(se, &rel, 104) == -1, "code 104 is gone");
    CHECK(index_row_ok(se, &rel, 900, 4), "code 900 -> id 4");

    /* the entry for an unchanged code must follow the new PK */
    CHECK(update_row(se, &rel, 2, 50, 102, 0) == MYDB_OK, "update id 2 -> id 50, code stays 102");
    CHECK(index_row_ok(se, &rel, 102, 50), "code 102 -> id 50");
    CHECK(insert(se, &rel, 2, 555, 0) == MYDB_OK, "id 2 is free again");
    CHECK(index_row_ok(se, &rel, 102, 50), "code 102 still -> id 50, not the new id 2");
    CHECK(insert(se, &rel, 60, 102, 0) == MYDB_ERR_DUPLICATE, "code 102 is still unique");

    close_engine(se);
}

/* An index scan returns every row, in code order, with the right ids. */
static void test_index_scan(void)
{
    printf("\n[test_index_scan]\n");
    RelationDef rel;
    StorageEngine *se = open_engine(&rel, 1);
    if (!se) { CHECK(0, "open engine"); return; }

    /* code order is the reverse of id order */
    const int N = 2000;
    for (int id = 1; id <= N; id++)
        insert(se, &rel, id, N - id, 0);
    for (int id = 2; id <= N; id += 2) delete_id(se, &rel, id);

    Cursor *c = storage_scan_by_index(se, &rel, 1, NULL);
    CHECK(c != NULL, "open index scan");
    int count = 0, bad = 0, last_code = -1;
    Row *r;
    while (c && (r = cursor_next(c)) != NULL) {
        int id = r->cols[0].v.int_val, code = r->cols[1].v.int_val;
        if (code != N - id || id % 2 == 0 || code <= last_code) bad++;
        last_code = code;
        count++;
    }
    if (c) cursor_close(c);
    CHECK(count == N / 2, "scan returns every remaining row");
    CHECK(bad == 0, "rows come in code order and match their codes");

    close_engine(se);
}

/* CREATE INDEX backfill stores PKs too. */
static void test_create_index_backfill(void)
{
    printf("\n[test_create_index_backfill]\n");
    RelationDef rel;
    StorageEngine *se = open_engine(&rel, 0);
    if (!se) { CHECK(0, "open engine"); return; }

    const int N = 1000;
    for (int id = 1; id <= N; id++)
        insert(se, &rel, id, id + 5000, 0);
    CHECK(storage_add_index(se, &rel, 1) == MYDB_OK, "create index on code");

    for (int id = 1; id <= N; id += 4) delete_id(se, &rel, id);
    int bad = 0;
    for (int id = 1; id <= N; id++) {
        if (id % 4 == 1) { if (id_by_code(se, &rel, id + 5000) != -1) bad++; }
        else if (!index_row_ok(se, &rel, id + 5000, id)) bad++;
    }
    CHECK(bad == 0, "after deletes, every backfilled code is right");

    close_engine(se);
}

/*
 * CREATE INDEX on code (marked UNIQUE, but with no index yet, as a later
 * ALTER ... ADD UNIQUE would leave it) over rows where two of them share a
 * code. Row 700 repeats row 300's code, so the backfill has already split
 * pages when it meets the duplicate.
 */
static void test_create_unique_index_on_duplicates(void)
{
    printf("\n[test_create_unique_index_on_duplicates]\n");
    RelationDef rel;
    StorageEngine *se = open_engine(&rel, 0);
    if (!se) { CHECK(0, "open engine"); return; }

    const int N = 1000;
    int loaded = 1;
    for (int id = 1; id <= N; id++)
        if (insert(se, &rel, id, id == 700 ? 300 + 5000 : id + 5000, 0) != MYDB_OK)
            loaded = 0;
    CHECK(loaded, "1000 rows, rows 300 and 700 share a code (no index checks it)");

    RelationDef before = rel;
    CHECK(storage_add_index(se, &rel, 1) == MYDB_ERR_DUPLICATE,
          "create index on code -> MYDB_ERR_DUPLICATE");
    CHECK(rel.num_secondary_indexes == 0 &&
          memcmp(&rel, &before, sizeof(rel)) == 0,
          "the RelationDef is unchanged");

    /* the table works as before, with no index on code */
    CHECK(insert(se, &rel, N + 1, N + 1 + 5000, 0) == MYDB_OK,
          "an insert after the failed CREATE INDEX");
    RID rid;
    CHECK(rid_of(se, &rel, 700, &rid) && rid_of(se, &rel, N + 1, &rid),
          "PK lookups find the old and the new row");

    /* without the duplicate the same CREATE INDEX succeeds, and its tree
     * is a new one: nothing from the failed backfill is in it */
    CHECK(delete_id(se, &rel, 700) == MYDB_OK, "delete row 700");
    CHECK(storage_add_index(se, &rel, 1) == MYDB_OK &&
          rel.num_secondary_indexes == 1 && rel.secondary_col_idx[0] == 1,
          "create index on code now succeeds and is registered");
    int bad = 0;
    for (int id = 1; id <= N + 1; id++) {
        if (id == 700) continue;
        if (!index_row_ok(se, &rel, id + 5000, id)) bad++;
    }
    CHECK(bad == 0, "every code is found through the new index");
    CHECK(id_by_code(se, &rel, 300 + 5000) == 300, "code 5300 gives row 300 only");

    close_engine(se);
}

/* rows whose val is `val`, read through the non-unique index on val */
static int count_by_val(StorageEngine *se, RelationDef *rel, int val, int skip_id)
{
    Value k; memset(&k, 0, sizeof(k));
    k.type = TYPE_INT; k.v.int_val = val;
    Cursor *c = storage_scan_by_index(se, rel, 2, &k);
    if (!c) return -1;
    int n = 0; Row *r;
    while ((r = cursor_next(c)) != NULL && r->cols[2].v.int_val == val) {
        if (r->cols[0].v.int_val == skip_id) n = -100000;   /* must not be returned */
        n++;
    }
    cursor_close(c);
    return n;
}

/*
 * Non-unique index (T-036): many rows share a value, a delete removes the
 * deleted row's entry only, and an update may move a row to a value other
 * rows have.
 */
static void test_non_unique_index(void)
{
    printf("\n[test_non_unique_index]\n");
    RelationDef rel;
    StorageEngine *se = open_engine(&rel, 0);
    if (!se) { CHECK(0, "open engine"); return; }
    CHECK(storage_add_index(se, &rel, 2) == MYDB_OK, "create non-unique index on val");

    const int N = 3000;
    for (int id = 1; id <= N; id++)
        insert(se, &rel, id, id, (id % 3 == 0) ? 7 : 10000 + id);
    CHECK(count_by_val(se, &rel, 7, -1) == N / 3,
          "scan by val=7 returns all 1000 rows (spread over several leaves)");

    CHECK(delete_id(se, &rel, 3) == MYDB_OK, "delete id 3 (val 7)");
    CHECK(count_by_val(se, &rel, 7, 3) == N / 3 - 1,
          "999 rows with val 7, and id 3 is not one of them");

    RID rid;
    CHECK(rid_of(se, &rel, 1, &rid), "find id 1");
    Row row = make_row(1, 1, 7);
    CHECK(storage_update(se, &rel, rid, &row, 2) == MYDB_OK,
          "update id 1: val -> 7, a value other rows have");
    CHECK(count_by_val(se, &rel, 7, 3) == N / 3, "1000 rows with val 7 again");

    close_engine(se);
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("=== test_storage_secondary_pk ===\n");

    test_delete_shifts_slots();
    test_middle_insert_shifts_slots();
    test_leaf_splits_move_rows();
    test_updates();
    test_index_scan();
    test_create_index_backfill();
    test_create_unique_index_on_duplicates();
    test_non_unique_index();

    printf("\nResults: %d/%d passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
