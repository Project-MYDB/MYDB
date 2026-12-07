#include "buffer_pool.h"
#include "page.h"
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
 * return the first frame with pin_count == 0. Returns -1 if all pinned.
 */
static int lru_find_victim(BufferPool *bp)
{
    for (int fi = bp->lru.tail; fi != MYDB_LRU_LIST_NONE; fi = bp->lru.prev[fi]) {
        if (!bp->keys[fi].is_valid) return fi;       /* empty frame */
        if (bp->keys[fi].pin_count == 0) return fi;  /* unpinned */
    }
    return -1; /* all frames are pinned */
}

/* ------------------------------------------------------------------ */
/*  Find a frame that holds (table_id, page_no). Returns -1 on miss.  */
/*  A hash lookup of a few slots, not a walk over every frame (T-017). */
/* ------------------------------------------------------------------ */
static int find_frame(BufferPool *bp, int table_id, uint32_t page_no)
{
    return mydb_hash_table_find_frame(&bp->page_hash, table_id, page_no);   /* -1 on miss */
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
 * touch is_dirty: the caller clears it on success and leaves it set on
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

/*
 * Clear frame fi: clear its key (is_valid = 0) and remove its entry from
 * the hash table, so no lookup finds the old page in it. The page bytes
 * are not touched; a later load overwrites them. The frame keeps its
 * place in the LRU list; lru_find_victim() takes such frames first.
 */
static void bp_clear_frame(BufferPool *bp, int fi)
{
    BPFrameKey *k = &bp->keys[fi];
    if (!k->is_valid) return;
    mydb_hash_table_remove(&bp->page_hash, k->table_id, k->page_no);
    memset(k, 0, sizeof(BPFrameKey));
    bp->num_valid--;
}

/*
 * Take a frame for a new page: the LRU unpinned frame, written out
 * first if it is dirty, then cleared. Returns -1 if every frame is
 * pinned or the dirty victim could not be written (it is then left as
 * it was). Shared by bp_fetch_page and bp_alloc_page.
 */
static int bp_acquire_frame(BufferPool *bp)
{
    int victim = lru_find_victim(bp);
    if (victim < 0) return -1; /* all frames pinned */

    /*
     * Flush the victim's page to disk if it was modified.
     * Use the victim's own file, found by the victim's table_id — the
     * caller's table is possibly a different one, and its file would get
     * the victim's bytes.
     */
    const BPFrameKey *k = &bp->keys[victim];
    if (k->is_valid && k->is_dirty) {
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
    k->page_no   = page_no;
    k->table_id  = table_id;
    k->pin_count = 1;
    k->is_dirty  = (uint8_t)dirty;
    k->is_valid  = 1;
    mydb_hash_table_add_frame(&bp->page_hash, table_id, page_no, fi);

    /* the frame was emptied by bp_acquire_frame, so this counts it once */
    bp->num_valid++;
    mydb_lru_list_move_to_front(&bp->lru, fi);   /* promotes it to MRU */
}

/* ------------------------------------------------------------------ */
/*  Public API                                                        */
/* ------------------------------------------------------------------ */

int bp_init(BufferPool *bp, const MydbHashTable *files)
{
    if (!files) return MYDB_ERR;
    bp->files = files;
    /*
     * Zero the keys, but not the page bytes (T-015).
     * Zeroing pages[] would touch the whole pool (64 MB) at start-up, so
     * even an idle partition would use its full pool in RAM. A frame is
     * only read after a load fills it, so its bytes need no clearing.
     */
    memset(bp->keys, 0, sizeof(bp->keys));
    bp->num_valid = 0;
    /* no frame is valid, so no entries */
    if (mydb_hash_table_init(&bp->page_hash, BP_HASH_BITS) != MYDB_OK)
        return MYDB_ERR;

    /*
     * Initialise LRU list back to front: head N-1, N-2, ..., tail 0.
     * lru_find_victim() takes frames from the tail of this list, so new
     * pages land in frame 0, 1, 2, ... in order. This mattered when
     * find_frame() walked from frame 0: a lookup then only walked the
     * frames in use instead of every empty frame first (T-014). find_frame()
     * is a hash lookup now (T-017); the fill order is kept, it costs nothing.
     */
    if (mydb_lru_list_init(&bp->lru, BUFFER_POOL_SIZE) != MYDB_OK) {
        mydb_hash_table_destroy(&bp->page_hash);
        return MYDB_ERR;
    }
    for (int f = 0; f < BUFFER_POOL_SIZE; f++)
        mydb_lru_list_push_front(&bp->lru, f);
    return MYDB_OK;
}

void bp_destroy(BufferPool *bp)
{
    mydb_lru_list_destroy(&bp->lru);
    mydb_hash_table_destroy(&bp->page_hash);
}

uint8_t *bp_fetch_page(BufferPool *bp, int table_id, uint32_t page_no)
{
    /* Refuse to cache page 0 — callers must use disk_read_header directly */
    if (page_no == 0) return NULL;

    /* Cache hit */
    int fi = find_frame(bp, table_id, page_no);
    if (fi >= 0) {
        bp->keys[fi].pin_count++;
        mydb_lru_list_move_to_front(&bp->lru, fi);
        return bp->pages[fi];
    }

    /* Cache miss — the page is read from its table's file. Looked up
     * before a victim is chosen, so a missing file evicts nothing. */
    DiskManager *dm = file_of(bp, table_id);
    if (!dm) return NULL;

    /* find a victim frame (written out if dirty, then cleared) */
    int victim = bp_acquire_frame(bp);
    if (victim < 0) return NULL;

    /* Load the requested page into this frame */
    if (disk_read_page(dm, page_no, bp->pages[victim]) != MYDB_OK)
        return NULL;

    /*
     * Verify checksum on read, for every page. A new page is made in the
     * pool by bp_alloc_page and never read from disk before it was
     * written with a checksum, so a page that reads as all zeros (wiped,
     * or never written) is an error, not an empty page (review finding 13).
     */
    if (page_verify_checksum(bp->pages[victim]) != MYDB_OK)
        return NULL;

    bp_set_frame_page(bp, victim, table_id, page_no, 0);
    return bp->pages[victim];
}

int bp_unpin_page(BufferPool *bp, int table_id, uint32_t page_no, int dirty)
{
    int fi = find_frame(bp, table_id, page_no);
    if (fi < 0) return MYDB_ERR;
    if (bp->keys[fi].pin_count == 0) return MYDB_ERR;

    bp->keys[fi].pin_count--;
    if (dirty) bp->keys[fi].is_dirty = 1;
    return MYDB_OK;
}

int bp_flush_page(BufferPool *bp, int table_id, uint32_t page_no)
{
    int fi = find_frame(bp, table_id, page_no);
    if (fi < 0) return MYDB_OK; /* not in cache — nothing to flush */

    BPFrameKey *k = &bp->keys[fi];
    if (k->is_dirty) {
        if (write_frame(bp, fi) != MYDB_OK)
            return MYDB_ERR;
        k->is_dirty = 0;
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
        if (!k->is_valid) continue;
        if (k->table_id != table_id) continue;
        if (!k->is_dirty) continue;

        if (write_frame(bp, i) != MYDB_OK) {
            rc = MYDB_ERR;
            /* leave is_dirty = 1 so a later flush can retry this page */
            continue;
        }
        k->is_dirty = 0;
    }
    return rc;
}

int bp_flush_dirty_all(BufferPool *bp)
{
    int rc = MYDB_OK;
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        BPFrameKey *k = &bp->keys[i];
        if (!k->is_valid || !k->is_dirty) continue;

        if (write_frame(bp, i) != MYDB_OK) {
            rc = MYDB_ERR;
            continue;
        }
        k->is_dirty = 0;
    }
    return rc;
}

uint8_t *bp_alloc_page(BufferPool *bp, int table_id, uint32_t *page_no)
{
    DiskManager *dm = file_of(bp, table_id);
    if (!dm) return NULL;

    /* Allocate a new page on disk (disk_alloc_page writes a zeroed page) */
    uint32_t new_pno;
    if (disk_alloc_page(dm, &new_pno) != MYDB_OK) return NULL;

    /*
     * Make the page in the pool, without reading back the zeros just
     * written: a zeroed frame, dirty, so it is written with a checksum
     * like any other page (review finding 13). The caller runs page_init
     * (or copies a page over it). This is what WAL redo will need too: a
     * new page is created in the pool, not read.
     */
    int fi = bp_acquire_frame(bp);
    if (fi < 0) return NULL;
    memset(bp->pages[fi], 0, PAGE_SIZE);
    bp_set_frame_page(bp, fi, table_id, new_pno, 1);

    *page_no = new_pno;
    return bp->pages[fi];
}

int bp_evict_table(BufferPool *bp, int table_id)
{
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        if (!bp->keys[i].is_valid) continue;
        if (bp->keys[i].table_id != table_id) continue;
        if (bp->keys[i].pin_count > 0) return MYDB_ERR; /* still in use */

        /* Evict: just invalidate — caller must flush first.
         * Only the key and hash entry are cleared (there is no DM
         * pointer per frame any more); the page bytes stay until a later
         * load overwrites them. */
        bp_clear_frame(bp, i);
    }
    return MYDB_OK;
}
