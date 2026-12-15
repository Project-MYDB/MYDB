#include "storage.h"
#include "page.h"

#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>

/* ------------------------------------------------------------------ */
/*  Internal types                                                       */
/* ------------------------------------------------------------------ */

/*
 * StorageScan — wraps a BTree cursor with relation context.
 * storage_scan() returns (Cursor *)scan; cursor_next/close cast it back.
 * struct Cursor MUST be the first member so the cast is valid.
 */
typedef struct {
    Cursor         btree_cur;     /* must be first */
    StorageEngine *se;            /* index scan: cursor_next calls storage_get_by_pk(se, ...) */
    OpenTable     *ot;
    RelationDef   *rel;
    Row            current_row;
    uint8_t        rec_buf[PAGE_SIZE];
    int            sec_idx;       /* -1 = clustered scan; >=0 = secondary index scan */
} StorageScan;

/*
 * v3: StorageEngine is no longer a file-static singleton.  One instance
 * lives inside each PartitionCtx (partition_manager).  All functions
 * receive StorageEngine *se explicitly so the storage layer is stateless
 * and supports one engine instance per active partition.
 *
 * Removed from StorageEngine (v2 → v3):
 *   - EngineState *eng         — replaced by filesystem context fields
 *   - TransactionManager trx   — promoted to PartitionCtx (partition_manager)
 *
 * Removed from this file (moved to partition_manager):
 *   - FK constraint helpers    (fk_check_ref_exists, fk_apply_on_delete, etc.)
 *   - Quota helpers            (quota_headroom, reconcile_growth)
 *   - Schema/catalog updates   (schema_bump_*, cat_track_alloc, etc.)
 *   - storage_create_schema / storage_drop_schema
 *   - storage_analyze_table
 *   - storage_begin / commit / rollback
 */

/* ------------------------------------------------------------------ */
/*  Helpers                                                             */
/* ------------------------------------------------------------------ */

/* Build the on-disk path for a relation file:
 *   <partition_path>/<schema_name>/<relation>.mydb
 *
 * v3: uses se->partition_path (set once at init) and the schema_name the
 * caller passes — which comes from rel->owner_schema, never from any
 * active-schema state on the engine. */
static int build_path(StorageEngine *se, char *out, size_t outlen,
                      const char *schema_name, const char *relation_name)
{
    if (!schema_name || schema_name[0] == '\0') return MYDB_ERR;
    int n = snprintf(out, outlen, "%s/%s/%s.mydb",
                     se->partition_path,
                     schema_name,
                     relation_name);
    return (n < 0 || (size_t)n >= outlen) ? MYDB_ERR : MYDB_OK;
}

/* Find an already-open table by table_id; NULL if not open. It used to
 * be found by (schema_name, relation name), both had to match since two
 * schemas may hold same-named tables; a table_id is unique across the
 * partition's schemas, so it alone is enough. */
static OpenTable *find_open(StorageEngine *se, int table_id)
{
    for (int i = 0; i < MAX_TABLES; i++) {
        if (se->open.entries[i].is_open &&
            se->open.entries[i].id == table_id)
            return &se->open.entries[i];
    }
    return NULL;
}

/* The table's file (its DiskManager) from the files hash; NULL if the
 * table has none yet. */
static DiskManager *table_file(StorageEngine *se, int table_id)
{
    return (DiskManager *)mydb_hash_table_find_ptr(&se->open.files, table_id, 0);
}

/* Close the table's file and forget it: remove it from the files hash,
 * then close and free the DiskManager. The table must have no frames in
 * the buffer pool any more (the caller evicts them first). */
static void forget_file(StorageEngine *se, int table_id)
{
    DiskManager *dm = table_file(se, table_id);
    if (!dm) return;
    mydb_hash_table_remove(&se->open.files, table_id, 0);
    disk_close(dm);
    free(dm);
    se->open.num_files--;
}

/* Open a relation lazily: load DiskManager + BTree handles.
 *
 * v3: rel is passed directly from the caller (partition_manager has
 * already resolved it from the active SchemaFile).  No TransactionManager
 * registration here — transaction lifecycle is partition_manager's
 * responsibility.
 *
 * The DiskManager goes into the files hash (if it is not there already),
 * not into the entry: the entry holds only the trees. */
static int close_table(StorageEngine *se, OpenTable *ot);

static OpenTable *open_table(StorageEngine *se, const RelationDef *rel)
{
    OpenTable *ot = find_open(se, (int)rel->table_id);
    if (ot) {
        mydb_lru_list_move_to_front(&se->open.lru, (int)(ot - se->open.entries));
        return ot;
    }

    int slot = -1;
    for (int i = 0; i < MAX_TABLES; i++) {
        if (!se->open.entries[i].is_open) { slot = i; break; }
    }

    /* No free entry: close the least recently used table that has no
     * open cursor. Its pages stay in the buffer pool. If every table has
     * a cursor open, nothing can be closed. */
    if (slot < 0) {
        for (int i = se->open.lru.tail; i != MYDB_LRU_LIST_NONE;
             i = se->open.lru.prev[i]) {
            if (se->open.entries[i].n_cursors == 0) { slot = i; break; }
        }
        if (slot < 0) return NULL;
        close_table(se, &se->open.entries[slot]);
    }

    /* The file: open it and add it to the files hash, unless it is there
     * already. The hash must stay at most half full, so past
     * OPEN_TABLE_MAX_FILES files no other table can be opened (freeing
     * the files of closed tables comes later). */
    if (!table_file(se, (int)rel->table_id)) {
        if (se->open.num_files >= OPEN_TABLE_MAX_FILES) return NULL;

        char path[512];
        if (build_path(se, path, sizeof(path),
                       rel->owner_schema, rel->relation_name) != MYDB_OK)
            return NULL;

        DiskManager *dm = malloc(sizeof(DiskManager));
        if (!dm) return NULL;
        if (disk_open(dm, path) != MYDB_OK) { free(dm); return NULL; }
        mydb_hash_table_add_ptr(&se->open.files, (int)rel->table_id, 0, dm);
        se->open.num_files++;
    }

    ot = &se->open.entries[slot];
    memset(ot, 0, sizeof(OpenTable));

    /* Persistent identity, stamped once at CREATE TABLE (storage_create_table)
     * and carried in rel->table_id ever since — NOT minted here. Using the
     * schema-supplied value (rather than a fresh se->next_table_id++) keeps
     * the id stable across close/reopen within a run, which a runtime
     * counter reset on every open could not guarantee. */
    ot->id = (int)rel->table_id;

    /* clustered B+ tree */
    DataType pk_type = rel->columns[rel->pk_col_idx].type;
    btree_init(&ot->clustered, &se->bp, ot->id,
               rel->root_page_no, pk_type, pk_type, 0);

    /* secondary B+ trees — unique cols use is_secondary=1 (rejects duplicates),
     * non-unique (INDEXED) cols use is_secondary=2 (allows duplicates). */
    for (int i = 0; i < rel->num_secondary_indexes; i++) {
        int     ci     = rel->secondary_col_idx[i];
        uint8_t is_sec = rel->columns[ci].is_unique ? 1 : 2;
        btree_init(&ot->secondary[i], &se->bp, ot->id,
                   rel->secondary_root_page_no[i],
                   rel->columns[ci].type, pk_type, is_sec);
    }

    ot->is_open = 1;
    se->open.num_open++;
    mydb_lru_list_push_front(&se->open.lru, slot);
    return ot;
}

/* Close an open table: free the entry. Its pages stay in the buffer pool
 * and its file stays open in the files hash, so the pool can still write
 * them (review finding 6: nothing is flushed or dropped here). DROP TABLE
 * evicts the pages and forget_file closes the file. */
static int close_table(StorageEngine *se, OpenTable *ot)
{
    if (!ot || !ot->is_open) return MYDB_OK;
    mydb_lru_list_remove(&se->open.lru, (int)(ot - se->open.entries));
    ot->is_open = 0;
    se->open.num_open--;
    return MYDB_OK;
}

/* ------------------------------------------------------------------ */
/*  Row value serialization                                             */
/*                                                                      */
/*  Value bytes layout:                                                 */
/*    [DB_TRX_ID:   6B LE]                                             */
/*    [DB_ROLL_PTR: 7B,  all zeros in Phase 1]                         */
/*    [null_bitmap: 4B,  bit i = 1 if col i is NULL]                   */
/*    [col[0] ... col[n-1] serialized based on type]                   */
/*                                                                      */
/*  Column sizes: INT=4, DECIMAL=8, VARCHAR=2+len, ENUM=1,             */
/*                BOOL=1, DATE=4, DATETIME=8.                           */
/*  NULL columns: write zero bytes of the appropriate size.            */
/* ------------------------------------------------------------------ */

static void write_col(const Value *v, const ColumnDef *col, uint8_t *out)
{
    if (v->is_null) {
        memset(out, 0, relation_col_size(col));
        return;
    }
    switch (col->type) {
        case TYPE_INT:
            memcpy(out, &v->v.int_val, 4);
            break;
        case TYPE_DECIMAL:
            memcpy(out, &v->v.decimal_val, 8);
            break;
        case TYPE_VARCHAR: {
            uint16_t len = v->v.varchar_val.len;
            if (len > col->max_len) len = col->max_len;
            memcpy(out, &len, 2);
            memcpy(out + 2, v->v.varchar_val.data, len);
            /* The column is 2 + max_len bytes wide; zero the rest, so no
             * leftover memory goes to disk (review finding 9). */
            memset(out + 2 + len, 0, col->max_len - len);
            break;
        }
        case TYPE_ENUM:   out[0] = v->v.enum_val;  break;
        case TYPE_BOOL:   out[0] = v->v.bool_val;  break;
        case TYPE_DATE:   memcpy(out, &v->v.date_val, 4); break;
        case TYPE_DATETIME: memcpy(out, &v->v.datetime_val, 8); break;
    }
}

static void read_col(const uint8_t *in, const ColumnDef *col, Value *v)
{
    memset(v, 0, sizeof(Value));
    v->type = col->type;
    switch (col->type) {
        case TYPE_INT:
            memcpy(&v->v.int_val, in, 4);
            break;
        case TYPE_DECIMAL:
            memcpy(&v->v.decimal_val, in, 8);
            break;
        case TYPE_VARCHAR: {
            uint16_t len;
            memcpy(&len, in, 2);
            v->v.varchar_val.len = len;
            memcpy(v->v.varchar_val.data, in + 2, len);
            break;
        }
        case TYPE_ENUM:     v->v.enum_val = in[0]; break;
        case TYPE_BOOL:     v->v.bool_val = in[0]; break;
        case TYPE_DATE:     memcpy(&v->v.date_val, in, 4); break;
        case TYPE_DATETIME: memcpy(&v->v.datetime_val, in, 8); break;
    }
}

/* Serialize hidden cols + null bitmap + user cols into out[].
   Returns number of bytes written. */
static uint16_t serialize_row_value(const RelationDef *r, const Row *row,
                                    uint64_t trx_id, uint8_t *out)
{
    uint16_t off = 0;

    memcpy(out + off, &trx_id, 6);   /* DB_TRX_ID */
    off += 6;
    memset(out + off, 0, 7);          /* DB_ROLL_PTR (zeros in Phase 1) */
    off += 7;

    /* null bitmap (4 bytes = 32 bits, one per column) */
    uint32_t null_bits = 0;
    for (int i = 0; i < r->num_columns; i++) {
        if (row->cols[i].is_null)
            null_bits |= (1u << i);
    }
    memcpy(out + off, &null_bits, 4);
    off += 4;

    for (int i = 0; i < r->num_columns; i++) {
        uint16_t csz = relation_col_size(&r->columns[i]);
        write_col(&row->cols[i], &r->columns[i], out + off);
        off += csz;
    }

    return off;
}

static void deserialize_row_value(const uint8_t *val, uint16_t vlen,
                                   const RelationDef *r, Row *row)
{
    (void)vlen;
    uint16_t off = 0;
    off += 13;    /* skip DB_TRX_ID (6) + DB_ROLL_PTR (7) */

    uint32_t null_bits;
    memcpy(&null_bits, val + off, 4);
    off += 4;

    row->num_cols = r->num_columns;
    for (int i = 0; i < r->num_columns; i++) {
        uint16_t csz = relation_col_size(&r->columns[i]);
        read_col(val + off, &r->columns[i], &row->cols[i]);
        row->cols[i].is_null = (null_bits >> i) & 1;
        off += csz;
    }
}

/* ------------------------------------------------------------------ */
/*  Clustered record building                                           */
/*  Format: [klen:2BE][key_bytes][vlen:2BE][val_bytes]                 */
/* ------------------------------------------------------------------ */

static uint16_t build_clustered_record(const RelationDef *r, const Row *row,
                                        uint64_t trx_id, uint8_t *out)
{
    const Value *pk_val = &row->cols[r->pk_col_idx];
    uint8_t  key_buf[MAX_VARCHAR_LEN + 2];
    uint16_t klen = btree_key_encode(pk_val, key_buf);

    uint8_t  val_buf[PAGE_SIZE];
    uint16_t vlen = serialize_row_value(r, row, trx_id, val_buf);

    uint16_t off = 0;
    out[off++] = (uint8_t)(klen >> 8);
    out[off++] = (uint8_t)(klen & 0xFF);
    memcpy(out + off, key_buf, klen);  off += klen;
    out[off++] = (uint8_t)(vlen >> 8);
    out[off++] = (uint8_t)(vlen & 0xFF);
    memcpy(out + off, val_buf, vlen);  off += vlen;
    return off;
}

/* ------------------------------------------------------------------ */
/*  Secondary index record                                              */
/*  Format: [klen:2BE][key_bytes][pk_bytes]   klen covers both          */
/*                                                                      */
/*  The entry holds the row's primary key, not its RID (T-033). A RID  */
/*  (page, slot) goes stale when slots shift on insert/delete, on a    */
/*  leaf split and on update; the PK does not. A lookup reads the PK   */
/*  and searches the clustered tree for it (as InnoDB does).           */
/*  The tree orders entries by (key, PK), so rows sharing a value in a */
/*  non-unique index have different entries (T-036, see btree.h).     */
/* ------------------------------------------------------------------ */

/* largest entry: VARCHAR key + VARCHAR PK, each encoded as 2 + 150 B */
#define SEC_REC_MAX  (2 + BTREE_MAX_KEY)

static uint16_t build_secondary_record(const Value *key, const Value *pk,
                                       uint8_t *out)
{
    uint16_t klen = btree_key_encode(key, out + 2);
    klen = (uint16_t)(klen + btree_key_encode(pk, out + 2 + klen));
    out[0] = (uint8_t)(klen >> 8);
    out[1] = (uint8_t)(klen & 0xFF);
    return (uint16_t)(2 + klen);
}

/* Read the PK out of a secondary entry built above: it follows the
 * column key, whose length comes from the column type. */
static void secondary_record_get_pk(const uint8_t *srec, DataType key_type,
                                    DataType pk_type, Value *out_pk)
{
    uint16_t klen = ((uint16_t)srec[0] << 8) | srec[1];
    uint16_t col  = btree_key_field_len(srec + 2, key_type);
    btree_key_decode(srec + 2 + col, (uint16_t)(klen - col), pk_type, out_pk);
}

/* Compare two Values of the same type via their encoded key form. */
static int value_compare(const Value *a, const Value *b)
{
    uint8_t  ab[MAX_VARCHAR_LEN + 2], bb[MAX_VARCHAR_LEN + 2];
    uint16_t alen = btree_key_encode(a, ab);
    uint16_t blen = btree_key_encode(b, bb);
    return btree_key_compare(ab, alen, bb, blen, a->type);
}

static void record_get_pk(const uint8_t *rec, DataType pk_type, Value *out_pk)
{
    uint16_t klen = ((uint16_t)rec[0] << 8) | rec[1];
    btree_key_decode(rec + 2, klen, pk_type, out_pk);
}

/* ------------------------------------------------------------------ */
/*  Storage engine lifecycle                                            */
/* ------------------------------------------------------------------ */

int storage_init(StorageEngine *se)
{
    if (!se) return MYDB_ERR;
    /* No "already initialised" check here: on fresh malloc'd memory
     * se->initialized is garbage, and a non-zero value made this return
     * without initialising anything (T-019). Callers call this once, or
     * call storage_shutdown before calling it again (bp_init allocates
     * the LRU list and page hash, storage_shutdown frees them). */

    /*
     * Zero every field except the buffer pool. A memset over the whole
     * StorageEngine would also zero the pool's page bytes (64 MB), so an
     * idle partition would use its full pool in RAM. bp_init() clears the
     * part of the pool that needs clearing (T-015), and allocates its LRU
     * list and page hash.
     */
    memset(se->partition_path, 0, sizeof(se->partition_path));
    memset(se->open.entries,   0, sizeof(se->open.entries));
    se->open.num_open   = 0;
    se->open.num_files  = 0;
    se->initialized     = 0;

    if (mydb_lru_list_init(&se->open.lru, MAX_TABLES) != MYDB_OK)
        return MYDB_ERR;

    /* The files hash first: the pool finds every table's file in it. */
    if (mydb_hash_table_init(&se->open.files, OPEN_TABLE_FILES_BITS) != MYDB_OK) {
        mydb_lru_list_destroy(&se->open.lru);
        return MYDB_ERR;
    }
    if (bp_init(&se->bp, &se->open.files) != MYDB_OK) {
        mydb_hash_table_destroy(&se->open.files);
        mydb_lru_list_destroy(&se->open.lru);
        return MYDB_ERR;
    }

    se->initialized = 1;
    return MYDB_OK;
}

int storage_shutdown(StorageEngine *se)
{
    if (!se || !se->initialized) return MYDB_OK;

    /* Write every dirty page, of open and closed tables alike. On an
     * error the rest is still freed and the error returned (review
     * finding 6): the caller is closing the partition. */
    int rc = bp_flush_dirty_all(&se->bp);

    for (int i = 0; i < MAX_TABLES; i++) {
        if (se->open.entries[i].is_open)
            close_table(se, &se->open.entries[i]);
    }
    mydb_lru_list_destroy(&se->open.lru);

    /* Every table is flushed and closed; free the LRU list and page hash.
     * The engine must not be used after this. storage_flush_all_dirty
     * (which pctx_close reaches through pb_flush_all after this) sees
     * initialized == 0 and does nothing. */
    bp_destroy(&se->bp);

    /* Then close and free every file. The pool has no frames left, so
     * nothing needs a file any more; the slots are walked directly since
     * the whole hash is destroyed right after. */
    MydbHashTable *files = &se->open.files;
    for (uint32_t i = 0; i <= files->mask; i++) {
        if (files->slots[i].id == MYDB_HASH_TABLE_EMPTY_ID) continue;
        DiskManager *dm = (DiskManager *)files->slots[i].value.ptr;
        disk_close(dm);
        free(dm);
    }
    se->open.num_files = 0;
    mydb_hash_table_destroy(files);
    se->initialized = 0;
    return rc;
}

int storage_flush_all_dirty(StorageEngine *se)
{
    if (!se || !se->initialized) return MYDB_OK;
    return bp_flush_dirty_all(&se->bp);
}

/* Evict all pages from the buffer pool without flushing.
 * Used by partition_manager on ROLLBACK to discard in-memory dirty
 * changes — the disk retains the pre-transaction data.
 * Only the pages of open tables: a closed table's dirty pages survive
 * ROLLBACK (review finding 5). The WAL replaces this path. */
int storage_evict_all(StorageEngine *se)
{
    if (!se || !se->initialized) return MYDB_OK;
    for (int i = 0; i < MAX_TABLES; i++) {
        if (se->open.entries[i].is_open)
            bp_evict_table(&se->bp, se->open.entries[i].id);
    }
    return MYDB_OK;
}

/* ------------------------------------------------------------------ */
/*  Context management                                                  */
/* ------------------------------------------------------------------ */

/* Set the partition root path.  Called once by partition_manager at
 * PartitionCtx init.  The per-relation schema comes from rel->owner_schema
 * on each call, so the storage layer holds no active-schema state. */
void storage_set_context(StorageEngine *se,
                         const char *partition_path)
{
    if (!se || !partition_path) return;
    strncpy(se->partition_path, partition_path,
            sizeof(se->partition_path) - 1);
}

/* ------------------------------------------------------------------ */
/*  DDL                                                                 */
/* ------------------------------------------------------------------ */

/*
 * Create a new relation file: page 0 (the file header), then one empty
 * root page per B+ tree (the clustered tree and each UNIQUE index). An
 * empty tree is a root leaf with no user records (page_init: header,
 * infimum, supremum), so the root exists before any row does. A root is
 * made once, here, and never moves afterwards, so its page number in rel
 * is final.
 *
 * The roots are made through the buffer pool under the table's real id
 * and left dirty: the commit that ends the CREATE TABLE writes them
 * (pm_create_table runs as a transaction), the same as any other page.
 * Nothing is flushed here.
 *
 * Earlier this allocated every root here and loaded it into the buffer
 * pool under a temporary table id 0, from the first version when a table
 * only got its id when it was opened, then flushed and evicted id 0 at
 * once. The id is now assigned before this call (pm_create_table,
 * cat_alloc_table_id), so the temporary id is gone.
 *
 * Sets rel->root_page_no and rel->secondary_root_page_no[].
 *
 * v3: no quota checking and no SchemaFile/Catalog side-effects here.
 * partition_manager is responsible for:
 *   - Checking quota headroom before calling (one page per root).
 *   - Calling schema_add_relation() after this returns.
 *   - Charging the root pages to the quota (reconcile_growth); page 0 is
 *     not charged.
 *
 * Page 0 is still written directly here (disk_create / disk_write_header),
 * not through the buffer pool. It moves into the buffer pool, as a normal
 * page, with the common page header.
 */
int storage_create_table(StorageEngine *se, RelationDef *rel)
{
    if (!se || !se->initialized || !rel) return MYDB_ERR;
    if (rel->owner_schema[0] == '\0') return MYDB_ERR_PERM;

    /* No root yet: open_table below sets up the trees from these. */
    rel->root_page_no = INVALID_PAGE;
    for (int i = 0; i < rel->num_secondary_indexes; i++)
        rel->secondary_root_page_no[i] = INVALID_PAGE;

    char path[512];
    if (build_path(se, path, sizeof(path),
                   rel->owner_schema, rel->relation_name) != MYDB_OK)
        return MYDB_ERR;

    DiskManager dm;
    if (disk_create(&dm, path) != MYDB_OK) return MYDB_ERR;

    /* rel->table_id is allocated by the caller (pm_create_table, via the
     * durable per-partition cat_alloc_table_id() counter in __catalog.mydb)
     * and already stamped on rel before this call — stash it in the file's
     * own header too, so an orphaned .mydb file can self-identify. */
    FileHeader fh;
    int rc = disk_read_header(&dm, &fh);
    if (rc == MYDB_OK) {
        fh.table_id = rel->table_id;
        if (rel->columns[rel->pk_col_idx].is_auto_increment)
            fh.flags |= FILEHDR_FLAG_AUTO_INCREMENT;
        rc = disk_write_header(&dm, &fh);
    }

    disk_close(&dm);
    if (rc != MYDB_OK) { disk_destroy(path); return MYDB_ERR; }

    /* Open the table under its real id: its file goes into the files
     * hash, where the buffer pool finds it for the roots below. */
    OpenTable *ot = open_table(se, rel);
    if (!ot) { disk_destroy(path); return MYDB_ERR; }

    /* The clustered root, then one root per UNIQUE index, each an empty
     * leaf, left dirty for the commit to write. */
    uint32_t pno;
    int fi_page;
    uint8_t *page = NULL;
    if (bp_alloc_page(&se->bp, ot->id, &pno) == MYDB_OK)
        page = bp_fetch_page(&se->bp, ot->id, pno, BP_LATCH_X,
                              BP_FETCH_NEW, &fi_page);
    if (!page) goto fail;
    page_init(page, pno, PAGE_TYPE_DATA);
    bp_release_page(&se->bp, fi_page, BP_LATCH_X, 1);
    rel->root_page_no          = pno;
    ot->clustered.root_page_no = pno;

    for (int i = 0; i < rel->num_secondary_indexes; i++) {
        page = NULL;
        if (bp_alloc_page(&se->bp, ot->id, &pno) == MYDB_OK)
            page = bp_fetch_page(&se->bp, ot->id, pno, BP_LATCH_X,
                                  BP_FETCH_NEW, &fi_page);
        if (!page) goto fail;
        page_init(page, pno, PAGE_TYPE_INDEX);
        bp_release_page(&se->bp, fi_page, BP_LATCH_X, 1);
        rel->secondary_root_page_no[i] = pno;
        ot->secondary[i].root_page_no  = pno;
    }
    return MYDB_OK;

fail:
    /* Drop the table's pages (they go with the file), close the table,
     * close and forget the file, and remove it. */
    bp_evict_table(&se->bp, ot->id);
    close_table(se, ot);
    forget_file(se, ot->id);
    disk_destroy(path);
    return MYDB_ERR;
}

/*
 * Close the open handle for table_id if cached, close and forget its file,
 * and unlink the file (the names build its path).
 *
 * v3: no SchemaFile or Catalog side-effects.  partition_manager calls
 * schema_remove_relation() and cat_track_alloc() around this call.
 */
int storage_drop_table(StorageEngine *se, int table_id,
                       const char *schema_name, const char *table_name)
{
    if (!se || !se->initialized || !schema_name || !table_name)
        return MYDB_ERR;

    /* The pages go with the file: drop them without writing. A closed
     * table can still have pages in the pool, so this runs either way. */
    bp_evict_table(&se->bp, table_id);
    OpenTable *ot = find_open(se, table_id);
    if (ot) close_table(se, ot);
    forget_file(se, table_id);

    char path[512];
    if (build_path(se, path, sizeof(path), schema_name, table_name) != MYDB_OK)
        return MYDB_ERR;
    disk_destroy(path);
    return MYDB_OK;
}

/*
 * Allocate a secondary-index root page, initialise its B+ tree, and
 * backfill all existing clustered rows into it.
 *
 * The index is built first and registered in rel only after the backfill
 * succeeded, so a failed CREATE INDEX leaves rel unchanged (review
 * finding 8). The tree is built in the open table's free secondary slot,
 * which nothing reads while num_secondary_indexes does not count it.
 *
 * Caller (partition_manager) must:
 *   - Pass the WRITABLE RelationDef* (from SchemaFile) — on success this
 *     function sets rel->secondary_col_idx, rel->secondary_root_page_no,
 *     and rel->num_secondary_indexes in place.
 *   - Call schema_flush_relation() after this returns to persist the
 *     updated RelationDef.
 *   - Call schema_bump_relation_pages() and cat_track_alloc() for quota.
 *
 * v3: no quota checking, no schema flush, no catalog update here.
 */
int storage_add_index(StorageEngine *se, RelationDef *rel, int col_idx)
{
    if (!se || !se->initialized || !rel) return MYDB_ERR;
    if (rel->owner_schema[0] == '\0') return MYDB_ERR_PERM;

    if (col_idx < 0 || col_idx >= rel->num_columns) return MYDB_ERR;

    /* Reject if this column is already indexed */
    for (int i = 0; i < rel->num_secondary_indexes; i++) {
        if (rel->secondary_col_idx[i] == (uint8_t)col_idx)
            return MYDB_ERR_DUPLICATE;
    }
    if (rel->num_secondary_indexes >= MAX_SECONDARY_IDX) return MYDB_ERR_FULL;

    /* Open (or reuse) the table handle */
    OpenTable *ot = open_table(se, rel);
    if (!ot) return MYDB_ERR;

    /* Allocate a new root page for the secondary B-tree (through the
     * buffer pool, like the roots storage_create_table makes) */
    uint32_t sec_pno;
    int rc;
    int fi_sp;
    uint8_t *sp = NULL;
    if (bp_alloc_page(&se->bp, ot->id, &sec_pno) == MYDB_OK)
        sp = bp_fetch_page(&se->bp, ot->id, sec_pno, BP_LATCH_X,
                            BP_FETCH_NEW, &fi_sp);
    if (!sp) return MYDB_ERR;
    page_init(sp, sec_pno, PAGE_TYPE_INDEX);
    bp_release_page(&se->bp, fi_sp, BP_LATCH_X, 1);

    /* The slot the new index will take; rel is not changed until the
     * backfill succeeded (see the end). */
    int idx_slot = rel->num_secondary_indexes;

    /* Wire up the BTree handle in the open-table slot */
    uint8_t is_sec = rel->columns[col_idx].is_unique ? 1 : 2;
    btree_init(&ot->secondary[idx_slot], &se->bp, ot->id,
               sec_pno, rel->columns[col_idx].type,
               rel->columns[rel->pk_col_idx].type, is_sec);

    /* Backfill: scan every existing row and insert into the new secondary
     * B-tree.  We collect the full row from the clustered leaf and store
     * the row's PK in the secondary record (T-033). */
    Cursor btree_cur;
    if (btree_cursor_open(&ot->clustered, &btree_cur) != MYDB_OK)
        return MYDB_ERR;

    uint8_t  rec_buf[PAGE_SIZE];
    uint16_t rec_len;
    while (btree_cursor_next(&btree_cur, rec_buf, &rec_len) == MYDB_OK) {
        uint16_t klen = ((uint16_t)rec_buf[0] << 8) | rec_buf[1];
        uint16_t voff = 2 + klen + 2;

        Row row;
        memset(&row, 0, sizeof(row));
        deserialize_row_value(rec_buf + voff, rec_len - voff, rel, &row);

        /* Skip NULL values — nulls are not indexed */
        if (row.cols[col_idx].is_null) continue;

        /* The row's PK, from the clustered record's key */
        Value pk_val;
        record_get_pk(rec_buf, rel->columns[rel->pk_col_idx].type, &pk_val);

        /* Secondary record: 2B klen + key bytes + PK bytes.
         * Both are at most 2 + MAX_VARCHAR_LEN bytes encoded, so the tight
         * bound is SEC_REC_MAX = 306 B — no need for a full PAGE_SIZE buffer. */
        uint8_t  srec[SEC_REC_MAX];
        uint16_t slen = build_secondary_record(&row.cols[col_idx], &pk_val, srec);

        /* Every error ends the backfill, a duplicate too: a unique index
         * must not be built with rows left out of it. */
        rc = btree_insert(&ot->secondary[idx_slot],
                          &row.cols[col_idx], srec, slen, NULL);
        if (rc != MYDB_OK) {
            btree_cursor_close(&btree_cur);
            return rc;
        }
    }
    btree_cursor_close(&btree_cur);

    /* The backfill succeeded: register the new index in the in-memory
     * RelationDef. */
    rel->secondary_col_idx[idx_slot]      = (uint8_t)col_idx;
    rel->secondary_root_page_no[idx_slot] = sec_pno;
    rel->num_secondary_indexes++;
    return MYDB_OK;
}

/* ------------------------------------------------------------------ */
/*  Read a raw clustered record by RID                                  */
/* ------------------------------------------------------------------ */

static int read_record_by_rid(StorageEngine *se, OpenTable *ot, RID rid,
                               uint8_t *rec_out, uint16_t *len_out)
{
    int fi_page;
    uint8_t *page = bp_fetch_page(&se->bp, ot->id, rid.page_no, BP_LATCH_S, BP_FETCH_READ, &fi_page);
    if (!page) return MYDB_ERR;

    uint16_t data_off, data_sz;
    int rc = page_get_record(page, rid.slot_no, &data_off, &data_sz);
    if (rc != MYDB_OK) {
        bp_release_page(&se->bp, fi_page, BP_LATCH_S, 0);
        return rc;
    }

    memcpy(rec_out, page + data_off, data_sz);
    *len_out = data_sz;
    bp_release_page(&se->bp, fi_page, BP_LATCH_S, 0);
    return MYDB_OK;
}

/* ------------------------------------------------------------------ */
/*  DML — INSERT                                                        */
/*                                                                      */
/*  v3: All constraint checking (NOT NULL, FK, UNIQUE), quota checks,  */
/*  AUTO_INCREMENT management, schema stat updates, and transaction     */
/*  management have moved to partition_manager (pm_insert).            */
/*  This function is a pure B+ tree insert — it takes a fully-formed   */
/*  row and trx_id and writes it to disk.                              */
/* ------------------------------------------------------------------ */

int storage_insert(StorageEngine *se, RelationDef *rel,
                   Row *row, uint64_t trx_id, RID *rid_out)
{
    if (!se || !se->initialized || !rel || !row) return MYDB_ERR;

    OpenTable *ot = open_table(se, rel);
    if (!ot) return MYDB_ERR;

    int pk = rel->pk_col_idx;

    /*
     * 1. Check every tree before changing any. Each btree_insert checks
     * only its own tree, so if a UNIQUE index found the duplicate during
     * its own insert, the row would already be in the clustered tree (and
     * in the indexes before it), with nothing to take it out again.
     * btree_insert keeps its own checks as a safety net.
     */
    BTreeSearchResult res;
    if (btree_search(&ot->clustered, &row->cols[pk], &res) != MYDB_OK) return MYDB_ERR;
    if (res.found) return MYDB_ERR_DUPLICATE;

    for (int i = 0; i < rel->num_secondary_indexes; i++) {
        int ci = rel->secondary_col_idx[i];
        /* a NULL is never a duplicate: it gets no index entry (T-035) */
        if (!rel->columns[ci].is_unique || row->cols[ci].is_null) continue;
        if (btree_search(&ot->secondary[i], &row->cols[ci], &res) != MYDB_OK)
            return MYDB_ERR;
        if (res.found) return MYDB_ERR_DUPLICATE;
    }

    /* 2. the row. A failure here (I/O, no free page) changes nothing. */
    uint8_t  rec_buf[PAGE_SIZE];
    uint16_t rec_len = build_clustered_record(rel, row, trx_id, rec_buf);

    RID rid;
    int rc = btree_insert(&ot->clustered, &row->cols[pk], rec_buf, rec_len, &rid);
    if (rc != MYDB_OK) return rc;

    /* 3. the index entries. A failure here (I/O, no free page) takes out
     * what was added: the entries before this index, then the row. There
     * is no undo log before WAL; if one of these deletes fails too, the
     * row is left with entries missing. */
    for (int i = 0; i < rel->num_secondary_indexes; i++) {
        int ci = rel->secondary_col_idx[i];
        /* NULLs are not indexed, same as the CREATE INDEX backfill. A NULL
         * would encode as 0, take key 0 and clash with a real 0 or a
         * second NULL (T-035). */
        if (row->cols[ci].is_null) continue;
        uint8_t  srec[SEC_REC_MAX];
        uint16_t slen = build_secondary_record(&row->cols[ci], &row->cols[pk], srec);

        rc = btree_insert(&ot->secondary[i], &row->cols[ci], srec, slen, NULL);
        if (rc != MYDB_OK) {
            for (int j = 0; j < i; j++) {
                int cj = rel->secondary_col_idx[j];
                if (row->cols[cj].is_null) continue;
                btree_delete(&ot->secondary[j], &row->cols[cj], &row->cols[pk]);
            }
            btree_delete(&ot->clustered, &row->cols[pk], NULL);
            return rc;
        }
    }

    if (rid_out) *rid_out = rid;
    return MYDB_OK;
}

/* ------------------------------------------------------------------ */
/*  DML — DELETE                                                        */
/*                                                                      */
/*  v3: FK referential integrity (RESTRICT / CASCADE / SET_NULL) and   */
/*  schema row-count updates have moved to partition_manager.          */
/*  This function performs the pure B+ tree deletion.                  */
/* ------------------------------------------------------------------ */

/*
 * Order of the steps, chosen so a failure leaves the least harm (there is
 * no undo before WAL):
 *   1. find the row (rid as a hint, or search) and pin its page: nothing is changed
 *      yet, so a failure here returns with the table untouched.
 *   2. copy the row out: the secondary entries need its column values.
 *   3. delete the secondary entries. A failure here leaves an entry with
 *      no row, which readers can see and skip. Deleting the row first is
 *      never the other way round: a row with a missing entry is invisible
 *      to index lookups and lets a UNIQUE duplicate in.
 *   4. remove the clustered slot. The page is pinned and the slot was
 *      checked in step 1, so this step cannot fail.
 */
int storage_delete(StorageEngine *se, RelationDef *rel, Value *pk, RID rid)
{
    if (!se || !se->initialized || !rel || !pk) return MYDB_ERR;

    OpenTable *ot = open_table(se, rel);
    if (!ot) return MYDB_ERR;

    /* 1. find the row and pin its page.
     *
     * rid is only a hint: a slot moves when its page changes. It is used
     * if that slot still holds pk, otherwise the row is found by a search.
     * The page must be a clustered leaf (PAGE_TYPE_DATA): page 0, internal
     * pages and secondary leaves live in the same file. A PK is unique in
     * the clustered tree, so a leaf slot holding it is this row. */
    RID      pos  = rid;
    uint8_t *page = NULL;
    int      fi_page = -1;   /* page's frame, for bp_release_page */
    uint16_t data_off, data_sz;

    if (rid.page_no != INVALID_PAGE && rid.page_no != 0 &&
        rid.page_no < table_file(se, ot->id)->num_pages) {
        /* X: if the hint holds, this is the page step 4 deletes from */
        page = bp_fetch_page(&se->bp, ot->id, rid.page_no, BP_LATCH_X, BP_FETCH_READ, &fi_page);
        int still_here = 0;
        if (page) {
            PageHeader hdr;
            page_read_header(page, &hdr);
            if (hdr.page_type == PAGE_TYPE_DATA &&
                page_get_record(page, rid.slot_no, &data_off, &data_sz) == MYDB_OK) {
                Value pk_at_rid;
                record_get_pk(page + data_off,
                              rel->columns[rel->pk_col_idx].type, &pk_at_rid);
                still_here = (value_compare(&pk_at_rid, pk) == 0);
            }
            if (!still_here) {
                bp_release_page(&se->bp, fi_page, BP_LATCH_X, 0);
                page = NULL;
            }
        }
    }

    if (!page) {
        BTreeSearchResult res;
        if (btree_search(&ot->clustered, pk, &res) != MYDB_OK) return MYDB_ERR;
        if (!res.found) return MYDB_ERR_NOT_FOUND;
        pos.page_no = res.page_no;
        pos.slot_no = res.slot_no;

        page = bp_fetch_page(&se->bp, ot->id, pos.page_no, BP_LATCH_X, BP_FETCH_READ, &fi_page);
        if (!page) return MYDB_ERR;
        if (page_get_record(page, pos.slot_no, &data_off, &data_sz) != MYDB_OK) {
            bp_release_page(&se->bp, fi_page, BP_LATCH_X, 0);
            return MYDB_ERR;
        }
    }

    /* 2. copy the row out */
    const uint8_t *rec  = page + data_off;
    uint16_t       klen = ((uint16_t)rec[0] << 8) | rec[1];
    uint16_t       voff = 2 + klen + 2;
    Row row;
    memset(&row, 0, sizeof(row));
    deserialize_row_value(rec + voff, data_sz - voff, rel, &row);

    /* 3. delete the secondary entries. An entry already gone counts as
     * deleted. On a real failure the rest are still tried and the row is
     * still removed, so only entries with no row can be left behind. */
    int rc = MYDB_OK;
    for (int i = 0; i < rel->num_secondary_indexes; i++) {
        int ci = rel->secondary_col_idx[i];
        /* a NULL has no index entry; deleting "its" key would remove
         * another row's entry for 0 (T-035) */
        if (row.cols[ci].is_null) continue;
        /* this row's entry only: (value, PK) (T-036) */
        int rc_i = btree_delete(&ot->secondary[i], &row.cols[ci], pk);
        if (rc_i != MYDB_OK && rc_i != MYDB_ERR_NOT_FOUND) rc = rc_i;
    }

    /* 4. remove the clustered slot (cannot fail: page pinned, slot checked) */
    int del_rc = page_delete_record(page, pos.slot_no);
    assert(del_rc == MYDB_OK);
    (void)del_rc;
    bp_release_page(&se->bp, fi_page, BP_LATCH_X, 1);

    return rc;
}

/* ------------------------------------------------------------------ */
/*  DML — UPDATE                                                        */
/*                                                                      */
/*  v3: Validate-before-delete (UNIQUE / FK checks) and schema updates */
/*  have moved to partition_manager.  This function performs the pure  */
/*  delete-old + insert-new B+ tree operation.                         */
/* ------------------------------------------------------------------ */

int storage_update(StorageEngine *se, RelationDef *rel,
                   RID rid, Row *new_row, uint64_t trx_id)
{
    if (!se || !se->initialized || !rel || !new_row) return MYDB_ERR;

    OpenTable *ot = open_table(se, rel);
    if (!ot) return MYDB_ERR;

    uint8_t  old_rec[PAGE_SIZE];
    uint16_t old_rec_len;
    if (read_record_by_rid(se, ot, rid, old_rec, &old_rec_len) != MYDB_OK)
        return MYDB_ERR;

    Value old_pk;
    record_get_pk(old_rec, rel->columns[rel->pk_col_idx].type, &old_pk);

    uint16_t klen = ((uint16_t)old_rec[0] << 8) | old_rec[1];
    uint16_t voff = 2 + klen + 2;
    Row old_row;
    memset(&old_row, 0, sizeof(old_row));
    deserialize_row_value(old_rec + voff, old_rec_len - voff, rel, &old_row);

    /*
     * Validate-before-delete: if any UNIQUE key changes to a value that
     * already exists for another live row, fail the update without
     * touching the existing data.
     * v3: FK and PK duplicate checks are done by partition_manager before
     * calling here; only secondary UNIQUE conflicts are checked at this
     * level because storage owns the secondary index state.
     */
    const Value *new_pk = &new_row->cols[rel->pk_col_idx];
    int pk_changed = (value_compare(&old_pk, new_pk) != 0);
    if (pk_changed) {
        BTreeSearchResult res;
        if (btree_search(&ot->clustered, new_pk, &res) == MYDB_OK && res.found)
            return MYDB_ERR_DUPLICATE;
    }

    int sec_changed[MAX_SECONDARY_IDX] = {0};
    for (int i = 0; i < rel->num_secondary_indexes; i++) {
        int ci = rel->secondary_col_idx[i];
        /*
         * Did the column change, counting NULL as its own state?
         * value_compare() sees only the encoded value, and a NULL Value
         * encodes as 0, so NULL -> 0 would look unchanged. NULLs have no
         * index entry (T-035), so a change between NULL and a value must
         * be seen.
         */
        const Value *old_v = &old_row.cols[ci];
        const Value *new_v = &new_row->cols[ci];
        if (old_v->is_null || new_v->is_null)
            sec_changed[i] = (old_v->is_null != new_v->is_null);
        else
            sec_changed[i] = (value_compare(old_v, new_v) != 0);
        /* a NULL is never a duplicate: it gets no index entry (T-035).
         * Only a UNIQUE index rejects a value another row has; in a
         * non-unique index rows may share it (T-036). */
        if (sec_changed[i] && !new_row->cols[ci].is_null &&
            rel->columns[ci].is_unique) {
            BTreeSearchResult res;
            if (btree_search(&ot->secondary[i], &new_row->cols[ci], &res) == MYDB_OK
                && res.found)
                return MYDB_ERR_DUPLICATE;
        }
    }

    /*
     * An entry is rewritten when its column changed, or when the PK
     * changed: the entry holds the PK (T-033), so after a PK change even
     * an unchanged column's entry points to the old PK. The duplicate
     * check above stays on sec_changed only: with an unchanged value the
     * search would find this row's own entry.
     */
    for (int i = 0; i < rel->num_secondary_indexes; i++) {
        if (!sec_changed[i] && !pk_changed) continue;
        int ci = rel->secondary_col_idx[i];
        if (old_row.cols[ci].is_null) continue;   /* NULL had no entry (T-035) */
        btree_delete(&ot->secondary[i], &old_row.cols[ci], &old_pk);   /* (value, old PK) */
    }
    btree_delete(&ot->clustered, &old_pk, NULL);

    uint8_t  new_rec[PAGE_SIZE];
    uint16_t new_rec_len = build_clustered_record(rel, new_row, trx_id, new_rec);
    RID new_rid;
    int rc = btree_insert(&ot->clustered, new_pk, new_rec, new_rec_len, &new_rid);
    if (rc != MYDB_OK) return rc;

    for (int i = 0; i < rel->num_secondary_indexes; i++) {
        if (!sec_changed[i] && !pk_changed) continue;
        int ci = rel->secondary_col_idx[i];
        if (new_row->cols[ci].is_null) continue;  /* NULLs are not indexed (T-035) */
        uint8_t  srec[SEC_REC_MAX];
        uint16_t slen = build_secondary_record(&new_row->cols[ci], new_pk, srec);
        rc = btree_insert(&ot->secondary[i], &new_row->cols[ci], srec, slen, NULL);
        if (rc != MYDB_OK) return rc;
    }

    return MYDB_OK;
}

/* ------------------------------------------------------------------ */
/*  DQL — storage_get_by_index                                         */
/* ------------------------------------------------------------------ */

Row *storage_get_by_index(StorageEngine *se, RelationDef *rel,
                           int col_idx, Value *key)
{
    if (!se || !se->initialized || !rel || !key) return NULL;

    /* Find which secondary index covers col_idx */
    int sec_idx = -1;
    for (int i = 0; i < rel->num_secondary_indexes; i++) {
        if (rel->secondary_col_idx[i] == (uint8_t)col_idx) {
            sec_idx = i;
            break;
        }
    }
    if (sec_idx < 0) return NULL;   /* col has no secondary index */

    OpenTable *ot = open_table(se, rel);
    if (!ot) return NULL;

    /* Step 1: descend secondary tree → secondary record {klen, key, pklen, pk} */
    BTreeSearchResult sec_res;
    if (btree_search(&ot->secondary[sec_idx], key, &sec_res) != MYDB_OK) return NULL;
    if (!sec_res.found) return NULL;

    int fi_sec_page;
    uint8_t *sec_page = bp_fetch_page(&se->bp, ot->id, sec_res.page_no, BP_LATCH_S, BP_FETCH_READ, &fi_sec_page);
    if (!sec_page) return NULL;

    uint16_t doff, dsz;
    if (page_get_record(sec_page, sec_res.slot_no, &doff, &dsz) != MYDB_OK) {
        bp_release_page(&se->bp, fi_sec_page, BP_LATCH_S, 0);
        return NULL;
    }

    /* Parse the PK out of the secondary record: [klen:2][key][pk] */
    Value pk;
    secondary_record_get_pk(sec_page + doff, rel->columns[col_idx].type,
                            rel->columns[rel->pk_col_idx].type, &pk);
    bp_release_page(&se->bp, fi_sec_page, BP_LATCH_S, 0);

    /* Step 2: fetch the full row from the clustered tree by its PK. The
     * returned row's rid is where the row is now, so a following
     * pm_update / pm_delete by that rid acts on the right row. */
    return storage_get_by_pk(se, rel, &pk);
}

/* ------------------------------------------------------------------ */
/*  DQL — storage_scan_by_index                                        */
/* ------------------------------------------------------------------ */

Cursor *storage_scan_by_index(StorageEngine *se, RelationDef *rel,
                               int col_idx, Value *lo)
{
    if (!se || !se->initialized || !rel) return NULL;

    /* Find the secondary index that covers col_idx. */
    int sec_idx = -1;
    for (int i = 0; i < rel->num_secondary_indexes; i++) {
        if (rel->secondary_col_idx[i] == (uint8_t)col_idx) {
            sec_idx = i;
            break;
        }
    }
    if (sec_idx < 0) return NULL;   /* col has no secondary index */

    OpenTable *ot = open_table(se, rel);
    if (!ot) return NULL;

    StorageScan *sc = (StorageScan *)malloc(sizeof(StorageScan));
    if (!sc) return NULL;

    memset(sc, 0, sizeof(StorageScan));
    sc->se      = se;
    sc->ot      = ot;
    sc->rel     = rel;
    sc->sec_idx = sec_idx;

    int rc = lo
        ? btree_cursor_open_at(&ot->secondary[sec_idx], lo, &sc->btree_cur)
        : btree_cursor_open   (&ot->secondary[sec_idx], &sc->btree_cur);
    if (rc != MYDB_OK) { free(sc); return NULL; }

    ot->n_cursors++;   /* the entry stays open while the cursor is */
    return (Cursor *)sc;
}

/* ------------------------------------------------------------------ */
/*  DQL — storage_get_by_pk                                            */
/* ------------------------------------------------------------------ */

Row *storage_get_by_pk(StorageEngine *se, RelationDef *rel, Value *pk)
{
    if (!se || !se->initialized || !rel || !pk) return NULL;

    OpenTable *ot = open_table(se, rel);
    if (!ot) return NULL;

    BTreeSearchResult res;
    if (btree_search(&ot->clustered, pk, &res) != MYDB_OK) return NULL;
    if (!res.found) return NULL;

    int fi_page;
    uint8_t *page = bp_fetch_page(&se->bp, ot->id, res.page_no, BP_LATCH_S, BP_FETCH_READ, &fi_page);
    if (!page) return NULL;

    uint16_t data_off, data_sz;
    if (page_get_record(page, res.slot_no, &data_off, &data_sz) != MYDB_OK) {
        bp_release_page(&se->bp, fi_page, BP_LATCH_S, 0);
        return NULL;
    }

    uint8_t rec[PAGE_SIZE];
    memcpy(rec, page + data_off, data_sz);
    bp_release_page(&se->bp, fi_page, BP_LATCH_S, 0);

    uint16_t klen = ((uint16_t)rec[0] << 8) | rec[1];
    uint16_t voff = 2 + klen + 2;

    static Row result;
    memset(&result, 0, sizeof(result));
    deserialize_row_value(rec + voff, data_sz - voff, rel, &result);
    result.rid.page_no = res.page_no;
    result.rid.slot_no = res.slot_no;
    return &result;
}

/* ------------------------------------------------------------------ */
/*  DQL — scan cursor                                                   */
/* ------------------------------------------------------------------ */

Cursor *storage_scan(StorageEngine *se, RelationDef *rel)
{
    if (!se || !se->initialized || !rel) return NULL;

    OpenTable *ot = open_table(se, rel);
    if (!ot) return NULL;

    StorageScan *sc = (StorageScan *)malloc(sizeof(StorageScan));
    if (!sc) return NULL;

    memset(sc, 0, sizeof(StorageScan));
    sc->ot      = ot;
    sc->rel     = rel;
    sc->sec_idx = -1;   /* clustered scan */

    if (btree_cursor_open(&ot->clustered, &sc->btree_cur) != MYDB_OK) {
        free(sc);
        return NULL;
    }

    ot->n_cursors++;   /* the entry stays open while the cursor is */
    return (Cursor *)sc;
}

Cursor *storage_scan_from(StorageEngine *se, RelationDef *rel, Value *lo)
{
    if (!se || !se->initialized || !rel || !lo) return NULL;

    OpenTable *ot = open_table(se, rel);
    if (!ot) return NULL;

    StorageScan *sc = (StorageScan *)malloc(sizeof(StorageScan));
    if (!sc) return NULL;

    memset(sc, 0, sizeof(StorageScan));
    sc->ot      = ot;
    sc->rel     = rel;
    sc->sec_idx = -1;   /* clustered scan */

    if (btree_cursor_open_at(&ot->clustered, lo, &sc->btree_cur) != MYDB_OK) {
        free(sc);
        return NULL;
    }

    ot->n_cursors++;   /* the entry stays open while the cursor is */
    return (Cursor *)sc;
}

Row *cursor_next(Cursor *cur)
{
    if (!cur) return NULL;
    StorageScan *sc = (StorageScan *)cur;

    if (sc->sec_idx < 0) {
        /* ---- Clustered scan ---- */
        uint16_t len;
        if (btree_cursor_next(&sc->btree_cur, sc->rec_buf, &len) != MYDB_OK)
            return NULL;

        uint16_t klen = ((uint16_t)sc->rec_buf[0] << 8) | sc->rec_buf[1];
        uint16_t voff = 2 + klen + 2;

        memset(&sc->current_row, 0, sizeof(Row));
        deserialize_row_value(sc->rec_buf + voff, len - voff,
                              sc->rel, &sc->current_row);
        sc->current_row.rid.page_no = sc->btree_cur.last_page_no;
        sc->current_row.rid.slot_no = sc->btree_cur.last_slot;
        return &sc->current_row;
    }

    /* ---- Secondary index scan ----
     *
     * Step 1: advance the secondary index cursor to get the next
     *         secondary record: [klen:2BE][key][pk]
     * Step 2: parse the PK out of the secondary record.
     * Step 3: fetch the full row from the clustered index by that PK.
     *
     * An entry whose row is gone is skipped, not treated as the end of
     * the scan. storage_delete can leave one behind when a secondary
     * delete fails (it still removes the row, see there).
     */
    for (;;) {
        uint16_t sec_len;
        if (btree_cursor_next(&sc->btree_cur, sc->rec_buf, &sec_len) != MYDB_OK)
            return NULL;

        Value pk;
        int ci = sc->rel->secondary_col_idx[sc->sec_idx];
        secondary_record_get_pk(sc->rec_buf, sc->rel->columns[ci].type,
                                sc->rel->columns[sc->rel->pk_col_idx].type, &pk);

        /* storage_get_by_pk returns its own static Row; copy it into the
         * cursor so the row stays valid until the next cursor_next. */
        Row *r = storage_get_by_pk(sc->se, sc->rel, &pk);
        if (r) {
            sc->current_row = *r;
            return &sc->current_row;
        }

        /* NULL is either "no such row" or a read error. Only the first
         * is skipped; on an error the scan stops as before. */
        BTreeSearchResult res;
        if (btree_search(&sc->ot->clustered, &pk, &res) != MYDB_OK || res.found)
            return NULL;
    }
}

void cursor_close(Cursor *cur)
{
    if (!cur) return;
    StorageScan *sc = (StorageScan *)cur;
    btree_cursor_close(&sc->btree_cur);
    sc->ot->n_cursors--;
    free(sc);
}

/* Fetch a full row by its Record ID.
 * Used by partition_manager for FK constraint resolution. */
Row *storage_get_by_rid(StorageEngine *se, RelationDef *rel, RID rid)
{
    if (!se || !rel) return NULL;
    OpenTable *ot = open_table(se, rel);
    if (!ot) return NULL;

    uint8_t  rec[PAGE_SIZE];
    uint16_t rec_len;
    if (read_record_by_rid(se, ot, rid, rec, &rec_len) != MYDB_OK) return NULL;

    uint16_t klen = ((uint16_t)rec[0] << 8) | rec[1];
    uint16_t voff = 2 + klen + 2;

    static Row result;
    memset(&result, 0, sizeof(result));
    deserialize_row_value(rec + voff, rec_len - voff, rel, &result);
    result.rid = rid;
    return &result;
}

/* ------------------------------------------------------------------ */
/*  Page-count query                                                    */
/*                                                                      */
/*  partition_manager calls this before and after DDL/DML operations   */
/*  to compute the page delta for quota tracking:                      */
/*    pages_before = storage_table_page_count(se, rel);               */
/*    storage_insert(se, rel, row, trx_id, &rid);                     */
/*    delta = storage_table_page_count(se, rel) - pages_before;       */
/*    cat_track_alloc(catalog, delta * PAGE_SIZE);                     */
/*                                                                      */
/*  It opens the table if it is not open yet, so the count is always   */
/*  the real file size. Returning 0 for a table not opened yet made     */
/*  the first write after a restart charge the whole file again        */
/*  (review finding 4, 2026-12-01).                                     */
/* ------------------------------------------------------------------ */

uint32_t storage_table_page_count(StorageEngine *se, const RelationDef *rel)
{
    if (!se || !rel) return 0;
    OpenTable *ot = open_table(se, rel);
    if (!ot) return 0;
    return table_file(se, ot->id)->num_pages;
}
