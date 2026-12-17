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
 * Choose a victim frame for a miss and pin it (BP_LATCH_IMPLEMENTATION.pdf,
 * section 15, step 2). Scan from the LRU end toward MRU, skipping frames
 * that are pinned or have IO_PROGRESS set. The first clean frame (an
 * empty frame counts as clean) is taken; if there is none, the first
 * dirty one seen. "pin is 0" and taking the pin are one CAS on the state
 * word, so a hit cannot pin the frame between the check and the claim:
 * if it does, the CAS fails and the frame is skipped. The victim is moved
 * to the head while lru_lock is held, so a miss takes that lock once; if
 * the victim is given up later it just sits at the head for a while.
 * Returns the frame, pinned once by us, or -1 if every frame is in use
 * (pinned, or being read or written).
 */
static int lru_claim_victim(BufferPool *bp)
{
    int victim = -1;
    bp_lru_lock(bp->lru_lock);
    /* A scan that saw a free frame but lost every CAS to a hit scans
     * again; only a scan that saw no free frame at all gives up. */
    for (int free_seen = 1; victim < 0 && free_seen; ) {
        int dirty_seen = -1;
        free_seen = 0;
        for (int fi = bp->lru.tail; fi != MYDB_LRU_LIST_NONE; fi = bp->lru.prev[fi]) {
            BPFrameKey *k = &bp->keys[fi];
            uint64_t st = atomic_load_explicit(&k->state, memory_order_acquire);
            if ((st & BP_FRAME_PIN_MASK) || (st & BP_FRAME_IO_PROGRESS)) continue;
            free_seen = 1;
            if (st & BP_FRAME_DIRTY) {              /* costs a write: keep looking */
                if (dirty_seen < 0) dirty_seen = fi;
                continue;
            }
            if (atomic_compare_exchange_strong_explicit(&k->state, &st, st + BP_FRAME_PIN_ONE,
                                                        memory_order_acquire, memory_order_relaxed)) {
                victim = fi;
                break;
            }
        }
        if (victim < 0 && dirty_seen >= 0) {        /* no clean frame: the dirty one */
            BPFrameKey *k = &bp->keys[dirty_seen];
            uint64_t st = atomic_load_explicit(&k->state, memory_order_acquire);
            if (!(st & BP_FRAME_PIN_MASK) && !(st & BP_FRAME_IO_PROGRESS) &&
                atomic_compare_exchange_strong_explicit(&k->state, &st, st + BP_FRAME_PIN_ONE,
                                                        memory_order_acquire, memory_order_relaxed))
                victim = dirty_seen;
        }
    }
    if (victim >= 0)
        mydb_lru_list_move_to_front(&bp->lru, victim);
    bp_lru_unlock(bp->lru_lock);
    return victim;
}

/*
 * Find (table_id, page_no) and pin its frame before the bucket locks are
 * let go (BP_LATCH_IMPLEMENTATION.pdf, section 14). The lookup is a hash
 * lookup of a few slots, not a walk over every frame (T-017); the
 * buckets it walks are held in S, and the walk stops at the key
 * (bp_hash_find_frame). While the buckets are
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

/* Drop a pin taken by find_and_pin or lru_claim_victim. */
static void unpin_frame(BPFrameKey *k)
{
    atomic_fetch_sub_explicit(&k->state, BP_FRAME_PIN_ONE, memory_order_release);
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
static int write_frame_page(BufferPool *bp, int fi)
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
 * Put page (table_id, page_no) into frame fi's bytes: read it from its
 * file and verify its checksum, or for a new page zero the frame. The
 * caller holds the frame's pin and its X latch. Returns MYDB_OK, or
 * MYDB_ERR if the file is missing or the read or the checksum fails.
 */
static int load_frame_page(BufferPool *bp, int fi, int table_id, uint32_t page_no,
                      BPFetchKind kind)
{
    if (kind == BP_FETCH_NEW) {
        /*
         * Make the page in the pool, without reading back the zeros
         * bp_alloc_page wrote: a zeroed frame, dirty, so it is written
         * with a checksum like any other page (review finding 13). The
         * caller runs page_init (or copies a page over it). This is what
         * WAL redo will need too: a new page is created in the pool, not
         * read.
         */
        memset(bp->pages[fi], 0, PAGE_SIZE);
        return MYDB_OK;
    }

    DiskManager *dm = file_of(bp, table_id);
    if (!dm) return MYDB_ERR;

    /* Load the requested page into this frame */
    if (disk_read_page(dm, page_no, bp->pages[fi]) != MYDB_OK)
        return MYDB_ERR;

    /*
     * Verify checksum on read, for every page. A new page is made in the
     * pool (BP_FETCH_NEW) and never read from disk before it was written
     * with a checksum, so a page that reads as all zeros (wiped, or never
     * written) is an error, not an empty page (review finding 13).
     */
    return page_verify_checksum(bp->pages[fi]);
}

/*
 * Latch pinned frame fi in `mode`. Getting the latch also means any read
 * of the page into the frame is over: the reading thread holds X for the
 * whole read (section 15). If the bytes are still not valid, that read
 * failed; the page was left in the hash on purpose (section 15), so this
 * thread reads it again itself: S is let go, X taken, BYTES_VALID
 * checked again in case another thread reread it first, and if not the
 * page is read with IO_PROGRESS set. Returns 0 with the frame latched in
 * `mode`; if the read fails again, unlatches, unpins and returns -1.
 */
static int latch_frame(BufferPool *bp, int fi, BPLatchMode mode)
{
    BPFrameKey *k = &bp->keys[fi];
    bp_latch_lock(&k->latch, mode);
    if (bp_frame_has(k, BP_FRAME_BYTES_VALID)) return 0;

    if (mode != BP_LATCH_X) {
        bp_latch_unlock(&k->latch, mode);
        bp_latch_lock(&k->latch, BP_LATCH_X);
    }
    if (!bp_frame_has(k, BP_FRAME_BYTES_VALID)) {
        /* our pin keeps the frame's page identity from changing */
        atomic_fetch_or_explicit(&k->state, BP_FRAME_IO_PROGRESS, memory_order_relaxed);
        int rc = load_frame_page(bp, fi, k->table_id, k->page_no, BP_FETCH_READ);
        if (rc == MYDB_OK)
            atomic_fetch_or_explicit(&k->state, BP_FRAME_BYTES_VALID, memory_order_release);
        atomic_fetch_and_explicit(&k->state, ~BP_FRAME_IO_PROGRESS, memory_order_release);
        if (rc != MYDB_OK) {
            bp_latch_unlock(&k->latch, BP_LATCH_X);
            unpin_frame(k);
            return -1;
        }
    }
    if (mode != BP_LATCH_X) {
        /* BYTES_VALID stays set now: only a victim's sole pin holder
         * clears it (clear_frame_key), and we hold a pin */
        bp_latch_unlock(&k->latch, BP_LATCH_X);
        bp_latch_lock(&k->latch, mode);
    }
    return 0;
}

/*
 * The WAL rule: a page is written only after the log is durable up to
 * the page's LSN, so recovery can always redo the changes on it. Empty
 * until the WAL is wired in, which fills in the body here; the call is
 * already where it belongs (BP_LATCH_IMPLEMENTATION.pdf, section 16).
 */
static int wal_make_durable(uint64_t lsn)
{
    (void)lsn;
    return MYDB_OK;
}

/* What try_flush_frame found. */
typedef enum {
    FLUSH_CLEAN,    /* clean now (or was): go on to clear_frame_key */
    FLUSH_BUSY,     /* someone holds it X, or writes it: pick another */
    FLUSH_FAILED    /* the write failed: the disk is in trouble */
} FrameFlush;

/*
 * Step 2b (section 16): if the victim holds a dirty page, write it out
 * first, to the victim's own file, found by the victim's table_id — the
 * caller's table is possibly a different one, and its file would get the
 * victim's bytes. The victim is pinned once, by us.
 *
 * The latch is only tried, in SX, never waited for: the thread may hold
 * B+ tree latches on other pages, and two threads splitting pages can
 * each pick a page the other has latched as a victim; if they waited,
 * both would wait forever (PostgreSQL hit exactly this). SX is enough,
 * because every change needs X, so the page cannot change while it is
 * written, and readers in S can go on reading. That relies on the
 * checksum bytes being touched only here (page_set_checksum), not by
 * page_read_header / page_write_header. Every page write (this one and
 * bp_flush_page) holds SX, and SX keeps out every other SX and X, so
 * only one thread writes a page at a time: if another is writing it,
 * try_lock fails and we pick another victim. IO_PROGRESS is still set
 * while we write, so the victim search skips the frame.
 *
 * On success DIRTY and IO_PROGRESS are cleared in one fetch_and; nobody
 * can have changed the page meanwhile, since we held SX. After SX is let
 * go another thread may pin or dirty the page again before
 * clear_frame_key takes its bucket locks; clear_frame_key's recheck
 * catches that, and the write was still useful. On failure DIRTY stays.
 */
static FrameFlush try_flush_frame(BufferPool *bp, int fi)
{
    BPFrameKey *k = &bp->keys[fi];
    if (!bp_frame_has(k, BP_FRAME_VALID | BP_FRAME_DIRTY)) return FLUSH_CLEAN;

    if (!bp_latch_try_lock(&k->latch, BP_LATCH_SX)) return FLUSH_BUSY;

    /* IO_PROGRESS is only set under X or SX, so nobody else has it set
     * now; set it for the victim search */
    uint64_t st = atomic_fetch_or_explicit(&k->state, BP_FRAME_IO_PROGRESS, memory_order_acquire);
    assert(!(st & BP_FRAME_IO_PROGRESS));
    if (!(st & BP_FRAME_DIRTY)) {                 /* written by someone else meanwhile */
        atomic_fetch_and_explicit(&k->state, ~BP_FRAME_IO_PROGRESS, memory_order_release);
        bp_latch_unlock(&k->latch, BP_LATCH_SX);
        return FLUSH_CLEAN;
    }

    PageHeader hdr;
    page_read_header(bp->pages[fi], &hdr);
    int rc = wal_make_durable(hdr.lsn);
    if (rc == MYDB_OK) rc = write_frame_page(bp, fi);   /* sets the checksum, pwrite */

    if (rc == MYDB_OK) {
        atomic_store_explicit(&k->oldest_modification, 0, memory_order_release);
        atomic_fetch_and_explicit(&k->state, ~(BP_FRAME_DIRTY | BP_FRAME_IO_PROGRESS),
                                  memory_order_release);
    } else {
        atomic_fetch_and_explicit(&k->state, ~BP_FRAME_IO_PROGRESS, memory_order_release);
    }
    bp_latch_unlock(&k->latch, BP_LATCH_SX);
    return (rc == MYDB_OK) ? FLUSH_CLEAN : FLUSH_FAILED;
}

/*
 * Step A: take the victim's old page out of the hash. The victim is
 * pinned once, by us. The old page's bucket locks are taken in X, and
 * the victim is checked again: a hit may have found the old page and
 * pinned it (or pinned, changed and let go of it) after lru_claim_victim.
 * While those buckets are held in X nobody can look the old page up, so
 * a pin count of 1 stays 1. Then the entry is removed and VALID and
 * BYTES_VALID cleared; our pin stays, so the victim search skips the
 * frame and, being in no hash entry, nobody else can find it.
 * Returns 0, or -1 if the victim is in use again (nothing changed; the
 * caller unpins it and picks another). A frame that held no page needs
 * nothing.
 *
 * bp_evict_table uses it too, for each page of the table it drops, also
 * pinned once by the caller (through the hash). There the page's changes
 * are thrown away on purpose, so drop_dirty lets a DIRTY page be cleared
 * (DIRTY is cleared with VALID); the miss path passes false, because a
 * victim that is dirty again must be written, not lost.
 *
 * The latch is left alone: it is never reset while the pool lives,
 * because another thread may be using it (bp_latch.h). The page bytes
 * are not touched; a later load overwrites them. The frame keeps its
 * place in the LRU list; once unpinned, lru_claim_victim() takes it like
 * any clean frame.
 */
static int clear_frame_key(BufferPool *bp, int fi, bool drop_dirty)
{
    BPFrameKey *k = &bp->keys[fi];
    if (!bp_frame_has(k, BP_FRAME_VALID)) return 0;

    /* only a frame's sole pin holder changes its identity, and we hold a
     * pin, so these cannot change under us */
    int32_t  old_table = k->table_id;
    uint32_t old_page  = k->page_no;

    BPHashWalk w;
    bp_hash_walk_lock(&bp->page_hash, bp->hash_locks, old_table, old_page, true, &w);
    uint64_t st = atomic_load_explicit(&k->state, memory_order_acquire);
    if ((st & BP_FRAME_PIN_MASK) != 1 || ((st & BP_FRAME_DIRTY) && !drop_dirty)) {
        bp_hash_walk_unlock(bp->hash_locks, &w);
        return -1;
    }
    mydb_hash_table_remove(&bp->page_hash, old_table, old_page);
    atomic_fetch_and_explicit(&k->state,
                              ~(BP_FRAME_VALID | BP_FRAME_BYTES_VALID | BP_FRAME_DIRTY),
                              memory_order_release);
    k->page_no  = 0;
    k->table_id = 0;
    atomic_store_explicit(&k->oldest_modification, 0, memory_order_relaxed);
    bp_hash_walk_unlock(bp->hash_locks, &w);
    return 0;
}

/*
 * Step B: give the emptied victim fi to page (table_id, page_no). The new
 * page's bucket locks are taken in X, so of two threads missing on the
 * same page only one gets in at a time. If the page is already in the
 * hash, the other thread got there first: its frame is pinned for us and
 * returned, and our victim is left as it is (empty, clean, still pinned
 * by us). Otherwise the victim's latch is taken in X with try_lock: never
 * wait for a latch while holding bucket locks, and it always succeeds,
 * because our pin is the only one and nobody can find the frame. Then the
 * key is set to the new page, VALID and IO_PROGRESS set (BYTES_VALID
 * stays 0 until the read is done), and the page added to the hash. From
 * here on other threads find the page, pin it and wait on its latch
 * until the read is over. Returns -1 when fi now holds the page (latched
 * X), or the other thread's frame (pinned, not latched).
 */
static int set_frame_key(BufferPool *bp, int fi, int table_id, uint32_t page_no)
{
    BPFrameKey *k = &bp->keys[fi];
    BPHashWalk w;
    bp_hash_walk_lock(&bp->page_hash, bp->hash_locks, table_id, page_no, true, &w);

    int other = mydb_hash_table_find_frame(&bp->page_hash, table_id, page_no);
    if (other >= 0) {
        atomic_fetch_add_explicit(&bp->keys[other].state, BP_FRAME_PIN_ONE, memory_order_acquire);
        bp_hash_walk_unlock(bp->hash_locks, &w);
        return other;
    }

    bool got = bp_latch_try_lock(&k->latch, BP_LATCH_X);
    assert(got);   /* our pin is the only one */
    (void)got;
    k->table_id = table_id;
    k->page_no  = page_no;
    atomic_fetch_or_explicit(&k->state, BP_FRAME_VALID | BP_FRAME_IO_PROGRESS,
                             memory_order_release);
    mydb_hash_table_add_frame(&bp->page_hash, table_id, page_no, fi);
    bp_hash_walk_unlock(bp->hash_locks, &w);
    return -1;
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
     * lru_claim_victim() takes frames from the tail of this list, so new
     * pages land in frame 0, 1, 2, ... in order. This mattered when
     * the page lookup walked from frame 0: a lookup then only walked the
     * frames in use instead of every empty frame first (T-014). The lookup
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

    /*
     * Cache miss (section 15). The page goes into the hash before it is
     * read, marked as being read (VALID, IO_PROGRESS, no BYTES_VALID), so
     * a second thread missing on it finds it and waits on its latch
     * instead of loading it twice. The table's file is looked up before
     * a victim is chosen, so a missing file evicts nothing.
     */
    if (!file_of(bp, table_id)) return NULL;

    /* steps 2, 2b and A: a victim, written out if dirty, its old page
     * taken out of the hash; a victim a hit took meanwhile is given up */
    int victim;
    for (;;) {
        victim = lru_claim_victim(bp);
        if (victim < 0) return NULL;   /* every frame is in use */
        BPFrameKey *v = &bp->keys[victim];
        FrameFlush flush = try_flush_frame(bp, victim);
        if (flush == FLUSH_FAILED) {
            unpin_frame(v);            /* the disk is in trouble: give up */
            return NULL;
        }
        if (flush == FLUSH_CLEAN && clear_frame_key(bp, victim, false) == 0) break;
        unpin_frame(v);                /* in use again: pick another */
    }
    BPFrameKey *k = &bp->keys[victim];

    /* step B: the page into the hash, the victim latched X; or another
     * thread got there first, and its frame is used as a hit */
    int other = set_frame_key(bp, victim, table_id, page_no);
    if (other >= 0) {
        unpin_frame(k);   /* our victim stays empty and clean: a good next victim */
        /* see the hit path above: a new page cannot already be there */
        if (kind == BP_FETCH_NEW) { unpin_frame(&bp->keys[other]); return NULL; }
        lru_touch(bp, other);
        if (latch_frame(bp, other, mode) != 0) return NULL;
        *frame_id = other;
        return bp->pages[other];
    }

    /* steps 5 and 6: read (or zero) with only our pin and the X latch.
     * A failed read keeps the page in the hash with BYTES_VALID 0, as
     * PostgreSQL does: the next thread that wants it reads it again
     * (latch_frame), and a frame like that with no pin is a fine victim.
     * So a hit never gets the failed bytes, and a flush never writes them
     * (the frame is not dirty) (T-037). */
    if (load_frame_page(bp, victim, table_id, page_no, kind) != MYDB_OK) {
        atomic_fetch_and_explicit(&k->state, ~BP_FRAME_IO_PROGRESS, memory_order_release);
        bp_latch_unlock(&k->latch, BP_LATCH_X);
        unpin_frame(k);
        return NULL;
    }
    uint64_t done = BP_FRAME_BYTES_VALID;
    if (kind == BP_FETCH_NEW) done |= BP_FRAME_DIRTY;   /* written with a checksum later */
    atomic_fetch_or_explicit(&k->state, done, memory_order_release);
    atomic_fetch_and_explicit(&k->state, ~BP_FRAME_IO_PROGRESS, memory_order_release);

    /* step 7: X stays for a caller that wants X; for S, X is let go so
     * threads waiting for S get in at once */
    if (mode != BP_LATCH_X) {
        bp_latch_unlock(&k->latch, BP_LATCH_X);
        if (latch_frame(bp, victim, mode) != 0) return NULL;
    }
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

/*
 * Pinned, so no miss takes the frame as a victim while we write it.
 * Latched SX, waiting: the page cannot change while it is written (every
 * change needs X), readers in S go on, and a thread already writing the
 * page (a dirty victim, another flush) holds SX too, so we sleep until it
 * is done. Waiting is safe here because the caller holds no page latch
 * (buffer_pool.h). DIRTY is checked only once SX is held: the other
 * writer may have cleaned the page meanwhile, and while we hold SX
 * nobody can dirty it again.
 */
int bp_flush_page(BufferPool *bp, int table_id, uint32_t page_no)
{
    int frame_idx = find_and_pin(bp, table_id, page_no);
    if (frame_idx < 0) return MYDB_OK; /* not in cache — nothing to flush */

    BPFrameKey *k = &bp->keys[frame_idx];
    bp_latch_lock(&k->latch, BP_LATCH_SX);

    int rc = MYDB_OK;
    if (bp_frame_has(k, BP_FRAME_DIRTY)) {
        atomic_fetch_or_explicit(&k->state, BP_FRAME_IO_PROGRESS, memory_order_acquire);
        rc = write_frame_page(bp, frame_idx);
        if (rc == MYDB_OK) bp_mark_clean(k);   /* on failure DIRTY stays */
        atomic_fetch_and_explicit(&k->state, ~BP_FRAME_IO_PROGRESS, memory_order_release);
    }

    bp_latch_unlock(&k->latch, BP_LATCH_SX);
    unpin_frame(k);
    return rc;
}

/*
 * The page numbers of table_id's dirty pages, into pages[] (room for
 * BUFFER_POOL_SIZE); returns how many. Every bucket lock is held in S
 * while the keys are read: a frame's page identity only changes under
 * the X lock of the bucket holding that page (clear_frame_key,
 * set_frame_key), so the identities read here are whole and current. A
 * frame between two pages has VALID clear and is skipped. Nothing is
 * pinned: by the time the caller flushes a page it may have been
 * written by a victim or left the pool, and bp_flush_page handles both.
 */
static int dirty_pages_of_table(BufferPool *bp, int table_id, uint32_t *pages)
{
    int n = 0;
    bp_hash_lock_all_s(&bp->page_hash, bp->hash_locks);
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        BPFrameKey *k = &bp->keys[i];
        if (!bp_frame_has(k, BP_FRAME_VALID | BP_FRAME_DIRTY)) continue;
        if (k->table_id != table_id) continue;
        pages[n++] = k->page_no;
    }
    bp_hash_unlock_all_s(&bp->page_hash, bp->hash_locks);
    return n;
}

/*
 * Two passes: read the dirty pages' numbers under the bucket locks, then
 * flush each with bp_flush_page (pin, SX, write). The flush cannot happen
 * in the first pass, because a latch is never waited for while bucket
 * locks are held. Not pinning in the first pass also means a big table
 * never has every frame pinned at once, which would make misses fail.
 * A page dirtied after the first pass is not written: the caller flushes
 * the changes it made before the call.
 */
int bp_flush_table(BufferPool *bp, int table_id)
{
    uint32_t *pages = malloc(BUFFER_POOL_SIZE * sizeof(*pages));
    if (!pages) return MYDB_ERR;
    int n = dirty_pages_of_table(bp, table_id, pages);

    /*
     * Try to flush every dirty page belonging to this table even if one
     * write fails. Returning early on the first failure would leave the
     * remaining dirty pages stuck in the buffer pool while the caller
     * (e.g., trx_commit) treats the table as half-flushed.
     */
    int rc = MYDB_OK;
    for (int i = 0; i < n; i++)
        if (bp_flush_page(bp, table_id, pages[i]) != MYDB_OK)
            rc = MYDB_ERR;   /* DIRTY stays set so a later flush can retry this page */

    free(pages);
    return rc;
}

/*
 * Every dirty page in the pool: its table into tables[] and its page
 * number into pages[] (each with room for BUFFER_POOL_SIZE); returns how
 * many. Every bucket lock is held in S while the keys are
 * read. A frame's identity is written only by a thread that holds the
 * bucket of that page in X (clear_frame_key, set_frame_key), so no such
 * write runs during the scan and each (table_id, page_no) read is whole.
 * A frame between two pages has VALID clear and is skipped. Nothing is
 * pinned: bp_flush_page finds each page again through the hash.
 */
static int dirty_pages_all(BufferPool *bp, int32_t *tables, uint32_t *pages)
{
    int n = 0;
    bp_hash_lock_all_s(&bp->page_hash, bp->hash_locks);
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        BPFrameKey *k = &bp->keys[i];
        if (!bp_frame_has(k, BP_FRAME_VALID | BP_FRAME_DIRTY)) continue;
        tables[n] = k->table_id;
        pages[n]  = k->page_no;
        n++;
    }
    bp_hash_unlock_all_s(&bp->page_hash, bp->hash_locks);
    return n;
}

/*
 * Two passes, as in bp_flush_table: the dirty pages are listed under the
 * bucket locks, then each is flushed with bp_flush_page (pin, SX, write),
 * since no latch is waited for while bucket locks are held. Every page is
 * tried even if one write fails; those stay DIRTY for a later flush. A
 * page dirtied after the first pass is not written.
 */
int bp_flush_dirty_all(BufferPool *bp)
{
    int32_t  *tables = malloc(BUFFER_POOL_SIZE * sizeof(*tables));
    uint32_t *pages  = malloc(BUFFER_POOL_SIZE * sizeof(*pages));
    if (!tables || !pages) {
        free(tables);
        free(pages);
        return MYDB_ERR;
    }
    int n = dirty_pages_all(bp, tables, pages);

    int rc = MYDB_OK;
    for (int i = 0; i < n; i++)
        if (bp_flush_page(bp, tables[i], pages[i]) != MYDB_OK)
            rc = MYDB_ERR;

    free(tables);
    free(pages);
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

/*
 * The page numbers of every page of table_id in the pool, dirty or
 * clean, into pages[] (room for BUFFER_POOL_SIZE); returns how many. Read
 * with every bucket lock in S, as dirty_pages_all explains.
 */
static int get_pages_of_table(BufferPool *bp, int table_id, uint32_t *pages)
{
    int n = 0;
    bp_hash_lock_all_s(&bp->page_hash, bp->hash_locks);
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        BPFrameKey *k = &bp->keys[i];
        if (!bp_frame_has(k, BP_FRAME_VALID)) continue;
        if (k->table_id != table_id) continue;
        pages[n++] = k->page_no;
    }
    bp_hash_unlock_all_s(&bp->page_hash, bp->hash_locks);
    return n;
}

/*
 * Two passes, like the flushes: the table's pages are listed under the
 * bucket locks, then each is pinned through the hash and its key cleared
 * with clear_frame_key, dirty or not, under its bucket lock in X and only
 * if our pin is the only one. A page in use (another pin) is left as it
 * is and the others are still evicted; MYDB_ERR then. No latch is taken:
 * with our pin the only one, nobody holds the latch, and once the hash
 * entry is gone nobody can find the frame.
 */
int bp_evict_table(BufferPool *bp, int table_id)
{
    uint32_t *pages = malloc(BUFFER_POOL_SIZE * sizeof(*pages));
    if (!pages) return MYDB_ERR;
    int n = get_pages_of_table(bp, table_id, pages);

    int rc = MYDB_OK;
    for (int i = 0; i < n; i++) {
        int fi = find_and_pin(bp, table_id, pages[i]);
        if (fi < 0) continue;   /* left the pool meanwhile */

        /* Evict: just invalidate — caller must flush first.
         * Only the key and hash entry are cleared (there is no DM
         * pointer per frame any more); the page bytes stay until a later
         * load overwrites them. */
        if (clear_frame_key(bp, fi, true) != 0)
            rc = MYDB_ERR;      /* still in use */
        unpin_frame(&bp->keys[fi]);
    }

    free(pages);
    return rc;
}
