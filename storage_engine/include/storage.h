#ifndef STORAGE_H
#define STORAGE_H

#include "common.h"
#include "relation_def.h"
#include "btree.h"
#include "disk_manager.h"
#include "buffer_pool.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * storage.h — stateless storage engine (v3).
 *
 * StorageEngine is a plain struct: one instance per PartitionCtx, owned
 * by PartitionCtx (partition_manager).  There is NO global singleton.
 *
 * Responsibilities (storage_engine only):
 *   - Buffer pool (LRU frame cache)
 *   - Open-table cache (BTree handles, and the table files by table_id)
 *   - Raw B+ tree insert / delete / search
 *   - Path building from the filesystem context stored in the struct
 *
 * NOT in storage_engine (moved to partition_manager):
 *   - Catalog (quota, schema registry)
 *   - SchemaFile (RelationDef persistence)
 *   - TransactionManager (begin / commit / rollback)
 *   - StatsFile (optimizer statistics)
 *   - FK constraint checks
 *   - NOT NULL / UNIQUE validation
 *   - Schema-stat updates (num_rows, num_pages, auto_incr_counter)
 *
 * Usage (called by partition_manager). A StorageEngine is ~67 MB (the
 * buffer pool), too big for the stack, so it lives on the heap (in
 * practice embedded in a PartitionCtx, see pctx_init). It is 4 KB-aligned
 * (the buffer pool's page bytes), which malloc/calloc do not give:
 *   StorageEngine *se = aligned_alloc(alignof(StorageEngine),
 *                                     sizeof(StorageEngine));
 *   storage_init(se);                            // sets every field
 *   storage_set_context(se, partition_path);     // once, at partition init
 *   storage_insert(se, rel, row, trx_id, &rid);  // schema rides in rel
 *   storage_shutdown(se);
 *   free(se);
 */

/* ------------------------------------------------------------------ */
/*  One entry in the open-table cache                                   */
/* ------------------------------------------------------------------ */
/*
 * Keyed by table_id alone: ids come from one counter per partition
 * (cat_alloc_table_id) and never change, so an id names one table across
 * all the partition's schemas. The entry used to be keyed by
 * (schema_name, name) and to embed the table's DiskManager; the names are
 * now only used to build the file path (taken from the RelationDef), and
 * the DiskManager lives in OpenTableCache.files.
 *
 * n_cursors: open cursors on the table. A cursor keeps a pointer to its
 * entry, so an entry with n_cursors > 0 is never closed to make room.
 */
typedef struct {
    int         id;             /* table_id: the key, and the id used with the buffer pool */
    BTree       clustered;
    BTree       secondary[MAX_SECONDARY_IDX];
    int         is_open;
    int         n_cursors;      /* storage_scan* add 1, cursor_close takes 1 */
} OpenTable;

/*
 * The files hash: 2^OPEN_TABLE_FILES_BITS slots, at most half of them
 * used (see mydb_hash_table.h), so at most OPEN_TABLE_MAX_FILES files.
 * 4096 slots x 16 B = 64 KB.
 */
#define OPEN_TABLE_FILES_BITS  12
#define OPEN_TABLE_MAX_FILES   (1 << (OPEN_TABLE_FILES_BITS - 1))
static_assert(OPEN_TABLE_MAX_FILES >= MAX_TABLES,
              "the files hash must hold a file for every open table");

/* ------------------------------------------------------------------ */
/*  Open-table cache                                                    */
/* ------------------------------------------------------------------ */
/*
 * entries: the open tables (their B+ tree handles), MAX_TABLES of them.
 *
 * lru: the open entries by entry number, most recently used first. When
 * every entry is in use, open_table closes the least recently used one
 * that has no open cursor. Closing an entry does not touch the buffer
 * pool: the table's pages, dirty or not, stay there and are written by
 * eviction or the commit like any other page (the pool finds the file in
 * files, which keeps it).
 *
 * files: (table_id, 0) -> DiskManager*, the only place a table's
 * DiskManager is kept. Each DiskManager is malloc'd, so its address
 * never changes. The buffer pool finds a page's file here by the page's
 * table_id (bp_init gets &files), so no frame or tree holds a pointer
 * that could go stale. A file is added when its table is first opened
 * and removed (closed and freed) only by DROP TABLE, a failed CREATE
 * TABLE, or shutdown.
 */
typedef struct {
    OpenTable     entries[MAX_TABLES];
    int           num_open;     /* entries with is_open */
    MydbLruList   lru;          /* open entries, MRU first */
    MydbHashTable files;
    int           num_files;    /* DiskManagers in files */
} OpenTableCache;

/* ------------------------------------------------------------------ */
/*  StorageEngine — one per PartitionCtx, no global singleton          */
/* ------------------------------------------------------------------ */
typedef struct StorageEngine {
    /* Filesystem context — the partition root, set once by
     * storage_set_context() at PartitionCtx init.  It never changes for
     * the life of the engine (one StorageEngine per partition).  There is
     * deliberately NO active-schema field: the schema for every operation
     * travels in the RelationDef (rel->owner_schema), so one engine
     * instance is safely shared by all of a partition's connections. */
    char        partition_path[256];

    BufferPool  bp;
    OpenTableCache open;
    int         initialized;
} StorageEngine;

/* ------------------------------------------------------------------ */
/*  Row — one table row                                                 */
/* ------------------------------------------------------------------ */
struct Row {
    uint8_t  num_cols;
    Value    cols[MAX_COLUMNS];
    RID      rid;   /* set by storage_get_by_pk and cursor_next */
};

/* ------------------------------------------------------------------ */
/*  Lifecycle                                                           */
/* ------------------------------------------------------------------ */

/* Initialise the storage engine: zero state, init buffer pool (which
 * allocates its LRU list and page hash). Returns MYDB_ERR if that
 * allocation fails. Call once per PartitionCtx after allocating it. The
 * memory may hold garbage (malloc); every field is set here. To use it
 * again, call storage_shutdown first: calling it again on a live engine
 * loses its open tables and leaks the buffer pool's list and hash. */
int storage_init(StorageEngine *se);

/* Flush all dirty pages, close all open table handles, and free the
 * buffer pool's LRU list and page hash. Call before freeing the
 * PartitionCtx. Returns the flush error if a page could not be written;
 * everything is still freed (the caller is closing the partition). */
int storage_shutdown(StorageEngine *se);

/* Flush every dirty page without closing tables.
 * Called by partition_manager before evicting a schema from Cache 2. */
int storage_flush_all_dirty(StorageEngine *se);

/* Evict all pages from the buffer pool without flushing (used on ROLLBACK).
 * Only the pages of open tables: a closed table's dirty pages survive
 * ROLLBACK (review finding 5). The WAL replaces this path. */
int storage_evict_all(StorageEngine *se);

/* ------------------------------------------------------------------ */
/*  Context management                                                  */
/* ------------------------------------------------------------------ */

/* Set the partition root path.  Called once by partition_manager at
 * PartitionCtx init.  Path-building inside storage.c combines this with
 * each relation's owner_schema, so there is no per-schema context to set. */
void storage_set_context(StorageEngine *se,
                         const char *partition_path);

/* ------------------------------------------------------------------ */
/*  DDL — pure I/O, no schema/catalog side-effects                     */
/* ------------------------------------------------------------------ */

/*
 * Create a new relation file: page 0 (the file header) and one empty
 * root page per B+ tree (clustered + each UNIQUE index). Sets
 * rel->root_page_no and rel->secondary_root_page_no[]; a root never moves
 * afterwards. The roots are made through the buffer pool and left dirty:
 * the caller's commit writes them. rel->table_id must already be set (it
 * is written into page 0).
 * Does NOT register in SchemaFile or update Catalog — that is the
 * caller's (partition_manager's) responsibility.
 *
 * Returns MYDB_ERR if the file cannot be created, its header written or
 * a root allocated (the file is removed again then).
 */
int storage_create_table(StorageEngine *se, RelationDef *rel);

/*
 * Close the open handle for table_id if cached, close and forget its
 * file, and unlink the file. The names only build the file's path, so
 * the file is removed even if the table was never opened.
 * Does NOT touch SchemaFile or Catalog.
 */
int storage_drop_table(StorageEngine *se, int table_id,
                       const char *schema_name, const char *table_name);

/*
 * Allocate a secondary-index root page, initialise its B+ tree, and
 * backfill all existing clustered rows into it.
 * Registers the index in rel itself (secondary_col_idx,
 * secondary_root_page_no, num_secondary_indexes++), and only after the
 * backfill succeeded: on any error, MYDB_ERR_DUPLICATE included, rel is
 * left unchanged (review finding 8). The caller must not register it.
 * Does NOT flush/persist the updated RelationDef — caller does that.
 */
int storage_add_index(StorageEngine *se, RelationDef *rel, int col_idx);

/* ------------------------------------------------------------------ */
/*  DML — pure B+ tree operations, no FK/schema/catalog side-effects   */
/*                                                                      */
/*  trx_id is stamped into DB_TRX_ID of every affected record.         */
/*  All constraint checking (FK, NOT NULL, UNIQUE) is the caller's job.*/
/* ------------------------------------------------------------------ */

int storage_insert(StorageEngine *se, RelationDef *rel,
                   Row *row, uint64_t trx_id, RID *rid_out);

/* Delete the row whose primary key is pk.
 * rid is where the caller last saw the row (row->rid), used only as a
 * hint: if that slot still holds pk it saves a search, otherwise the row
 * is found by a search. Pass { INVALID_PAGE, 0 } for no hint.
 * Returns MYDB_ERR_NOT_FOUND if no row has that key. If deleting a
 * secondary entry fails, the row is still deleted and the error is
 * returned (an entry with no row is left, which readers skip). */
int storage_delete(StorageEngine *se, RelationDef *rel, Value *pk, RID rid);

int storage_update(StorageEngine *se, RelationDef *rel,
                   RID rid, Row *new_row, uint64_t trx_id);

/* ------------------------------------------------------------------ */
/*  DQL — pure B+ tree lookups and scans                               */
/* ------------------------------------------------------------------ */

Row    *storage_get_by_pk(StorageEngine *se, RelationDef *rel, Value *pk);

Row    *storage_get_by_index(StorageEngine *se, RelationDef *rel,
                              int col_idx, Value *key);

Cursor *storage_scan(StorageEngine *se, RelationDef *rel);

Cursor *storage_scan_from(StorageEngine *se, RelationDef *rel, Value *lo);

Cursor *storage_scan_by_index(StorageEngine *se, RelationDef *rel,
                               int col_idx, Value *lo);

Row  *cursor_next(Cursor *cursor);
void  cursor_close(Cursor *cursor);

/* Fetch a full row by its Record ID.
 * Used by partition_manager for FK constraint resolution (reading the
 * old row before update/delete to check referencing rows).
 * Returns a pointer to an internal static Row, or NULL on error. */
Row *storage_get_by_rid(StorageEngine *se, RelationDef *rel, RID rid);

/* ------------------------------------------------------------------ */
/*  Page-count query (used by partition_manager to track quota delta)  */
/* ------------------------------------------------------------------ */

/* Return the current on-disk page count of rel's table file. Opens the
 * table if it is not open yet. Returns 0 only if the file cannot be
 * opened. */
uint32_t storage_table_page_count(StorageEngine *se, const RelationDef *rel);

#ifdef __cplusplus
}
#endif

#endif /* STORAGE_H */
