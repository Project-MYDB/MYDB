#ifndef BP_PAGE_HASH_H
#define BP_PAGE_HASH_H

#include <assert.h>    /* static_assert */
#include <stdalign.h>  /* alignas */

#include "common.h"

/*
 * bp_page_hash.h — hash table from (table_id, page_no) to buffer pool frame
 *
 * Open addressing with linear probing: an entry lives in the slot array
 * itself. If its slot is taken, it goes in the next free slot after
 * it (wrapping at the end). A lookup starts at the home slot and walks
 * forward until it finds the page or an empty slot; an empty slot means
 * "the page is not here".
 *
 * Size: twice the buffer pool. The pool holds at most BUFFER_POOL_SIZE
 * pages, so at least half the slots are always empty, even with a full
 * pool, and a lookup stops after 1.5 slots on average for a hit and 2.5
 * for a miss. A power of two, so the slot is picked with a shift, not a
 * division. 8192 slots x 16 B = 128 KB.
 *
 * Remove uses backward shift: the entries after the removed one are
 * moved back into the hole where needed, so no lookup ever stops early
 * at a hole that used to hold an entry (no "deleted" markers).
 *
 * The caller (buffer pool) makes sure a page is added at most once and
 * only removed when present.
 */

#define BP_PAGE_HASH_BITS   13
#define BP_PAGE_HASH_SLOTS  (1 << BP_PAGE_HASH_BITS)      /* 8192 */
#define BP_PAGE_HASH_MASK   (BP_PAGE_HASH_SLOTS - 1)
#define BP_PAGE_HASH_NONE   (-1)                       /* empty slot / not found */

static_assert(BP_PAGE_HASH_SLOTS >= 2 * BUFFER_POOL_SIZE,
              "page hash must have at least twice as many slots as frames");

/* One slot. frame == BP_PAGE_HASH_NONE means the slot is empty. */
typedef struct {
    alignas(16) uint32_t page_no;
    int32_t  table_id;
    int32_t  frame;
    uint32_t reserved;   /* pads the slot to 16 bytes */
} BPPageHashSlot;

static_assert(sizeof(BPPageHashSlot) == 16, "BPPageHashSlot must stay 16 bytes");

typedef struct {
    BPPageHashSlot slots[BP_PAGE_HASH_SLOTS];
} BPPageHash;

/* Make every slot empty. */
void bp_page_hash_init(BPPageHash *h);

/* Return the frame that holds (table_id, page_no), or BP_PAGE_HASH_NONE. */
int bp_page_hash_find(const BPPageHash *h, int32_t table_id, uint32_t page_no);

/* Record that (table_id, page_no) is in frame. The page must not be in
 * the table already. */
void bp_page_hash_add(BPPageHash *h, int32_t table_id, uint32_t page_no, int frame);

/* Forget (table_id, page_no). Does nothing if it is not in the table. */
void bp_page_hash_remove(BPPageHash *h, int32_t table_id, uint32_t page_no);

/* The slot where a lookup for (table_id, page_no) starts. Exposed so
 * tests can build pages that collide. */
uint32_t bp_page_hash_home_slot(int32_t table_id, uint32_t page_no);

#endif /* BP_PAGE_HASH_H */
