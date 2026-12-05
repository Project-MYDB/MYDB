/*
 * NULL in a UNIQUE secondary index (T-035).
 *
 * NULLs are not indexed (the CREATE INDEX backfill already skipped them).
 * Before the fix, storage_insert / update / delete put a NULL into the
 * index as the key 0, so a second NULL, or a real 0 after a NULL, failed
 * with MYDB_ERR_DUPLICATE, and deleting a NULL row deleted the key 0.
 *
 * Table t (id INT PRIMARY KEY, code INT UNIQUE). The rows were arranged
 * so no delete or update shifts another row's slot, because secondary
 * entries used to hold physical RIDs that went stale when slots shifted.
 * Entries hold the PK now (T-033, see test_storage_secondary_pk); the
 * order is kept, it does no harm.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>

#include "storage.h"

#define PART_DIR    "/tmp/mydb_test_null_index"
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

#define CODE_NULL INT32_MIN   /* marker for "insert NULL" in the helpers */

static void cleanup(void)
{
    unlink(TABLE_FILE);
    rmdir(SCHEMA_DIR);
    rmdir(PART_DIR);
}

static RelationDef make_def(void)
{
    RelationDef r;
    memset(&r, 0, sizeof(r));
    strncpy(r.relation_name, TABLE, MAX_TABLE_NAME - 1);
    strncpy(r.owner_schema, SCHEMA, sizeof(r.owner_schema) - 1);
    r.table_id = 1;   /* ids start at 1; 0 marks an empty hash slot */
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

static Row make_row(int id, int code)
{
    Row row;
    memset(&row, 0, sizeof(row));
    row.num_cols = 2;
    row.cols[0].type = TYPE_INT; row.cols[0].v.int_val = id;
    row.cols[1].type = TYPE_INT;
    if (code == CODE_NULL) row.cols[1].is_null = 1;
    else                   row.cols[1].v.int_val = code;
    return row;
}

static int insert(StorageEngine *se, RelationDef *rel, int id, int code)
{
    Row row = make_row(id, code);
    RID rid;
    return storage_insert(se, rel, &row, 1, &rid);
}

/* id of the row the index returns for code, or -1 if none */
static int id_by_code(StorageEngine *se, RelationDef *rel, int code)
{
    Value k; memset(&k, 0, sizeof(k));
    k.type = TYPE_INT; k.v.int_val = code;
    Row *r = storage_get_by_index(se, rel, 1, &k);
    return r ? r->cols[0].v.int_val : -1;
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

static int update_code(StorageEngine *se, RelationDef *rel, int id, int code)
{
    RID rid;
    if (!rid_of(se, rel, id, &rid)) return MYDB_ERR;
    Row row = make_row(id, code);
    return storage_update(se, rel, rid, &row, 2);
}

/* ------------------------------------------------------------------ */

static void test_null_in_unique_index(void)
{
    printf("\n[test_null_in_unique_index]\n");
    cleanup();
    mkdir(PART_DIR, 0755);
    mkdir(SCHEMA_DIR, 0755);

    StorageEngine *se = aligned_alloc(alignof(StorageEngine), sizeof(StorageEngine));
    if (!se) { CHECK(0, "allocate StorageEngine"); return; }
    storage_init(se);
    storage_set_context(se, PART_DIR);

    RelationDef rel = make_def();
    CHECK(storage_create_table(se, &rel) == MYDB_OK, "create t (id PK, code UNIQUE)");

    /* insert */
    CHECK(insert(se, &rel, 1, 0) == MYDB_OK,         "insert (1, 0)");
    CHECK(insert(se, &rel, 2, 5) == MYDB_OK,         "insert (2, 5)");
    CHECK(insert(se, &rel, 3, CODE_NULL) == MYDB_OK, "insert (3, NULL)");
    CHECK(insert(se, &rel, 4, CODE_NULL) == MYDB_OK,
          "insert (4, NULL): a second NULL is not a duplicate");
    CHECK(id_by_code(se, &rel, 0) == 1, "index lookup code=0 finds row 1, not a NULL row");

    /* unique still holds for real values */
    CHECK(insert(se, &rel, 5, 0) == MYDB_ERR_DUPLICATE, "insert (5, 0): real 0 is still unique");

    /* delete a NULL row (the last row, so no other slot shifts) */
    RID rid4;
    Value pk4; memset(&pk4, 0, sizeof(pk4));
    pk4.type = TYPE_INT; pk4.v.int_val = 4;
    CHECK(rid_of(se, &rel, 4, &rid4) && storage_delete(se, &rel, &pk4, rid4) == MYDB_OK,
          "delete row 4 (code NULL)");
    CHECK(id_by_code(se, &rel, 0) == 1,
          "deleting a NULL row does not remove the entry for code 0");

    /* update a value to NULL: its entry goes, the value is free again */
    CHECK(update_code(se, &rel, 2, CODE_NULL) == MYDB_OK,
          "update row 2: code 5 -> NULL");
    CHECK(id_by_code(se, &rel, 5) == -1, "code 5 is no longer in the index");
    CHECK(insert(se, &rel, 6, 5) == MYDB_OK, "insert (6, 5): 5 is free again");

    /* update NULL to a value: the new value is indexed */
    CHECK(update_code(se, &rel, 3, 7) == MYDB_OK, "update row 3: code NULL -> 7");
    CHECK(id_by_code(se, &rel, 7) == 3, "index lookup code=7 finds row 3");
    CHECK(insert(se, &rel, 7, 7) == MYDB_ERR_DUPLICATE, "insert (7, 7): 7 is taken");

    /* NULL and 0 encode the same, so a change between them must still
     * count as a change */
    CHECK(update_code(se, &rel, 1, CODE_NULL) == MYDB_OK, "update row 1: code 0 -> NULL");
    CHECK(id_by_code(se, &rel, 0) == -1, "code 0 is no longer in the index");
    CHECK(update_code(se, &rel, 2, 0) == MYDB_OK, "update row 2: code NULL -> 0");
    CHECK(id_by_code(se, &rel, 0) == 2, "index lookup code=0 finds row 2");

    storage_shutdown(se);
    free(se);
    cleanup();
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("=== test_storage_null_index ===\n");

    test_null_in_unique_index();

    printf("\nResults: %d/%d passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
