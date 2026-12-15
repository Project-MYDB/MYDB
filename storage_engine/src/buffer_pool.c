#include "buffer_pool.h"
#include "bp_frame.h"
#include "bp_hash_lock.h"
#include "bp_lru_lock.h"
#include "page.h"
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/*  LRU list helpers                                                  */
/*                                                                    */
/*  bp->lru is a doubly linked list of frame numbers                  */
/*  (mydb_lru_list.h): lru.head = MRU, lru.tail = LRU. Moving a frame */
/*  to MRU is a few writes instead of a walk and a shift of the whole */
/*  array (T-017).                                                    */
/* ------------------------------------------------------------------ */

/*
 * Find a victim frame for eviction: scan from the LRU end toward MRU,
 * return the first frame with no pin. Returns -1 if all pinned.
 * The caller holds lru_lock.
 */
static int lru_find_victim(BufferPool *bp)
{
    for (int fi = bp->lru.tail; fi != MYDB_LRU_LIST_NONE; fi = bp->lru.prev[fi]) {
        if (!bp_frame_has(&bp->keys[fi], BP_FRAME_VALID)) return fi;  /* empty frame */
        if (bp_frame_get_pin_count(&bp->keys[fi]) == 0) return fi;            /* unpinned */
    }
    return -1; /* all frames are pinned */
}

/* ------------------------------------------------------------------ */
/*  Find a frame that holds (table_id, page_no). Returns -1 on miss.  */
/*  A hash lookup of a few slots, not a walk over every frame (T-017). */
/*  The buckets the lookup walks are held in S while it reads them;   */
/*  the walk stops at the key (bp_hash_find_frame).                    */
/* ------------------------------------------------------------------ */
static int find_frame(BufferPool *bp, int table_id, uint32_t page_no)
{
    BPHashWalk w;
    int fi = bp_hash_find_frame(&bp->page_hash, bp->hash_locks, table_id, page_no, &w);   /* -1 on miss */
    bp_hash_walk_unlock(bp->hash_locks, &w);
    return fi;
}

/*
 * Find (table_id, page_no) and pin its frame before the bucket locks are
 * let go (BP_LATCH_IMPLEMENTATION.pdf, section 14). While the buckets are
 * held in S nobody can take them in X to remove the entry, so the frame
 * cannot be given to another page between the find and the pin; once
 * pinned it cannot be chosen as a victim. Returns the frame, or -1 on
 * miss (nothing pinned).
 */
static int find_and_pin(BufferPool *bp, int table_id, uint32_t page_no)
{
    BPHashWalk w;
    int fi = bp_hash_find_frame(&bp->page_hash, bp->hash_locks, table_id, page_no, &w);
    if (fi >= 0)
        atomic_fetch_add_explicit(&bp->keys[fi].state, BP_FRAME_PIN_ONE, memory_order_acquire);
    bp_hash_walk_unlock(bp->hash_locks, &w);
    return fi;
}

/* Move pinned frame fi to the head of the LRU list (MRU). Done while the
 * frame is pinned: after the unpin it may already hold another page. */
static void lru_touch(BufferPool *bp, int fi)
{
    bp_lru_lock(bp->lru_lock);
    mydb_lru_list_move_to_front(&bp->lru, fi);
    bp_lru_unlock(bp->lru_lock);
}

/* Drop a pin taken by find_and_pin or bp_set_frame_page. */
static void unpin_frame(BPFrameKey *k)
{
    atomic_fetch_sub_explicit(&k->state, BP_FRAME_PIN_ONE, memory_order_release);
}

/*
 * Latch pinned frame fi in `mode`. Getting the latch also means any read
 * of the page into the frame is over: the reading thread holds X for the
 * whole read (section 15). If the bytes are still not valid, that read
 * failed: unlatch, unpin and return -1 (a retry of the read comes with
 * the miss path, section 15). Returns 0 with the frame latched.
 */
static int latch_frame(BufferPool *bp, int fi, BPLatchMode mode)
{
    BPFrameKey *k = &bp->keys[fi];
    bp_latch_lock(&k->latch, mode);
    if (!bp_frame_has(k, BP_FRAME_BYTES_VALID)) {
        bp_latch_unlock(&k->latch, mode);
        unpin_frame(k);
        return -1;
    }
    return 0;
}

/* Add or remove (table_id, page_no) in the page hash, with the buckets
 * its walk passes held in X. */
static void hash_add(BufferPool *bp, int table_id, uint32_t page_no, int fi)
{
    BPHashWalk w;
    bp_hash_walk_lock(&bp->page_hash, bp->hash_locks, table_id, page_no, true, &w);
    mydb_hash_table_add_frame(&bp->page_hash, table_id, page_no, fi);
    bp_hash_walk_unlock(bp->hash_locks, &w);
}

static void hash_remove(BufferPool *bp, int table_id, uint32_t page_no)
{
    BPHashWalk w;
    bp_hash_walk_lock(&bp->page_hash, bp->hash_locks, table_id, page_no, true, &w);
    mydb_hash_table_remove(&bp->page_hash, table_id, page_no);
    bp_hash_walk_unlock(bp->hash_locks, &w);
}

/*
 * The file of table_id, from the owner's `files` table; NULL if the
 * table has none (a caller bug: a table is in `files` while it has
 * pages in the pool).
 */
static DiskManager *file_of(const BufferPool *bp, int table_id)
{
    return (DiskManager *)mydb_hash_table_find_ptr(bp->files, table_id, 0);
}

/*
 * Write frame fi to its table's file, with a fresh checksum. Does not
 * touch DIRTY: the caller clears it on success and leaves it set on
 * failure, so a later flush can retry the page.
 */
static int write_frame(BufferPool *bp, int fi)
{
    const BPFrameKey *k = &bp->keys[fi];
    DiskManager *dm = file_of(bp, k->table_id);
    if (!dm) return MYDB_ERR;
    page_set_checksum(bp->pages[fi]);
    return disk_write_page(dm, k->page_no, bp->pages[fi]);
}

/* The frame's write reached disk: it is clean now. */
static void bp_mark_clean(BPFrameKey *k)
{
    atomic_store_explicit(&k->oldest_modification, 0, memory_order_release);
    atomic_fetch_and_explicit(&k->state, ~BP_FRAME_DIRTY, memory_order_release);
}

/*
 * Clear frame fi: clear its state (no VALID, no pin, no flags), its page
 * identity and its oldest LSN, and remove its entry from the hash table,
 * so no lookup finds the old page in it. The latch is left alone: it is
 * never reset while the pool lives, because another thread may be using
 * it (bp_latch.h), so the key is not memset any more. The page bytes are
 * not touched; a later load overwrites them. The frame keeps its place in
 * the LRU list; lru_find_victim() takes such frames first.
 */
static void bp_clear_frame(BufferPool *bp, int fi)
{
    BPFrameKey *k = &bp->keys[fi];
    if (!bp_frame_has(k, BP_FRAME_VALID)) return;
    hash_remove(bp, k->table_id, k->page_no);
    atomic_store_explicit(&k->state, 0, memory_order_release);
    k->page_no  = 0;
    k->table_id = 0;
    atomic_store_explicit(&k->oldest_modification, 0, memory_order_relaxed);
}

/*
 * Take a frame for a new page: the LRU unpinned frame, written out
 * first if it is dirty, then cleared. Returns -1 if every frame is
 * pinned or the dirty victim could not be written (it is then left as
 * it was). Used by bp_fetch_page on a miss, for a read or a new page.
 */
static int bp_acquire_frame(BufferPool *bp)
{
    /* lru_lock only for the list walk, never across the victim's write */
    bp_lru_lock(bp->lru_lock);
    int victim = lru_find_victim(bp);
    bp_lru_unlock(bp->lru_lock);
    if (victim < 0) return -1; /* all frames pinned */

    /*
     * Flush the victim's page to disk if it was modified.
     * Use the victim's own file, found by the victim's table_id — the
     * caller's table is possibly a different one, and its file would get
     * the victim's bytes.
     */
    BPFrameKey *k = &bp->keys[victim];
    if (bp_frame_has(k, BP_FRAME_VALID | BP_FRAME_DIRTY)) {
        if (write_frame(bp, victim) != MYDB_OK)
            return -1;
    }

    /*
     * Clear the frame before the caller overwrites its bytes (T-037). If
     * the caller's read or checksum fails, the frame is left cleared, not
     * still keyed as the victim page with other bytes in it (a later hit
     * would return wrong bytes, a later flush would write them over the
     * victim on disk). The caller sets the new key only after it succeeds.
     */
    bp_clear_frame(bp, victim);
    return victim;
}

/* Set frame fi to hold page (table_id, page_no): pinned once, in the page hash, at MRU. */
static void bp_set_frame_page(BufferPool *bp, int fi, int table_id,
                              uint32_t page_no, int dirty)
{
    BPFrameKey *k = &bp->keys[fi];
    k->page_no  = page_no;
    k->table_id = table_id;
    /* the bytes are already in the frame (read, or zeroed by alloc), so
     * VALID and BYTES_VALID go on together; splitting them comes with the
     * miss path, where the page is put in the hash before it is read */
    uint64_t st = BP_FRAME_VALID | BP_FRAME_BYTES_VALID | BP_FRAME_PIN_ONE;
    if (dirty) st |= BP_FRAME_DIRTY;
    atomic_store_explicit(&k->state, st, memory_order_release);
    hash_add(bp, table_id, page_no, fi);

    lru_touch(bp, fi);   /* promotes it to MRU */
}

/* ------------------------------------------------------------------ */
/*  Public API                                                        */
/* ------------------------------------------------------------------ */

int bp_init(BufferPool *bp, const MydbHashTable *files)
{
    if (!files) return MYDB_ERR;
    bp->files = files;
    /*
     * Clear the keys, but not the page bytes (T-015).
     * Zeroing pages[] would touch the whole pool (64 MB) at start-up, so
     * even an idle partition would use its full pool in RAM. A frame is
     * only read after a load fills it, so its bytes need no clearing.
     * The keys are allocated here, one 64-byte line each, all clear, and
     * each latch is set up once for the life of the pool.
     */
    bp->keys = aligned_alloc(alignof(BPFrameKey), BUFFER_POOL_SIZE * sizeof(BPFrameKey));
    if (!bp->keys) return MYDB_ERR;
    for (int f = 0; f < BUFFER_POOL_SIZE; f++) {
        BPFrameKey *k = &bp->keys[f];
        atomic_init(&k->state, 0);
        k->page_no  = 0;
        k->table_id = 0;
        atomic_init(&k->oldest_modification, 0);
        bp_latch_init(&k->latch);
        memset(k->pad, 0, sizeof(k->pad));
    }
    /* no frame is valid, so no entries */
    if (mydb_hash_table_init(&bp->page_hash, BP_HASH_BITS) != MYDB_OK) {
        free(bp->keys);
        bp->keys = NULL;
        return MYDB_ERR;
    }

    /* One bucket lock per 16 hash slots, each on its own cache line. */
    uint32_t nb = bp_hash_num_buckets(&bp->page_hash);
    bp->hash_locks = aligned_alloc(alignof(BPHashLock), nb * sizeof(BPHashLock));
    if (!bp->hash_locks) {
        mydb_hash_table_destroy(&bp->page_hash);
        free(bp->keys);
        bp->keys = NULL;
        return MYDB_ERR;
    }
    for (uint32_t b = 0; b < nb; b++)
        atomic_init(&bp->hash_locks[b].word, 0);

    /*
     * Initialise LRU list back to front: head N-1, N-2, ..., tail 0.
     * lru_find_victim() takes frames from the tail of this list, so new
     * pages land in frame 0, 1, 2, ... in order. This mattered when
     * find_frame() walked from frame 0: a lookup then only walked the
     * frames in use instead of every empty frame first (T-014). find_frame()
     * is a hash lookup now (T-017); the fill order is kept, it costs nothing.
     */
    if (mydb_lru_list_init(&bp->lru, BUFFER_POOL_SIZE) != MYDB_OK) {
        free(bp->hash_locks);
        bp->hash_locks = NULL;
        mydb_hash_table_destroy(&bp->page_hash);
        free(bp->keys);
        bp->keys = NULL;
        return MYDB_ERR;
    }
    for (int f = 0; f < BUFFER_POOL_SIZE; f++)
        mydb_lru_list_push_front(&bp->lru, f);

    /* The LRU list's spin lock, on its own cache line. */
    bp->lru_lock = aligned_alloc(alignof(BPLruLock), sizeof(BPLruLock));
    if (!bp->lru_lock) {
        mydb_lru_list_destroy(&bp->lru);
        free(bp->hash_locks);
        bp->hash_locks = NULL;
        mydb_hash_table_destroy(&bp->page_hash);
        free(bp->keys);
        bp->keys = NULL;
        return MYDB_ERR;
    }
    atomic_init(&bp->lru_lock->word, 0);
    return MYDB_OK;
}

void bp_destroy(BufferPool *bp)
{
    free(bp->keys);
    bp->keys = NULL;   /* so a second call frees nothing */
    free(bp->hash_locks);
    bp->hash_locks = NULL;
    free(bp->lru_lock);
    bp->lru_lock = NULL;
    mydb_lru_list_destroy(&bp->lru);
    mydb_hash_table_destroy(&bp->page_hash);
}

uint8_t *bp_fetch_page(BufferPool *bp, int table_id, uint32_t page_no,
                       BPLatchMode mode, BPFetchKind kind, int *frame_id)
{
    /* Refuse to cache page 0 — callers must use disk_read_header directly */
    if (page_no == 0) return NULL;
    /* a new page is made to be written: only X makes sense */
    if (kind == BP_FETCH_NEW && mode != BP_LATCH_X) return NULL;

    /* Cache hit (section 14): pin under the bucket locks, move to MRU,
     * then latch */
    int fi = find_and_pin(bp, table_id, page_no);
    if (fi >= 0) {
        /* a page bp_alloc_page just made cannot be in the pool yet: the
         * caller passed a wrong page number */
        if (kind == BP_FETCH_NEW) { unpin_frame(&bp->keys[fi]); return NULL; }
        lru_touch(bp, fi);
        if (latch_frame(bp, fi, mode) != 0) return NULL;
        *frame_id = fi;
        return bp->pages[fi];
    }

    /* Cache miss — the page is read from its table's file (or, for a
     * new page, only checked to exist). Looked up before a victim is
     * chosen, so a missing file evicts nothing. */
    DiskManager *dm = file_of(bp, table_id);
    if (!dm) return NULL;

    /* find a victim frame (written out if dirty, then cleared) */
    int victim = bp_acquire_frame(bp);
    if (victim < 0) return NULL;

    if (kind == BP_FETCH_NEW) {
        /*
         * Make the page in the pool, without reading back the zeros
         * bp_alloc_page wrote: a zeroed frame, dirty, so it is written
         * with a checksum like any other page (review finding 13). The
         * caller runs page_init (or copies a page over it). This is what
         * WAL redo will need too: a new page is created in the pool, not
         * read.
         */
        memset(bp->pages[victim], 0, PAGE_SIZE);
    } else {
        /* Load the requested page into this frame */
        if (disk_read_page(dm, page_no, bp->pages[victim]) != MYDB_OK)
            return NULL;

        /*
         * Verify checksum on read, for every page. A new page is made in
         * the pool (BP_FETCH_NEW) and never read from disk before it was
         * written with a checksum, so a page that reads as all zeros
         * (wiped, or never written) is an error, not an empty page
         * (review finding 13).
         */
        if (page_verify_checksum(bp->pages[victim]) != MYDB_OK)
            return NULL;
    }

    bp_set_frame_page(bp, victim, table_id, page_no, kind == BP_FETCH_NEW);
    /* pinned once by bp_set_frame_page; the bytes are already read, so
     * the latch is free unless another thread found the page meanwhile,
     * and then this waits for it */
    if (latch_frame(bp, victim, mode) != 0) return NULL;
    *frame_id = victim;
    return bp->pages[victim];
}

int bp_release_page(BufferPool *bp, int frame_id, BPLatchMode mode, int dirty)
{
    if (frame_id < 0 || frame_id >= BUFFER_POOL_SIZE) return MYDB_ERR;
    BPFrameKey *k = &bp->keys[frame_id];
    if (bp_frame_get_pin_count(k) == 0) return MYDB_ERR;

    /* DIRTY before the unpin: once the pin is gone the frame may be
     * chosen as a victim, and it must already show it needs a write */
    if (dirty) atomic_fetch_or_explicit(&k->state, BP_FRAME_DIRTY, memory_order_release);
    bp_latch_unlock(&k->latch, mode);   /* unlatch before the last unpin */
    unpin_frame(k);
    return MYDB_OK;
}

int bp_flush_page(BufferPool *bp, int table_id, uint32_t page_no)
{
    int fi = find_frame(bp, table_id, page_no);
    if (fi < 0) return MYDB_OK; /* not in cache — nothing to flush */

    BPFrameKey *k = &bp->keys[fi];
    if (bp_frame_has(k, BP_FRAME_DIRTY)) {
        if (write_frame(bp, fi) != MYDB_OK)
            return MYDB_ERR;
        bp_mark_clean(k);
    }
    return MYDB_OK;
}

int bp_flush_table(BufferPool *bp, int table_id)
{
    /*
     * Try to flush every dirty page belonging to this table even if one
     * write fails. Returning early on the first failure would leave the
     * remaining dirty pages stuck in the buffer pool while the caller
     * (e.g., trx_commit) treats the table as half-flushed.
     */
    int rc = MYDB_OK;
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        BPFrameKey *k = &bp->keys[i];
        if (!bp_frame_has(k, BP_FRAME_VALID)) continue;
        if (k->table_id != table_id) continue;
        if (!bp_frame_has(k, BP_FRAME_DIRTY)) continue;

        if (write_frame(bp, i) != MYDB_OK) {
            rc = MYDB_ERR;
            /* leave DIRTY set so a later flush can retry this page */
            continue;
        }
        bp_mark_clean(k);
    }
    return rc;
}

int bp_flush_dirty_all(BufferPool *bp)
{
    int rc = MYDB_OK;
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        BPFrameKey *k = &bp->keys[i];
        if (!bp_frame_has(k, BP_FRAME_VALID | BP_FRAME_DIRTY)) continue;

        if (write_frame(bp, i) != MYDB_OK) {
            rc = MYDB_ERR;
            continue;
        }
        bp_mark_clean(k);
    }
    return rc;
}

int bp_alloc_page(BufferPool *bp, int table_id, uint32_t *page_no)
{
    *page_no = INVALID_PAGE;
    DiskManager *dm = file_of(bp, table_id);
    if (!dm) return MYDB_ERR;

    /* Allocate a new page on disk (disk_alloc_page writes a zeroed page
     * and sets *page_no only when it succeeds). The page goes into a
     * frame through bp_fetch_page(..., BP_FETCH_NEW, ...). */
    return disk_alloc_page(dm, page_no);
}

int bp_evict_table(BufferPool *bp, int table_id)
{
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        BPFrameKey *k = &bp->keys[i];
        if (!bp_frame_has(k, BP_FRAME_VALID)) continue;
        if (k->table_id != table_id) continue;
        if (bp_frame_get_pin_count(k) > 0) return MYDB_ERR; /* still in use */

        /* Evict: just invalidate — caller must flush first.
         * Only the key and hash entry are cleared (there is no DM
         * pointer per frame any more); the page bytes stay until a later
         * load overwrites them. */
        bp_clear_frame(bp, i);
    }
    return MYDB_OK;
}
