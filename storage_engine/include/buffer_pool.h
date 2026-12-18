#ifndef BUFFER_POOL_H
#define BUFFER_POOL_H

#include <assert.h>    /* static_assert, same spelling in C11 and C++ */
#include <stdalign.h>  /* alignas, same spelling in C11 and C++ */

#include "bp_latch_mode.h"   /* BPLatchMode, C++ safe */
#include "common.h"
#include "disk_manager.h"
#include "mydb_lru_list.h"
#include "mydb_hash_table.h"

/*
 * buffer_pool.h — LRU page cache
 *
 * Sits between the B+ Tree and disk. All page reads/writes from the
 * B+ Tree go through here. Pages are cached in frames.
 *
 * Usage pattern:
 *   int frame_idx;
 *   uint8_t *page = bp_fetch_page(bp, table_id, page_no, BP_LATCH_S,
 *                                 BP_FETCH_READ, &frame_idx);
 *   // ... read the page (BP_LATCH_X to modify it) ...
 *   bp_release_page(bp, frame_idx, BP_LATCH_S, dirty_flag);
 *
 * A page stays in a frame until evicted. It cannot be evicted while it
 * is pinned (pin count in the frame's state word, bp_frame.h). Fetch
 * pins the page and latches it; always release it after you are done
 * with a page, in the same mode. Release works on the frame number fetch
 * gave back, so it needs no hash lookup: a pinned frame cannot change
 * page, so the frame number stays right until the release.
 *
 * NOTE: page_no == 0 is reserved for the FileHeader and must NOT be
 * fetched through the buffer pool. Use disk_read_header() directly.
 *
 * Files: the pool keeps no DiskManager of its own. Whenever it reads,
 * allocates or writes a page it looks up the file by the page's table_id
 * in the owner's `files` table ((table_id, 0) -> DiskManager*, given to
 * bp_init; the storage engine's open-table cache owns it). So a frame
 * never holds a pointer that can go stale when a table is closed.
 */

/*
 * One cache frame is split over two arrays: frame i is keys[i] and
 * pages[i] (a third, dm[i], is gone: see "Files" above).
 * The page lookup and lru_claim_victim() read only the
 * keys, so a lookup walks a small packed array instead of jumping 16 KB
 * from one frame to the next (T-015). The page lookup (find_and_pin) now
 * asks the page hash (bp->page_hash) instead of walking the keys (T-017).
 */

/*
 * The fields a lookup reads: the frame's state word (pin count + flags),
 * which page it holds, its oldest unflushed LSN and its page latch, in one
 * 64-byte cache line. Defined in bp_frame.h, which only C files include:
 * the key uses _Atomic, which C++ does not accept, and the execution
 * engine (C++) reaches this header through storage.h. Here it is only a
 * name, and BufferPool holds a pointer to the keys, so C++ can still
 * size BufferPool.
 */
typedef struct BPFrameKey BPFrameKey;

/* One lock per 16 slots of the page hash (bp_hash_lock.h), defined there
 * for C only, for the same reason as BPFrameKey. */
typedef struct BPHashLock BPHashLock;

/* The spin lock around the LRU list (bp_lru_lock.h), defined there for
 * C only, for the same reason as BPFrameKey. */
typedef struct BPLruLock BPLruLock;

/* What bp_fetch_page does on a miss: read the page from disk, or make
 * a new page (from bp_alloc_page) in the frame without reading it. A new
 * page's bytes on disk are only zeros, which a read would refuse as a
 * broken page (review finding 13), and the read would be wasted anyway. */
typedef enum {
    BP_FETCH_READ,   /* an existing page: read it from disk on a miss    */
    BP_FETCH_NEW     /* a page bp_alloc_page just made: zero the frame,   */
                     /* no read, dirty; mode must be BP_LATCH_X           */
} BPFetchKind;

/* OS page size the frame bytes are aligned to (see pages[] below). */
#define BP_PAGE_ALIGN 4096

/*
 * Page hash size: 2^BP_HASH_BITS slots, twice the buffer pool or more.
 * The pool holds at most BUFFER_POOL_SIZE pages, so at least half the
 * slots are always empty, even with a full pool (see mydb_hash_table.h).
 * Four times the pool (25% full): 16384 slots x 16 B = 256 KB, with 1024
 * bucket locks (bp_hash_lock.h). Against twice the pool (8192 slots, 512
 * locks) it gave +12.8% median throughput on uniform keys (layout study C2,
 * Studies/BufferPool/reports/hash_layout_C0_vs_C1_vs_C2_vs_C3.pdf).
 */
#define BP_HASH_BITS 14
static_assert((1 << BP_HASH_BITS) >= 2 * BUFFER_POOL_SIZE,
              "page hash must have at least twice as many slots as frames");

/* The buffer pool — BUFFER_POOL_SIZE frames, LRU eviction */
typedef struct {
    /* BUFFER_POOL_SIZE keys, one 64-byte line each (bp_frame.h).
     * Allocated 64-byte aligned by bp_init, freed by bp_destroy. */
    BPFrameKey  *keys;
    /* raw page bytes; bp_init does not zero them, a load overwrites them.
     * Aligned to the OS page (4 KB), so each 16 KB frame covers exactly 4
     * OS pages, not 5. This makes BufferPool, StorageEngine and
     * PartitionCtx 4 KB-aligned too: malloc/calloc do not give that, so
     * allocate them with aligned_alloc(alignof(T), sizeof(T)). */
    alignas(BP_PAGE_ALIGN) uint8_t pages[BUFFER_POOL_SIZE][PAGE_SIZE];
    /* The owner's (table_id, 0) -> DiskManager* table: how a frame finds
     * its file on read, allocate and write. It replaces the per-frame
     * DiskManager pointers (dm[]) the pool used to keep. Not owned. */
    const MydbHashTable *files;
    /*
     * LRU list of frame numbers, a doubly linked list (T-017).
     * lru.head = most-recently-used frame (MRU)
     * lru.tail = least-recently-used frame (LRU)
     * Its arrays are allocated by bp_init, freed by bp_destroy.
     * See mydb_lru_list.h.
     */
    MydbLruList   lru;
    /* Held for every change of lru (a hit's move to the head, the victim
     * search). Allocated by bp_init, freed by bp_destroy. */
    BPLruLock    *lru_lock;
    /*
     * (table_id, page_no) -> frame, for every valid frame (T-017).
     * Holds exactly the frames with BP_FRAME_VALID set. Its slots are
     * allocated by bp_init, freed by bp_destroy. See mydb_hash_table.h.
     */
    MydbHashTable page_hash;
    /*
     * The page hash's bucket locks, one per 16 slots: 1024 for 16384 slots.
     * Every find, add and remove of page_hash runs under them
     * (bp_hash_walk_lock). Allocated by bp_init, freed by bp_destroy.
     */
    BPHashLock   *hash_locks;
} BufferPool;

/* ------------------------------------------------------------------ */
/*  Functions                                                           */
/* ------------------------------------------------------------------ */

/* Allocate the frame keys (all clear, each latch set up), allocate and
 * fill the LRU list and its lock, allocate the page hash and its bucket locks, and keep `files` (the
 * owner's table_id -> DiskManager* table, see "Files" above; it must
 * outlive the pool). The page bytes are not
 * zeroed: a frame is only read after a load fills it. Returns MYDB_ERR
 * if files is NULL or an allocation fails (nothing is left allocated
 * then). Call bp_destroy before calling it again on the same pool, or
 * the old keys, list, hash and locks leak. */
int bp_init(BufferPool *bp, const MydbHashTable *files);

/* Free the frame keys, the LRU list and its lock, the page hash and its bucket locks.
 * Does not flush: the caller flushes first if dirty pages should be
 * kept. Safe to call twice. */
void bp_destroy(BufferPool *bp);

/*
 * Fetch a page, pinned and latched in `mode` (S to read, X to change).
 * Sets *frame_id to its frame, for bp_release_page. `kind` is
 * BP_FETCH_READ for an existing page, BP_FETCH_NEW for a page
 * bp_alloc_page just made (see BPFetchKind). This is the only way a page
 * gets into a frame.
 *
 * On hit (BP_LATCH_IMPLEMENTATION.pdf, section 14): finds the frame with
 * the page's bucket locks held in S and pins it before letting them go,
 * so the frame cannot be given to another page in between; moves it to
 * MRU under lru_lock; then latches it. On miss (section 15): claims the
 * LRU unpinned frame (writing it out first if dirty), puts the page in
 * the hash before reading it, then reads it under the frame's X latch and
 * verifies its checksum, so two threads missing on the same page load it
 * once. A failed read keeps the page in the hash, not yet readable; the
 * next fetch of it reads it again. A dirty victim is written under a
 * try-S latch with IO_PROGRESS set, after the WAL rule (section 16); if
 * that write fails, the fetch fails and the victim stays dirty.
 *
 * Returns NULL if page_no==0 (use disk_read_header directly), if the
 * table has no file in `files`, if all frames are pinned and no victim
 * can be found, or if the read or the checksum fails (a page of zeros
 * fails it too). Nothing is held then.
 *
 * Never fetch a page this thread already holds: a second latch on the
 * same page can wait for itself (bp_latch.h).
 */
uint8_t *bp_fetch_page(BufferPool *bp, int table_id, uint32_t page_no,
                       BPLatchMode mode, BPFetchKind kind, int *frame_id);

/*
 * Release a page from bp_fetch_page or bp_alloc_page: frame_id is the
 * frame they gave back, mode the mode it was latched in. If dirty=1 the
 * frame is marked dirty first and will be written to disk on eviction
 * (or explicit flush). Then unlatches, then unpins (unlatch always comes
 * before the last unpin). Returns MYDB_ERR if frame_id is out of range
 * or the frame has no pin.
 */
int bp_release_page(BufferPool *bp, int frame_id, BPLatchMode mode, int dirty);

/*
 * Flush a single dirty page to disk immediately.
 * Finds the file by the frame's table_id in `files` (it used to use a
 * DiskManager recorded for the frame, bp->dm[], at fetch/alloc time).
 * Pins the frame and latches it in SX for the write, waiting for a
 * thread that holds it in X or is writing it already, so the caller
 * must hold no page latch (it could wait for itself). Returns MYDB_OK
 * also when the page is not in the pool or not dirty; MYDB_ERR if the
 * write fails (the page stays DIRTY).
 */
int bp_flush_page(BufferPool *bp, int table_id, uint32_t page_no);

/* Flush all dirty pages belonging to table_id (file found in `files`).
 * Each page is written as bp_flush_page writes it, so the same rule
 * holds: the caller must hold no page latch. Pages dirtied while it
 * runs may be left dirty. MYDB_ERR if any write failed (those pages
 * stay DIRTY), or if the page list could not be allocated. */
int bp_flush_table(BufferPool *bp, int table_id);

/* Flush every dirty page in the pool regardless of table_id.
 * Used on schema switch: makes old schema's pages durable without
 * closing any DiskManager or tearing down the storage runtime.
 * Each page is written as bp_flush_page writes it, so the caller must
 * hold no page latch. Pages dirtied while it runs may be left dirty.
 * MYDB_ERR if any write failed (those pages stay DIRTY), or if the page
 * list could not be allocated. */
int bp_flush_dirty_all(BufferPool *bp);

/*
 * Allocate a new page on disk: extend the table's file by one page and
 * set *page_no to its number. Only file space; the page is not put in a
 * frame. The caller then gets it with
 *   bp_fetch_page(bp, table_id, *page_no, BP_LATCH_X, BP_FETCH_NEW, &frame_idx)
 * (zeroed, dirty, latched X, not read) and runs page_init on it.
 * The table's file is found in `files`. Returns MYDB_ERR if it is not
 * there or the file cannot be extended; *page_no is INVALID_PAGE then.
 */
int bp_alloc_page(BufferPool *bp, int table_id, uint32_t *page_no);

/*
 * Evict all pages for table_id from the pool (used during DROP TABLE
 * and after rollback). All pages for the table must be unpinned before
 * calling this. Does NOT flush — caller must call bp_flush_table first
 * if dirty pages should be persisted. A page that is pinned when its
 * turn comes (in use, or picked as a victim by a concurrent miss) is
 * left in the pool and MYDB_ERR returned; the table's other pages are
 * still evicted. MYDB_ERR also if the page list could not be allocated.
 *
 * IMPORTANT: frames no longer store a DiskManager pointer (bp->dm[] is
 * gone), but a dirty frame still needs its table's file in `files` to be
 * written. The caller must flush and evict the table BEFORE it removes
 * the table from `files`, otherwise its dirty frames cannot be written.
 */
int bp_evict_table(BufferPool *bp, int table_id);

#endif /* BUFFER_POOL_H */
