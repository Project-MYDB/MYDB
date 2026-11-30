#include "buffer_pool.h"
#include "page.h"
#include <string.h>

/* ------------------------------------------------------------------ */
/*  LRU list helpers                                                  */
/*                                                                    */
/*  lru_order[] stores frame indices. Index 0 = MRU, last = LRU.      */
/*  Moving a frame to MRU: shift everything left one step.            */
/* ------------------------------------------------------------------ */

/* Move frame_idx to the front (MRU position) of the LRU list. */
static void lru_touch(BufferPool *bp, int frame_idx)
{
    /* Find where frame_idx currently sits */
    int pos = -1;
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        if (bp->lru_order[i] == frame_idx) { pos = i; break; }
    }
    if (pos <= 0) return; /* already MRU or not found */

    /* Shift everything before pos one step to the right */
    for (int i = pos; i > 0; i--)
        bp->lru_order[i] = bp->lru_order[i - 1];

    bp->lru_order[0] = frame_idx;
}

/* Add a newly-used frame to the front of the LRU list.
 static void lru_add(BufferPool *bp, int frame_idx)
 {
    Shift everyone right to make room at index 0
    for (int i = BUFFER_POOL_SIZE - 1; i > 0; i--)
        bp->lru_order[i] = bp->lru_order[i - 1];
    bp->lru_order[0] = frame_idx;
} */

/*
 * Find a victim frame for eviction: scan from the LRU end toward MRU,
 * return the first frame with pin_count == 0. Returns -1 if all pinned.
 */
static int lru_find_victim(BufferPool *bp)
{
    for (int i = BUFFER_POOL_SIZE - 1; i >= 0; i--) {
        int fi = bp->lru_order[i];
        if (!bp->keys[fi].is_valid) return fi;       /* empty frame */
        if (bp->keys[fi].pin_count == 0) return fi;  /* unpinned */
    }
    return -1; /* all frames are pinned */
}

/* ------------------------------------------------------------------ */
/*  Find a frame that holds (table_id, page_no). Returns -1 on miss.  */
/* ------------------------------------------------------------------ */
static int find_frame(BufferPool *bp, int table_id, uint32_t page_no)
{
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        if (bp->keys[i].is_valid &&
            bp->keys[i].table_id == table_id &&
            bp->keys[i].page_no  == page_no)
            return i;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/*  Public API                                                        */
/* ------------------------------------------------------------------ */

void bp_init(BufferPool *bp)
{
    /*
     * Zero the keys and DM pointers, but not the page bytes (T-015).
     * Zeroing pages[] would touch the whole pool (64 MB) at start-up, so
     * even an idle partition would use its full pool in RAM. A frame is
     * only read after a load fills it, so its bytes need no clearing.
     */
    memset(bp->keys, 0, sizeof(bp->keys));
    memset(bp->dm,   0, sizeof(bp->dm));
    bp->num_valid = 0;

    /*
     * Initialise LRU list back to front: N-1, N-2, ..., 0.
     * lru_find_victim() takes frames from the back of this list, so new
     * pages land in frame 0, 1, 2, ... in order. find_frame() also walks
     * from frame 0, so a lookup only walks the frames in use instead of
     * every empty frame first (T-014).
     */
    for (int i = 0; i < BUFFER_POOL_SIZE; i++)
        bp->lru_order[i] = BUFFER_POOL_SIZE - 1 - i;
}

uint8_t *bp_fetch_page(BufferPool *bp, DiskManager *dm,
                       int table_id, uint32_t page_no)
{
    /* Refuse to cache page 0 — callers must use disk_read_header directly */
    if (page_no == 0) return NULL;

    /* Cache hit */
    int fi = find_frame(bp, table_id, page_no);
    if (fi >= 0) {
        bp->keys[fi].pin_count++;
        lru_touch(bp, fi);
        return bp->pages[fi];
    }

    /* Cache miss — find a victim frame */
    int victim = lru_find_victim(bp);
    if (victim < 0) return NULL; /* all frames pinned */

    BPFrameKey *k = &bp->keys[victim];

    /*
     * Flush the victim's page to disk if it was modified.
     * Use the victim's own DiskManager — the caller's `dm` belongs to
     * a possibly-different table, and using it would write the victim's
     * bytes into the wrong file.
     */
    if (k->is_valid && k->is_dirty) {
        page_set_checksum(bp->pages[victim]);
        if (disk_write_page(bp->dm[victim], k->page_no, bp->pages[victim]) != MYDB_OK)
            return NULL;
    }

    /* Load the requested page into this frame */
    if (disk_read_page(dm, page_no, bp->pages[victim]) != MYDB_OK)
        return NULL;

    /*
     * Verify checksum on read. Skip verification for freshly-allocated
     * pages (header page_no == 0), which haven't been page_init'd yet —
     * bp_alloc_page returns those zeroed pages so the caller can init them.
     */
    PageHeader phdr;
    page_read_header(bp->pages[victim], &phdr);
    if (phdr.page_no != 0 && page_verify_checksum(bp->pages[victim]) != MYDB_OK)
        return NULL;

    k->page_no   = page_no;
    k->table_id  = table_id;
    k->pin_count = 1;
    k->is_dirty  = 0;
    k->is_valid  = 1;
    bp->dm[victim] = dm;

    if (bp->num_valid < BUFFER_POOL_SIZE) bp->num_valid++;
    lru_touch(bp, victim);   /* promotes victim to MRU */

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
        page_set_checksum(bp->pages[fi]);
        if (disk_write_page(bp->dm[fi], k->page_no, bp->pages[fi]) != MYDB_OK)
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

        page_set_checksum(bp->pages[i]);
        if (disk_write_page(bp->dm[i], k->page_no, bp->pages[i]) != MYDB_OK) {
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

        page_set_checksum(bp->pages[i]);
        if (disk_write_page(bp->dm[i], k->page_no, bp->pages[i]) != MYDB_OK) {
            rc = MYDB_ERR;
            continue;
        }
        k->is_dirty = 0;
    }
    return rc;
}

uint8_t *bp_alloc_page(BufferPool *bp, DiskManager *dm,
                       int table_id, uint32_t *page_no)
{
    /* Allocate a new page on disk (disk_alloc_page writes a zeroed page) */
    uint32_t new_pno;
    if (disk_alloc_page(dm, &new_pno) != MYDB_OK) return NULL;

    /* Now load it into a frame through the normal fetch path */
    uint8_t *data = bp_fetch_page(bp, dm, table_id, new_pno);
    if (!data) return NULL;

    *page_no = new_pno;
    return data;
}

int bp_evict_table(BufferPool *bp, int table_id)
{
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        if (!bp->keys[i].is_valid) continue;
        if (bp->keys[i].table_id != table_id) continue;
        if (bp->keys[i].pin_count > 0) return MYDB_ERR; /* still in use */

        /* Evict: just invalidate — caller must flush first.
         * Only the key and DM pointer are cleared; the page bytes stay
         * until a later load overwrites them. */
        memset(&bp->keys[i], 0, sizeof(BPFrameKey));
        bp->dm[i] = NULL;
    }
    return MYDB_OK;
}
