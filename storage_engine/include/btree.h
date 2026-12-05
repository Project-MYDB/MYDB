#ifndef BTREE_H
#define BTREE_H

#include "common.h"
#include "page.h"
#include "buffer_pool.h"

/*
 * btree.h — B+ Tree index
 *
 * Every table has a clustered index keyed on its primary key. Leaf
 * pages of the clustered index store the full serialised row. Internal
 * (non-leaf) pages store (separator_key, child_page_no) pairs.
 *
 * Tables with UNIQUE columns get a unique secondary index (is_secondary=1).
 * Tables with INDEXED (non-unique) columns get a non-unique secondary index
 * (is_secondary=2) — duplicate keys are allowed, all rows with the same key
 * sit adjacent in leaf order.
 * Leaf pages of both secondary index types store (key_value, PK) pairs that
 * point back into the clustered index; a lookup searches the clustered
 * tree for that PK (T-033)
 *
 * On-disk record format — clustered leaf:
 *   [key_len:2B][key_bytes][value_len:2B][value_bytes]
 *
 * On-disk record format — internal node:
 *   [key_len:2B][key_bytes][child_page_no:4B]
 *
 * On-disk record format — secondary leaf:
 *   [key_len:2B][key_bytes][pk_bytes]   key_len covers both (T-033, T-036)
 *
 * A secondary tree orders entries by (key, PK), as InnoDB does, so every
 * entry is different even when rows share a key: entries with the same
 * key sit in PK order, and a delete finds this row's entry exactly. Its
 * internal pages hold (key, PK) separators too.
 *
 * Key serialisation (Value → bytes):
 *   INT      : 4 bytes big-endian int32  (sign-bit flipped for correct sort)
 *   DECIMAL  : 8 bytes big-endian int64  (sign-bit flipped)
 *   VARCHAR  : 2B length + raw bytes
 *   BOOL     : 1 byte
 *   ENUM     : 1 byte
 *   DATE     : 4 bytes big-endian int32
 *   DATETIME : 8 bytes big-endian int64
 */

/* ------------------------------------------------------------------ */
/*  Key — serialised form of a Value for storage and comparison       */
/* ------------------------------------------------------------------ */
typedef struct {
    uint8_t  data[MAX_VARCHAR_LEN + 2]; /* largest possible key: VARCHAR(150) + 2B len */
    uint16_t len;
} BTreeKey;

/* ------------------------------------------------------------------ */
/*  BTree handle — one per index (clustered or secondary)             */
/* ------------------------------------------------------------------ */
typedef struct {
    BufferPool  *bp;
    int          table_id;      /* the pool finds the table's file by this id
                                   (it used to hold a DiskManager *dm too) */
    uint32_t     root_page_no;  /* INVALID_PAGE when tree is empty */
    DataType     key_type;
    DataType     pk_type;       /* secondary trees: type of the PK stored
                                   after the key (T-033); unused when clustered */
    uint8_t      is_secondary;  /* 0 = clustered
                                   1 = unique secondary (UNIQUE col)
                                   2 = non-unique secondary (INDEXED col) */
} BTree;

/*
 * Largest key a tree compares: in a secondary tree, the column key and the
 * PK, each up to VARCHAR(150) + 2B length (T-036).
 */
#define BTREE_MAX_KEY  (2 * (MAX_VARCHAR_LEN + 2))

/* ------------------------------------------------------------------ */
/*  Cursor — iterator for sequential scans                            */
/*                                                                    */
/*  The page directory is maintained in key order, so iterating slots */
/*  0..num_dir_slots-1 walks records in key order. Crossing to the    */
/*  next leaf uses the page-level next_page link.                     */
/* ------------------------------------------------------------------ */
struct Cursor {
    BTree   *tree;
    uint32_t page_no;       /* current leaf page */
    uint16_t next_slot;     /* index of the NEXT slot to return on this page */
    uint8_t  done;          /* 1 = no more records */
    /* set by btree_cursor_next to the position of the last returned record */
    uint32_t last_page_no;
    uint16_t last_slot;
};

/* ------------------------------------------------------------------ */
/*  Search result                                                     */
/* ------------------------------------------------------------------ */
typedef struct {
    uint32_t page_no;
    uint16_t slot_no;
    uint8_t  found;     /* 1 if key matched exactly */
} BTreeSearchResult;

/* --------------------------------------------------------------------*/
/* Key serialisation helpers (used by btree and schema/storage layers) */
/* --------------------------------------------------------------------*/

/* Serialise a Value into a byte key. Returns the number of bytes written. */
uint16_t btree_key_encode(const Value *v, uint8_t *out);

/* Deserialise a byte key back into a Value. */
void btree_key_decode(const uint8_t *data, uint16_t len, DataType type, Value *out);

/* Byte length of the one encoded key at `enc` (VARCHAR reads its 2B length).
 * A secondary entry's key is [column key][PK]; this finds where the PK starts. */
uint16_t btree_key_field_len(const uint8_t *enc, DataType type);

/* Compare two encoded keys of the same type. Returns <0, 0, >0. */
int btree_key_compare(const uint8_t *a, uint16_t alen,
                      const uint8_t *b, uint16_t blen,
                      DataType type);

/* ------------------------------------------------------------------ */
/*  BTree operations                                                  */
/* ------------------------------------------------------------------ */

/* Initialize a BTree handle (does not create any pages). */
void btree_init(BTree *bt, BufferPool *bp,
                int table_id, uint32_t root_page_no,
                DataType key_type, DataType pk_type, uint8_t is_secondary);

/*
 * Search for key in the tree.
 * result->found == 1 if an exact match was found.
 * result->page_no / slot_no point to the leaf position (match or insertion point).
 *
 * Secondary tree: key is the column value only. The search lands on the
 * FIRST entry with that value (several rows can share it), found == 1 if
 * there is one (T-036).
 */
int btree_search(BTree *bt, const Value *key, BTreeSearchResult *result);

/*
 * Insert a record into the tree.
 *   key        : the index key
 *   record     : the full record payload (key already included)
 *   record_len : byte length of record
 *   out_rid    : set to the RID of the inserted record
 *
 * Returns MYDB_ERR_DUPLICATE if the key already exists.
 * Handles leaf splits and internal-node splits recursively.
 */
int btree_insert(BTree *bt, const Value *key,
                 const uint8_t *record, uint16_t record_len,
                 RID *out_rid);

/*
 * Delete the record with the given key (exact match required).
 * Uses lazy deletion — marks the record as deleted in the page.
 * Returns MYDB_ERR_NOT_FOUND if key does not exist.
 *
 * Secondary tree: pk is the row's PK, and only the entry (key, pk) is
 * deleted, not another row's entry with the same key (T-036).
 * Clustered tree: pk is NULL.
 */
int btree_delete(BTree *bt, const Value *key, const Value *pk);

/* Open a cursor positioned at the leftmost (smallest key) leaf record. */
int btree_cursor_open(BTree *bt, Cursor *cur);

/*
 * Open a cursor positioned at the first record with key >= lo.
 * If lo is greater than every key in the tree, the cursor is returned in
 * the done state and the first btree_cursor_next call yields MYDB_ERR_NOT_FOUND.
 * Caller is responsible for any upper-bound check.
 */
int btree_cursor_open_at(BTree *bt, const Value *lo, Cursor *cur);

/*
 * Advance the cursor to the next live record.
 * Fills data_out (must be PAGE_SIZE bytes) and sets *len to the record size.
 * Returns MYDB_OK, or MYDB_ERR_NOT_FOUND when exhausted.
 */
int btree_cursor_next(Cursor *cur, uint8_t *data_out, uint16_t *len);

/* Close the cursor, unpinning any held pages. */
void btree_cursor_close(Cursor *cur);

/* Return the height of the B+ tree (1 = root is a leaf, 2 = root +
 * one level of leaves, ...).  Returns 0 for an empty tree.
 * Used by the CBO to estimate index traversal cost. */
uint8_t btree_compute_height(BTree *bt);

#endif /* BTREE_H */
