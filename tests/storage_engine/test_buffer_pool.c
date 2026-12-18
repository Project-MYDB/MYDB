#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <assert.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <pthread.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <time.h>

#include "buffer_pool.h"
#include "bp_frame.h"
#include "page.h"
#include "storage.h"

#define TEST_FILE "/tmp/mydb_test_bp.mydb"
#define TABLE_ID  1   /* ids start at 1; 0 marks an empty hash slot */

static int tests_run    = 0;
static int tests_passed = 0;

/* The pool finds a page's file by table_id in its owner's files table
 * ((table_id, 0) -> DiskManager*, the storage engine's open-table cache
 * in the engine). These tests own the pool, so they own that table too. */
static MydbHashTable files;

/* bp_init with a files table holding dm under table_id (dm NULL: empty) */
static void init_pool(BufferPool *bp, DiskManager *dm, int table_id)
{
    mydb_hash_table_init(&files, 6);
    if (dm) mydb_hash_table_add_ptr(&files, table_id, 0, dm);
    bp_init(bp, &files);
}

static void destroy_pool(BufferPool *bp)
{
    bp_destroy(bp);
    mydb_hash_table_destroy(&files);
}

/* A pool on the heap. Every test's `static BufferPool bp` is 64 MB of
 * static memory (the page bytes live in the struct); with enough tests
 * that passes 1.5 GB, more than valgrind will map, so newer tests use
 * this instead. pages[] needs 4 KB alignment (buffer_pool.h). */
static BufferPool *heap_pool(void)
{
    BufferPool *bp = aligned_alloc(alignof(BufferPool), sizeof(BufferPool));
    assert(bp != NULL);
    return bp;
}

/* Frames holding a page (VALID set); replaces the old bp->num_valid. */
static int count_valid(BufferPool *bp)
{
    int n = 0;
    for (int i = 0; i < BUFFER_POOL_SIZE; i++)
        if (bp_frame_has(&bp->keys[i], BP_FRAME_VALID)) n++;
    return n;
}

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

static void cleanup(void) { unlink(TEST_FILE); }

/*
 * Allocate a page on disk and write it as a real, empty page (page_init
 * + checksum). bp_fetch_page verifies every page it reads, so a page
 * left as the zeros disk_alloc_page writes would be refused (review
 * finding 13).
 */
static void alloc_valid_page(DiskManager *dm, uint32_t *pno)
{
    uint8_t buf[PAGE_SIZE];
    disk_alloc_page(dm, pno);
    page_init(buf, *pno, PAGE_TYPE_DATA);
    page_set_checksum(buf);
    disk_write_page(dm, *pno, buf);
}

/* ------------------------------------------------------------------ */

static void test_fetch_and_unpin(void)
{
    printf("\n[test_fetch_and_unpin]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);

    /* Allocate a page and write a known pattern to it.
     * The page must be a valid page (init + checksum) because bp_fetch_page
     * verifies the checksum on read. */
    uint32_t pno;
    alloc_valid_page(&dm, &pno); /* page 1 */
    uint8_t wbuf[PAGE_SIZE];
    page_init(wbuf, pno, PAGE_TYPE_DATA);
    /* Stamp a recognisable pattern into the user-record region */
    memset(wbuf + USER_RECORDS_OFFSET, 0xAB, 256);
    page_set_checksum(wbuf);
    disk_write_page(&dm, pno, wbuf);

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    /* Fetch the page — should load from disk */
    int frame_idx = -1;
    uint8_t *page = bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
    CHECK(page != NULL, "bp_fetch_page returns non-NULL");
    CHECK(memcmp(page, wbuf, PAGE_SIZE) == 0, "fetched data matches disk");
    CHECK(frame_idx >= 0 && page == bp.pages[frame_idx], "frame_id is the frame holding the page");

    /* Release without marking dirty */
    CHECK(bp_release_page(&bp, frame_idx, BP_LATCH_S, 0) == MYDB_OK, "release succeeds");

    disk_close(&dm);
    destroy_pool(&bp);
}

static void test_dirty_flush(void)
{
    printf("\n[test_dirty_flush]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    uint32_t pno;
    alloc_valid_page(&dm, &pno);

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    /* Fetch, init as a valid page, modify the body, unpin as dirty */
    int frame_idx;
    uint8_t *page = bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_X, BP_FETCH_READ, &frame_idx);
    page_init(page, pno, PAGE_TYPE_DATA);
    memset(page + USER_RECORDS_OFFSET, 0xCD, 256);
    bp_release_page(&bp, frame_idx, BP_LATCH_X, 1); /* dirty=1 */

    /* Flush to disk explicitly */
    CHECK(bp_flush_page(&bp, TABLE_ID, pno) == MYDB_OK, "bp_flush_page succeeds");

    /* Read back from disk directly to verify the flush worked */
    uint8_t rbuf[PAGE_SIZE];
    disk_read_page(&dm, pno, rbuf);
    CHECK(page_verify_checksum(rbuf) == MYDB_OK, "flushed page has valid checksum");
    CHECK(memcmp(rbuf + USER_RECORDS_OFFSET, page + USER_RECORDS_OFFSET, 256) == 0,
          "dirty data persisted to disk");

    disk_close(&dm);
    destroy_pool(&bp);
}

static void test_cache_hit(void)
{
    printf("\n[test_cache_hit]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    uint32_t pno;
    alloc_valid_page(&dm, &pno);

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    int f1, f2;
    uint8_t *p1 = bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_X, BP_FETCH_READ, &f1);
    memset(p1, 0x77, PAGE_SIZE);
    bp_release_page(&bp, f1, BP_LATCH_X, 0);

    /* Fetch the same page again — must return the same frame pointer */
    uint8_t *p2 = bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_S, BP_FETCH_READ, &f2);
    CHECK(p1 == p2 && f1 == f2, "second fetch returns same frame (cache hit)");
    bp_release_page(&bp, f2, BP_LATCH_S, 0);

    disk_close(&dm);
    destroy_pool(&bp);
}

static void test_lru_eviction(void)
{
    printf("\n[test_lru_eviction]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);

    /* Allocate BUFFER_POOL_SIZE + 1 pages */
    for (int i = 0; i < BUFFER_POOL_SIZE + 1; i++) {
        uint32_t pno;
        alloc_valid_page(&dm, &pno);
    }

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    /* Fill all 64 frames by fetching pages 1..64 and immediately unpinning */
    for (int i = 1; i <= BUFFER_POOL_SIZE; i++) {
        int frame_idx;
        uint8_t *p = bp_fetch_page(&bp, TABLE_ID, (uint32_t)i, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
        CHECK(p != NULL, "fetch succeeds while frames available");
        bp_release_page(&bp, frame_idx, BP_LATCH_S, 0);
    }

    /* Fetching one more page (65) should evict the LRU frame (page 1) */
    int f65;
    uint8_t *p65 = bp_fetch_page(&bp, TABLE_ID, BUFFER_POOL_SIZE + 1, BP_LATCH_S, BP_FETCH_READ, &f65);
    CHECK(p65 != NULL, "fetch page 65 succeeds via LRU eviction");
    bp_release_page(&bp, f65, BP_LATCH_S, 0);

    disk_close(&dm);
    destroy_pool(&bp);
}

/* A fresh pool fills from frame 0 upward: page 1 -> frame 0, page 2 ->
 * frame 1, page 3 -> frame 2 (T-014). */
static void test_fill_from_frame0(void)
{
    printf("\n[test_fill_from_frame0]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    for (int i = 0; i < 3; i++) {
        uint32_t pno;
        alloc_valid_page(&dm, &pno); /* pages 1, 2, 3 */
    }

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    /* Fetch pages 1..3; each one must land in the next frame from 0 */
    for (int i = 0; i < 3; i++) {
        uint32_t pno = (uint32_t)(i + 1);
        int frame_idx;
        uint8_t *p = bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
        CHECK(p == bp.pages[i] && frame_idx == i, "page lands in the next frame from frame 0");
        bp_release_page(&bp, frame_idx, BP_LATCH_S, 0);
    }

    disk_close(&dm);
    destroy_pool(&bp);
}

/* The LRU order: a hit moves a page to MRU, and the next miss evicts the
 * least recently used page, skipping pinned ones (T-017). */
static void test_lru_order(void)
{
    printf("\n[test_lru_order]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    for (int i = 0; i < BUFFER_POOL_SIZE + 2; i++) {
        uint32_t pno;
        alloc_valid_page(&dm, &pno);   /* pages 1 .. N+2 */
    }

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    /* Fill the pool: page i+1 lands in frame i; LRU tail is page 1 */
    int frame_idx, f2;
    for (int i = 1; i <= BUFFER_POOL_SIZE; i++) {
        bp_fetch_page(&bp, TABLE_ID, (uint32_t)i, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
        bp_release_page(&bp, frame_idx, BP_LATCH_S, 0);
    }

    /* Hit on page 1 moves it to MRU, so page 2 (frame 1) is now LRU */
    uint8_t *p1 = bp_fetch_page(&bp, TABLE_ID, 1, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
    CHECK(p1 == bp.pages[0], "hit on page 1 returns frame 0");
    bp_release_page(&bp, frame_idx, BP_LATCH_S, 0);

    /* Pin page 2, so the next miss must skip it and evict page 3 (frame 2) */
    bp_fetch_page(&bp, TABLE_ID, 2, BP_LATCH_S, BP_FETCH_READ, &f2);
    uint8_t *pn1 = bp_fetch_page(&bp, TABLE_ID, BUFFER_POOL_SIZE + 1, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
    CHECK(pn1 == bp.pages[2], "miss skips pinned page 2 and evicts page 3");
    bp_release_page(&bp, frame_idx, BP_LATCH_S, 0);
    bp_release_page(&bp, f2, BP_LATCH_S, 0);

    /* Page 1 was touched, so it survived; page 3 was evicted */
    CHECK(bp_fetch_page(&bp, TABLE_ID, 1, BP_LATCH_S, BP_FETCH_READ, &frame_idx) == bp.pages[0],
          "recently used page 1 is still cached");
    bp_release_page(&bp, frame_idx, BP_LATCH_S, 0);

    /* Page 2 was touched by the pinned fetch, so the LRU page is now page 4
     * (frame 3) */
    uint8_t *pn2 = bp_fetch_page(&bp, TABLE_ID, BUFFER_POOL_SIZE + 2, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
    CHECK(pn2 == bp.pages[3], "next miss evicts page 4, the new LRU");
    bp_release_page(&bp, frame_idx, BP_LATCH_S, 0);

    /* Walk the list both ways: every frame once, links agree */
    int n = 0, ok = 1, prev = -1;
    for (int f = bp.lru.head; f != MYDB_LRU_LIST_NONE && n <= BUFFER_POOL_SIZE; f = bp.lru.next[f]) {
        if (bp.lru.prev[f] != prev) ok = 0;
        prev = f;
        n++;
    }
    CHECK(ok && n == BUFFER_POOL_SIZE && prev == bp.lru.tail,
          "LRU list holds every frame once, prev/next links agree");

    disk_close(&dm);
    destroy_pool(&bp);
}

/* A miss whose load fails (bad checksum) must never leave the victim
 * frame keyed as the evicted page with the new bytes in it (T-037).
 * Before that fix, the next fetch of page 1 was a "hit" that returned the
 * corrupt page's bytes. Since the miss path puts the page in the hash
 * before reading it (step 5, section 15), the frame keeps the corrupt
 * page instead, marked as not readable (BYTES_VALID 0), as PostgreSQL
 * does; the next fetch of it reads it again. */
static void test_failed_load_keeps_mapping(void)
{
    printf("\n[test_failed_load_keeps_mapping]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    for (int i = 0; i < BUFFER_POOL_SIZE + 1; i++) {
        uint32_t pno;
        alloc_valid_page(&dm, &pno);   /* pages 1 .. N+1 */
    }

    uint8_t buf[PAGE_SIZE];
    /* page 1: a real page, so its header says page_no 1 */
    page_init(buf, 1, PAGE_TYPE_DATA);
    page_set_checksum(buf);
    disk_write_page(&dm, 1, buf);
    /* page N+1: a real header but a broken checksum */
    uint32_t bad = BUFFER_POOL_SIZE + 1;
    page_init(buf, bad, PAGE_TYPE_DATA);
    page_set_checksum(buf);
    buf[USER_RECORDS_OFFSET] ^= 0xFF;
    disk_write_page(&dm, bad, buf);

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    /* Fill the pool: page 1 in frame 0 is the LRU victim */
    int frame_idx;
    for (int i = 1; i <= BUFFER_POOL_SIZE; i++) {
        bp_fetch_page(&bp, TABLE_ID, (uint32_t)i, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
        bp_release_page(&bp, frame_idx, BP_LATCH_S, 0);
    }

    CHECK(bp_fetch_page(&bp, TABLE_ID, bad, BP_LATCH_S, BP_FETCH_READ, &frame_idx) == NULL,
          "fetch of the corrupt page fails");
    BPFrameKey *k0 = &bp.keys[0];
    CHECK(bp_frame_has(k0, BP_FRAME_VALID) && !bp_frame_has(k0, BP_FRAME_BYTES_VALID) &&
          !bp_frame_has(k0, BP_FRAME_IO_PROGRESS) && k0->page_no == bad &&
          bp_frame_get_pin_count(k0) == 0 && atomic_load(&k0->latch.writer) == 0,
          "the victim frame keeps the corrupt page, not readable, no pin, latch free");
    CHECK(mydb_hash_table_find_frame(&bp.page_hash, TABLE_ID, 1) == MYDB_HASH_TABLE_NONE,
          "page 1, the old victim page, is gone from the hash");

    uint8_t *p1 = bp_fetch_page(&bp, TABLE_ID, 1, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
    PageHeader ph;
    if (p1) page_read_header(p1, &ph);
    CHECK(p1 != NULL && ph.page_no == 1,
          "page 1 is read again from disk, not served from the stale frame");
    if (p1) bp_release_page(&bp, frame_idx, BP_LATCH_S, 0);

    /* a hit on the not-readable page reads it again; still broken: fails */
    CHECK(bp_fetch_page(&bp, TABLE_ID, bad, BP_LATCH_S, BP_FETCH_READ, &frame_idx) == NULL &&
          bp_frame_get_pin_count(k0) == 0 && !bp_frame_has(k0, BP_FRAME_BYTES_VALID),
          "fetching it again fails again, nothing left pinned");

    /* repaired on disk: the next fetch rereads it into the same frame */
    page_init(buf, bad, PAGE_TYPE_DATA);
    page_set_checksum(buf);
    disk_write_page(&dm, bad, buf);
    uint8_t *pb = bp_fetch_page(&bp, TABLE_ID, bad, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
    if (pb) page_read_header(pb, &ph);
    CHECK(pb != NULL && frame_idx == 0 && ph.page_no == bad && bp_frame_has(k0, BP_FRAME_BYTES_VALID),
          "once repaired, a fetch reads it again in the same frame");
    CHECK(atomic_load(&k0->latch.readers) == 1 && atomic_load(&k0->latch.writer) == 0,
          "and returns it in S, as asked");
    if (pb) bp_release_page(&bp, frame_idx, BP_LATCH_S, 0);

    disk_close(&dm);
    destroy_pool(&bp);
}

/* bp_evict_table drops the table's pages from the hash too: a later
 * fetch is a miss that reads the page again (T-017). */
static void test_evict_table_clears_hash(void)
{
    printf("\n[test_evict_table_clears_hash]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    uint32_t pno;
    alloc_valid_page(&dm, &pno);   /* page 1 */

    static BufferPool bp;
    init_pool(&bp, &dm, 7);

    int frame_idx;
    bp_fetch_page(&bp, 7, 1, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
    bp_release_page(&bp, frame_idx, BP_LATCH_S, 0);
    CHECK(bp_evict_table(&bp, 7) == MYDB_OK && count_valid(&bp) == 0,
          "evict table empties its frame");
    CHECK(mydb_hash_table_find_frame(&bp.page_hash, 7, 1) == MYDB_HASH_TABLE_NONE,
          "the evicted page is no longer found");

    disk_close(&dm);
    destroy_pool(&bp);
}

/* storage_init on garbage memory (malloc) must still initialise the
 * engine and its pool, even when the garbage makes `initialized` non-zero
 * (T-019). */
static void test_storage_init_on_garbage(void)
{
    printf("\n[test_storage_init_on_garbage]\n");

    StorageEngine *se = (StorageEngine *)aligned_alloc(alignof(StorageEngine), sizeof(StorageEngine));
    assert(se != NULL);
    memset(se, 0x55, sizeof(*se));   /* what MALLOC_PERTURB_=170 leaves */

    CHECK(storage_init(se) == MYDB_OK, "storage_init succeeds on garbage memory");
    CHECK(se->initialized == 1 && se->open.num_open == 0 &&
          se->open.num_files == 0, "engine fields are set");

    int keys_clear = 1;
    for (int i = 0; i < BUFFER_POOL_SIZE; i++)
        if (atomic_load(&se->bp.keys[i].state) != 0) keys_clear = 0;
    CHECK(keys_clear, "buffer pool keys are cleared");
    CHECK(se->bp.lru.head == BUFFER_POOL_SIZE - 1 && se->bp.lru.tail == 0,
          "LRU list is set up");
    CHECK((uintptr_t)se->bp.pages[0] % BP_PAGE_ALIGN == 0 &&
          (uintptr_t)se->bp.pages[1] % BP_PAGE_ALIGN == 0,
          "page bytes start on a 4 KB OS page boundary");

    storage_shutdown(se);
    free(se);
}

/* bp_init clears the keys but leaves the page bytes alone (T-015). The
 * keys are allocated by bp_init now, so there are none to dirty before
 * it: check every key comes out clear, with its latch free. */
static void test_init_keeps_page_bytes(void)
{
    printf("\n[test_init_keeps_page_bytes]\n");

    static BufferPool bp;
    memset(bp.pages[0], 0xAA, PAGE_SIZE);
    memset(bp.pages[BUFFER_POOL_SIZE - 1], 0xAA, PAGE_SIZE);

    init_pool(&bp, NULL, 0);

    int clear = 1;
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        BPFrameKey *k = &bp.keys[i];
        if (atomic_load(&k->state) != 0 || k->page_no != 0 || k->table_id != 0 ||
            atomic_load(&k->oldest_modification) != 0 ||
            atomic_load(&k->latch.writer) != 0 || atomic_load(&k->latch.readers) != 0)
            clear = 0;
    }
    CHECK(clear, "bp_init clears the frame keys and sets up each latch");
    CHECK((uintptr_t)bp.keys % 64 == 0, "keys start on a 64-byte cache line");
    CHECK(bp.pages[0][0] == 0xAA && bp.pages[0][PAGE_SIZE - 1] == 0xAA &&
          bp.pages[BUFFER_POOL_SIZE - 1][0] == 0xAA,
          "bp_init leaves the page bytes untouched");
    destroy_pool(&bp);
}

static void test_page0_rejected(void)
{
    printf("\n[test_page0_rejected]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    /* page 0 must never go through the buffer pool */
    int frame_idx;
    CHECK(bp_fetch_page(&bp, TABLE_ID, 0, BP_LATCH_S, BP_FETCH_READ, &frame_idx) == NULL,
          "bp_fetch_page(page 0) returns NULL");

    disk_close(&dm);
    destroy_pool(&bp);
}

static void test_alloc_page(void)
{
    printf("\n[test_alloc_page]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    uint32_t new_pno;
    int frame_idx;
    uint8_t *p = NULL;
    if (bp_alloc_page(&bp, TABLE_ID, &new_pno) == MYDB_OK)
        p = bp_fetch_page(&bp, TABLE_ID, new_pno, BP_LATCH_X,
                           BP_FETCH_NEW, &frame_idx);
    CHECK(p != NULL,    "alloc, then a new-page fetch, gives the page");
    CHECK(new_pno == 1, "first allocated page is page 1");

    /* Init the page, write something into the body, and flush */
    page_init(p, new_pno, PAGE_TYPE_DATA);
    memset(p + USER_RECORDS_OFFSET, 0xEE, 256);
    bp_release_page(&bp, frame_idx, BP_LATCH_X, 1);
    bp_flush_page(&bp, TABLE_ID, new_pno);

    /* Verify on disk: checksum is valid and the body bytes survived */
    uint8_t rbuf[PAGE_SIZE];
    disk_read_page(&dm, new_pno, rbuf);
    CHECK(page_verify_checksum(rbuf) == MYDB_OK, "flushed page has valid checksum");
    uint8_t expected[256];
    memset(expected, 0xEE, 256);
    CHECK(memcmp(rbuf + USER_RECORDS_OFFSET, expected, 256) == 0,
          "alloc_page data flushed correctly");

    disk_close(&dm);
    destroy_pool(&bp);
}

/* Two tables, two files, twice as many pages as frames: every dirty
 * page the pool writes (by eviction, then by the final flush) must land
 * in its own table's file. The pool finds each file by the frame's
 * table_id in `files`; there is no DiskManager pointer per frame. */
static void test_two_tables_write_to_own_files(void)
{
    printf("\n[test_two_tables_write_to_own_files]\n");
    const char *path_a = "/tmp/mydb_test_bp_a.mydb";
    const char *path_b = "/tmp/mydb_test_bp_b.mydb";
    unlink(path_a); unlink(path_b);

    DiskManager dm_a, dm_b;
    disk_create(&dm_a, path_a);
    disk_create(&dm_b, path_b);
    const uint32_t N = BUFFER_POOL_SIZE;   /* pages per table: 2N > the pool */
    uint32_t pno;
    for (uint32_t i = 0; i < N; i++) { alloc_valid_page(&dm_a, &pno); alloc_valid_page(&dm_b, &pno); }

    static BufferPool bp;
    mydb_hash_table_init(&files, 6);
    mydb_hash_table_add_ptr(&files, 1, 0, &dm_a);
    mydb_hash_table_add_ptr(&files, 2, 0, &dm_b);
    bp_init(&bp, &files);

    /* Mark each page with (table, page) at offset 100, alternating tables. */
    int fetch_failures = 0;
    for (uint32_t p = 1; p <= N; p++) {
        for (int t = 1; t <= 2; t++) {
            int frame_idx;
            uint8_t *page = bp_fetch_page(&bp, t, p, BP_LATCH_X, BP_FETCH_READ, &frame_idx);
            if (!page) { fetch_failures++; continue; }
            uint32_t mark[2] = { (uint32_t)t, p };
            memcpy(page + 100, mark, sizeof(mark));
            bp_release_page(&bp, frame_idx, BP_LATCH_X, 1);
        }
    }
    CHECK(fetch_failures == 0, "every page of both tables fetched");
    CHECK(bp_flush_dirty_all(&bp) == MYDB_OK, "flush of what is left succeeds");

    int wrong = 0;
    uint8_t buf[PAGE_SIZE];
    for (uint32_t p = 1; p <= N; p++) {
        for (int t = 1; t <= 2; t++) {
            uint32_t mark[2] = { 0, 0 };
            if (disk_read_page(t == 1 ? &dm_a : &dm_b, p, buf) == MYDB_OK)
                memcpy(mark, buf + 100, sizeof(mark));
            if (mark[0] != (uint32_t)t || mark[1] != p) wrong++;
        }
    }
    CHECK(wrong == 0, "every page is in its own table's file");

    int fi3;
    CHECK(bp_fetch_page(&bp, 3, 1, BP_LATCH_S, BP_FETCH_READ, &fi3) == NULL, "a table with no file: fetch returns NULL");

    destroy_pool(&bp);
    disk_close(&dm_a); disk_close(&dm_b);
    unlink(path_a); unlink(path_b);
}

/* ------------------------------------------------------------------ */

/*
 * Review finding 13: bp_fetch_page verifies every page. A page that
 * reads as all zeros (wiped on disk, or never written) is refused, not
 * taken as an empty page.
 */
static void test_zero_page_refused(void)
{
    printf("\n[test_zero_page_refused]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    uint32_t pno;
    int frame_idx;
    uint8_t *p = NULL;
    if (bp_alloc_page(&bp, TABLE_ID, &pno) == MYDB_OK)
        p = bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_X,
                           BP_FETCH_NEW, &frame_idx);
    page_init(p, pno, PAGE_TYPE_DATA);
    memset(p + USER_RECORDS_OFFSET, 0x5A, 256);
    bp_release_page(&bp, frame_idx, BP_LATCH_X, 1);
    CHECK(bp_flush_page(&bp, TABLE_ID, pno) == MYDB_OK, "page written");
    bp_evict_table(&bp, TABLE_ID);
    CHECK(bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_S, BP_FETCH_READ, &frame_idx) != NULL, "the written page reads back");
    bp_release_page(&bp, frame_idx, BP_LATCH_S, 0);
    bp_evict_table(&bp, TABLE_ID);

    /* wipe it on disk */
    uint8_t zeros[PAGE_SIZE];
    memset(zeros, 0, PAGE_SIZE);
    disk_write_page(&dm, pno, zeros);
    CHECK(bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_S, BP_FETCH_READ, &frame_idx) == NULL, "a page of zeros is refused");
    int zf = mydb_hash_table_find_frame(&bp.page_hash, TABLE_ID, pno);
    CHECK(zf >= 0 && !bp_frame_has(&bp.keys[zf], BP_FRAME_BYTES_VALID) &&
          bp_frame_get_pin_count(&bp.keys[zf]) == 0,
          "and no frame holds its bytes (mapped, not readable, no pin)");

    disk_close(&dm);
    destroy_pool(&bp);
}

/*
 * Review finding 13: a new page (bp_alloc_page, then bp_fetch_page with
 * BP_FETCH_NEW) is made in the pool, zeroed and dirty, without reading it
 * from disk. Being dirty, it is written (with a checksum) even if the
 * caller releases it clean.
 */
static void test_alloc_page_made_in_pool(void)
{
    printf("\n[test_alloc_page_made_in_pool]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    /* leave junk in every frame's bytes, so a zeroed frame is not luck */
    for (int i = 0; i < BUFFER_POOL_SIZE; i++)
        memset(bp.pages[i], 0xAA, PAGE_SIZE);

    uint32_t pno;
    int afi = -1;
    uint8_t *p = NULL;
    if (bp_alloc_page(&bp, TABLE_ID, &pno) == MYDB_OK)
        p = bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_X,
                           BP_FETCH_NEW, &afi);
    int zero = (p != NULL);
    for (int i = 0; zero && i < PAGE_SIZE; i++)
        if (p[i] != 0) zero = 0;
    CHECK(zero, "the new frame is all zeros");

    int frame_idx = mydb_hash_table_find_frame(&bp.page_hash, TABLE_ID, pno);
    CHECK(frame_idx >= 0 && bp_frame_has(&bp.keys[frame_idx], BP_FRAME_DIRTY) && bp_frame_get_pin_count(&bp.keys[frame_idx]) == 1,
          "it is keyed, pinned once, and dirty");
    CHECK(afi == frame_idx && !bp_latch_try_lock(&bp.keys[frame_idx].latch, BP_LATCH_S),
          "alloc gives back its frame, latched X (no S gets in)");

    page_init(p, pno, PAGE_TYPE_INDEX);
    bp_release_page(&bp, afi, BP_LATCH_X, 0);   /* released clean */
    CHECK(bp_flush_dirty_all(&bp) == MYDB_OK, "flush");

    uint8_t rbuf[PAGE_SIZE];
    disk_read_page(&dm, pno, rbuf);
    PageHeader h;
    page_read_header(rbuf, &h);
    CHECK(page_verify_checksum(rbuf) == MYDB_OK && h.page_no == pno &&
          h.page_type == PAGE_TYPE_INDEX, "it was written, with a valid checksum");

    disk_close(&dm);
    destroy_pool(&bp);
}

/* bp_alloc_page only extends the file; BP_FETCH_NEW is the way a new
 * page gets into a frame, only in X, and only for a page not cached. */
static void test_alloc_and_fetch_new(void)
{
    printf("\n[test_alloc_and_fetch_new]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    uint32_t pno = 0;
    uint32_t pages_before = dm.num_pages;
    CHECK(bp_alloc_page(&bp, TABLE_ID, &pno) == MYDB_OK && pno != INVALID_PAGE &&
          dm.num_pages == pages_before + 1, "alloc extends the file by one page");
    CHECK(count_valid(&bp) == 0, "and puts nothing in the pool");

    uint32_t none = 0;
    CHECK(bp_alloc_page(&bp, 99, &none) == MYDB_ERR && none == INVALID_PAGE,
          "alloc for a table with no file fails, page number INVALID_PAGE");

    int frame_idx = -1;
    CHECK(bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_S, BP_FETCH_NEW, &frame_idx) == NULL &&
          count_valid(&bp) == 0, "a new-page fetch in S is refused, nothing cached");

    uint8_t *p = bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_X, BP_FETCH_NEW, &frame_idx);
    CHECK(p != NULL && frame_idx >= 0 && bp_frame_has(&bp.keys[frame_idx], BP_FRAME_DIRTY) &&
          bp_frame_get_pin_count(&bp.keys[frame_idx]) == 1, "in X: made in a frame, dirty, pinned");
    page_init(p, pno, PAGE_TYPE_DATA);
    bp_release_page(&bp, frame_idx, BP_LATCH_X, 1);

    int fi2 = -1;
    CHECK(bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_X, BP_FETCH_NEW, &fi2) == NULL &&
          bp_frame_get_pin_count(&bp.keys[frame_idx]) == 0 &&
          atomic_load(&bp.keys[frame_idx].latch.writer) == 0,
          "a new-page fetch of a cached page is refused, its pin given back");

    disk_close(&dm);
    destroy_pool(&bp);
}

/* The state word through fetch, a second pin, unpin dirty, unpin and
 * flush: pins and flags move as the old pin_count / is_dirty / is_valid
 * did. */
static void test_state_word(void)
{
    printf("\n[test_state_word]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    uint32_t pno;
    alloc_valid_page(&dm, &pno);   /* page 1 */

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    CHECK(sizeof(BPFrameKey) == 64 && offsetof(BPFrameKey, latch) == 24,
          "the key is one 64-byte line with the latch at offset 24");

    int f1 = -1, f2 = -1;
    bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_S, BP_FETCH_READ, &f1);
    int frame_idx = mydb_hash_table_find_frame(&bp.page_hash, TABLE_ID, pno);
    BPFrameKey *k = (frame_idx >= 0) ? &bp.keys[frame_idx] : &bp.keys[0];
    CHECK(frame_idx >= 0 && f1 == frame_idx && atomic_load(&k->state) == (BP_FRAME_VALID | BP_FRAME_BYTES_VALID | 1),
          "a load: VALID and BYTES_VALID, one pin, not dirty");
    CHECK(k->table_id == TABLE_ID && k->page_no == pno, "the key names the page");
    CHECK(atomic_load(&k->latch.readers) == 1, "and one S latch holder");

    bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_S, BP_FETCH_READ, &f2);
    CHECK(bp_frame_get_pin_count(k) == 2 && f2 == frame_idx && atomic_load(&k->latch.readers) == 2,
          "a hit adds a pin and an S holder");
    bp_release_page(&bp, f2, BP_LATCH_S, 1);
    CHECK(bp_frame_get_pin_count(k) == 1 && bp_frame_has(k, BP_FRAME_DIRTY) &&
          atomic_load(&k->latch.readers) == 1, "release dirty: one pin and one S left, DIRTY");
    bp_release_page(&bp, f1, BP_LATCH_S, 0);
    CHECK(bp_frame_get_pin_count(k) == 0 && bp_frame_has(k, BP_FRAME_DIRTY) &&
          atomic_load(&k->latch.readers) == 0, "release clean keeps DIRTY, latch free");
    CHECK(bp_release_page(&bp, frame_idx, BP_LATCH_S, 0) == MYDB_ERR && bp_frame_get_pin_count(k) == 0 &&
          atomic_load(&k->latch.readers) == 0,
          "a release with no pin is refused, does not wrap the count or touch the latch");
    CHECK(bp_release_page(&bp, -1, BP_LATCH_S, 0) == MYDB_ERR &&
          bp_release_page(&bp, BUFFER_POOL_SIZE, BP_LATCH_S, 0) == MYDB_ERR,
          "a frame_id out of range is refused");

    CHECK(bp_flush_page(&bp, TABLE_ID, pno) == MYDB_OK &&
          atomic_load(&k->state) == (BP_FRAME_VALID | BP_FRAME_BYTES_VALID) &&
          atomic_load(&k->oldest_modification) == 0,
          "flush clears DIRTY and keeps the page");

    disk_close(&dm);
    destroy_pool(&bp);
}

/* Clearing a frame (evict) clears its state and identity but never its
 * latch: the latch lives as long as the pool, another thread may be
 * using it (bp_latch.h). The old code memset the whole key. */
static void test_clear_keeps_latch(void)
{
    printf("\n[test_clear_keeps_latch]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    uint32_t pno;
    alloc_valid_page(&dm, &pno);   /* page 1 */

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    int f1;
    bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_S, BP_FETCH_READ, &f1);
    bp_release_page(&bp, f1, BP_LATCH_S, 0);
    int frame_idx = mydb_hash_table_find_frame(&bp.page_hash, TABLE_ID, pno);
    BPFrameKey *k = (frame_idx >= 0) ? &bp.keys[frame_idx] : &bp.keys[0];

    bp_latch_lock(&k->latch, BP_LATCH_S);
    CHECK(bp_evict_table(&bp, TABLE_ID) == MYDB_OK, "evict the table");
    CHECK(atomic_load(&k->state) == 0 && k->table_id == 0 && k->page_no == 0,
          "the frame's state and identity are cleared");
    CHECK(atomic_load(&k->latch.readers) == 1, "its latch still shows the S holder");
    bp_latch_unlock(&k->latch, BP_LATCH_S);
    CHECK(atomic_load(&k->latch.readers) == 0 && atomic_load(&k->latch.writer) == 0,
          "and unlocks cleanly");

    disk_close(&dm);
    destroy_pool(&bp);
}

/* ------------------------------------------------------------------ */
/*  Step 4: the hit path with threads (BP_LATCH_IMPLEMENTATION.pdf,    */
/*  section 14). Only hits: the pages are loaded first, because the    */
/*  miss path is not safe with several threads until step 5.           */
/* ------------------------------------------------------------------ */

static void sleep_ms(long ms)
{
    nanosleep(&(struct timespec){ .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L }, NULL);
}

/* One fetch in another thread: page `pno` in `mode`, held until `go`. */
typedef struct {
    BufferPool      *bp;
    uint32_t         pno;
    BPLatchMode      mode;
    _Atomic int      got;      /* 1 once the fetch returned */
    _Atomic int      go;       /* set by the test: release now */
} OneFetch;

static void *one_fetch_main(void *arg)
{
    OneFetch *f = arg;
    int frame_idx;
    uint8_t *p = bp_fetch_page(f->bp, TABLE_ID, f->pno, f->mode, BP_FETCH_READ, &frame_idx);
    atomic_store(&f->got, p != NULL);
    while (!atomic_load(&f->go)) sleep_ms(1);
    if (p) bp_release_page(f->bp, frame_idx, f->mode, 0);
    return NULL;
}

/* Wait up to ~2 s for f->got; a thread that never gets in fails, not hangs. */
static int got_within(OneFetch *f, long ms)
{
    for (long t = 0; t < ms; t++) { if (atomic_load(&f->got)) return 1; sleep_ms(1); }
    return atomic_load(&f->got);
}

static void test_hit_latch_modes(void)
{
    printf("\n[test_hit_latch_modes]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    uint32_t pno;
    alloc_valid_page(&dm, &pno);   /* page 1 */

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    /* S and S: a second thread gets S while this one holds S */
    int frame_idx;
    CHECK(bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_S, BP_FETCH_READ, &frame_idx) != NULL, "this thread holds S");
    OneFetch a = { .bp = &bp, .pno = pno, .mode = BP_LATCH_S };
    pthread_t ta;
    pthread_create(&ta, NULL, one_fetch_main, &a);
    CHECK(got_within(&a, 2000), "another thread gets S at the same time");
    CHECK(bp_frame_get_pin_count(&bp.keys[frame_idx]) == 2, "two pins, one per holder");
    atomic_store(&a.go, 1);
    pthread_join(ta, NULL);

    /* S then X: X waits for the S holder and gets in after the release */
    OneFetch b = { .bp = &bp, .pno = pno, .mode = BP_LATCH_X };
    pthread_t tb;
    pthread_create(&tb, NULL, one_fetch_main, &b);
    sleep_ms(50);
    CHECK(!atomic_load(&b.got), "an X fetch waits while S is held");
    CHECK(bp_frame_get_pin_count(&bp.keys[frame_idx]) == 2,
          "the waiting X thread already holds its pin (pin, then latch)");
    bp_release_page(&bp, frame_idx, BP_LATCH_S, 0);
    CHECK(got_within(&b, 2000), "X gets in once S is released");
    atomic_store(&b.go, 1);
    pthread_join(tb, NULL);

    BPFrameKey *k = &bp.keys[frame_idx];
    CHECK(bp_frame_get_pin_count(k) == 0 && atomic_load(&k->latch.readers) == 0 &&
          atomic_load(&k->latch.writer) == 0, "all released: no pin, latch free");

    disk_close(&dm);
    destroy_pool(&bp);
}

#define HT_PAGES    64
#define HT_THREADS  8
#define HT_OPS      20000
#define HT_WORDS    256      /* the region a writer fills, in uint32_t */

typedef struct {
    BufferPool  *bp;
    unsigned     seed;
    _Atomic long *torn;
    _Atomic long *failed;
} HitWorker;

static void *hit_worker_main(void *arg)
{
    HitWorker *w = arg;
    unsigned r = w->seed;
    for (int i = 0; i < HT_OPS; i++) {
        r = r * 1103515245u + 12345u;
        uint32_t pno  = 1 + (r >> 8) % HT_PAGES;
        int      writ = ((r >> 20) % 5) == 0;          /* 1 in 5 changes the page */
        BPLatchMode mode = writ ? BP_LATCH_X : BP_LATCH_S;
        int frame_idx;
        uint8_t *p = bp_fetch_page(w->bp, TABLE_ID, pno, mode, BP_FETCH_READ, &frame_idx);
        if (!p) { atomic_fetch_add(w->failed, 1); continue; }
        uint32_t *region = (uint32_t *)(p + USER_RECORDS_OFFSET);
        if (writ) {
            for (int j = 0; j < HT_WORDS; j++) region[j] = r;   /* one value everywhere */
        } else {
            for (int j = 1; j < HT_WORDS; j++)
                if (region[j] != region[0]) { atomic_fetch_add(w->torn, 1); break; }
        }
        bp_release_page(w->bp, frame_idx, mode, writ);
    }
    return NULL;
}

/* Many threads hitting the same small set of pages, 1 in 5 under X. A
 * reader under S must never see a region half written. Run under TSan
 * too: the page bytes are plain memory, so a missing latch shows up as a
 * data race, and so does an LRU move without lru_lock. */
static void test_hit_threads(void)
{
    printf("\n[test_hit_threads]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    for (int i = 0; i < HT_PAGES; i++) {
        uint32_t pno;
        alloc_valid_page(&dm, &pno);   /* pages 1 .. HT_PAGES */
    }

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);
    for (uint32_t p = 1; p <= HT_PAGES; p++) {   /* load them all: only hits below */
        int frame_idx;
        bp_fetch_page(&bp, TABLE_ID, p, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
        bp_release_page(&bp, frame_idx, BP_LATCH_S, 0);
    }

    _Atomic long torn = 0, failed = 0;
    HitWorker wk[HT_THREADS];
    pthread_t t[HT_THREADS];
    for (int i = 0; i < HT_THREADS; i++) {
        wk[i] = (HitWorker){ .bp = &bp, .seed = (unsigned)i * 7919u + 1u, .torn = &torn, .failed = &failed };
        pthread_create(&t[i], NULL, hit_worker_main, &wk[i]);
    }
    for (int i = 0; i < HT_THREADS; i++) pthread_join(t[i], NULL);

    CHECK(atomic_load(&failed) == 0, "every fetch was a hit and succeeded");
    CHECK(atomic_load(&torn) == 0, "no reader saw a half-written page");

    int clean = 1;
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        BPFrameKey *k = &bp.keys[i];
        if (bp_frame_get_pin_count(k) != 0 || atomic_load(&k->latch.readers) != 0 ||
            atomic_load(&k->latch.writer) != 0)
            clean = 0;
    }
    CHECK(clean && count_valid(&bp) == HT_PAGES, "no pin or latch left, the pages still cached");

    int n = 0, ok = 1, prev = -1;
    for (int f = bp.lru.head; f != MYDB_LRU_LIST_NONE && n <= BUFFER_POOL_SIZE; f = bp.lru.next[f]) {
        if (bp.lru.prev[f] != prev) ok = 0;
        prev = f;
        n++;
    }
    CHECK(ok && n == BUFFER_POOL_SIZE && prev == bp.lru.tail,
          "LRU list still holds every frame once after the concurrent moves");

    disk_close(&dm);
    destroy_pool(&bp);
}

/* ------------------------------------------------------------------ */
/*  Step 5: the miss path with threads (section 15). Read-only: writing */
/*  a dirty victim is not safe with threads until step 6, and           */
/*  bp_alloc_page (DiskManager) is not thread-safe either.              */
/* ------------------------------------------------------------------ */

/* A page whose bytes say which page it is: its number at offset 200. */
static void write_stamped_page(DiskManager *dm, uint32_t pno)
{
    uint8_t buf[PAGE_SIZE];
    page_init(buf, pno, PAGE_TYPE_DATA);
    memcpy(buf + USER_RECORDS_OFFSET, &pno, sizeof(pno));
    page_set_checksum(buf);
    disk_write_page(dm, pno, buf);
}

static uint32_t stamp_of(const uint8_t *page)
{
    uint32_t v;
    memcpy(&v, page + USER_RECORDS_OFFSET, sizeof(v));
    return v;
}

#define MS_THREADS 8
#define MS_ROUNDS  200

typedef struct {
    BufferPool     *bp;
    _Atomic uint32_t *page;      /* the page of this round, 0 = stop */
    _Atomic int    *round;       /* bumped by the test to start a round */
    _Atomic int    *ready;       /* threads that finished the round */
    int             frame[MS_ROUNDS];
    int             wrong;
} SameWorker;

static void *same_worker_main(void *arg)
{
    SameWorker *w = arg;
    for (int r = 0; r < MS_ROUNDS; r++) {
        while (atomic_load(w->round) <= r) ;            /* spin: start together */
        uint32_t pno = atomic_load(w->page);
        int frame_idx = -1;
        uint8_t *p = bp_fetch_page(w->bp, TABLE_ID, pno, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
        if (!p || stamp_of(p) != pno) w->wrong++;
        w->frame[r] = frame_idx;
        if (p) bp_release_page(w->bp, frame_idx, BP_LATCH_S, 0);
        atomic_fetch_add(w->ready, 1);
    }
    return NULL;
}

/* Threads missing on the same page at the same moment: it is loaded
 * once, into one frame, and every thread gets that frame. */
static void test_miss_same_page(void)
{
    printf("\n[test_miss_same_page]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    for (uint32_t i = 0; i < MS_ROUNDS; i++) {
        uint32_t pno;
        disk_alloc_page(&dm, &pno);          /* pages 1 .. MS_ROUNDS */
        write_stamped_page(&dm, pno);
    }

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    _Atomic uint32_t page = 0;
    _Atomic int round = 0, ready = 0;
    static SameWorker wk[MS_THREADS];
    pthread_t t[MS_THREADS];
    for (int i = 0; i < MS_THREADS; i++) {
        wk[i] = (SameWorker){ .bp = &bp, .page = &page, .round = &round, .ready = &ready };
        pthread_create(&t[i], NULL, same_worker_main, &wk[i]);
    }

    int one_frame = 1, same_frame = 1;
    for (int r = 0; r < MS_ROUNDS; r++) {
        atomic_store(&page, (uint32_t)(r + 1));
        atomic_store(&ready, 0);
        atomic_store(&round, r + 1);                     /* go */
        while (atomic_load(&ready) < MS_THREADS) ;
        int holders = 0;
        for (int f = 0; f < BUFFER_POOL_SIZE; f++)
            if (bp_frame_has(&bp.keys[f], BP_FRAME_VALID) && bp.keys[f].table_id == TABLE_ID &&
                bp.keys[f].page_no == (uint32_t)(r + 1))
                holders++;
        if (holders != 1) one_frame = 0;
        for (int i = 1; i < MS_THREADS; i++)
            if (wk[i].frame[r] != wk[0].frame[r]) same_frame = 0;
    }
    for (int i = 0; i < MS_THREADS; i++) pthread_join(t[i], NULL);

    int wrong = 0;
    for (int i = 0; i < MS_THREADS; i++) wrong += wk[i].wrong;
    CHECK(wrong == 0, "every thread got the page, with the right bytes");
    CHECK(one_frame, "each page is in exactly one frame (loaded once)");
    CHECK(same_frame, "all threads got the same frame for it");

    disk_close(&dm);
    destroy_pool(&bp);
}

#define MT_PAGES    (BUFFER_POOL_SIZE + 904)   /* more pages than frames */
#define MT_THREADS  8
#define MT_OPS      20000

typedef struct {
    BufferPool   *bp;
    unsigned      seed;
    _Atomic long *wrong;
    _Atomic long *failed;
} MissWorker;

static void *miss_worker_main(void *arg)
{
    MissWorker *w = arg;
    unsigned r = w->seed;
    for (int i = 0; i < MT_OPS; i++) {
        r = r * 1103515245u + 12345u;
        uint32_t pno = 1 + (r >> 4) % MT_PAGES;
        BPLatchMode mode = ((r >> 24) % 4 == 0) ? BP_LATCH_X : BP_LATCH_S;
        int frame_idx;
        uint8_t *p = bp_fetch_page(w->bp, TABLE_ID, pno, mode, BP_FETCH_READ, &frame_idx);
        if (!p) { atomic_fetch_add(w->failed, 1); continue; }
        if (stamp_of(p) != pno || w->bp->keys[frame_idx].page_no != pno) atomic_fetch_add(w->wrong, 1);
        bp_release_page(w->bp, frame_idx, mode, 0);
    }
    return NULL;
}

/* More pages than frames, many threads: misses evict all the time while
 * other threads hit. Every fetch must get its own page's bytes, and the
 * pool must end consistent. Run under TSan too. */
static void test_miss_threads(void)
{
    printf("\n[test_miss_threads]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    for (uint32_t i = 0; i < MT_PAGES; i++) {
        uint32_t pno;
        disk_alloc_page(&dm, &pno);          /* pages 1 .. MT_PAGES */
        write_stamped_page(&dm, pno);
    }

    static BufferPool bp;
    init_pool(&bp, &dm, TABLE_ID);

    _Atomic long wrong = 0, failed = 0;
    MissWorker wk[MT_THREADS];
    pthread_t t[MT_THREADS];
    for (int i = 0; i < MT_THREADS; i++) {
        wk[i] = (MissWorker){ .bp = &bp, .seed = (unsigned)i * 104729u + 7u, .wrong = &wrong, .failed = &failed };
        pthread_create(&t[i], NULL, miss_worker_main, &wk[i]);
    }
    for (int i = 0; i < MT_THREADS; i++) pthread_join(t[i], NULL);

    CHECK(atomic_load(&failed) == 0, "every fetch succeeded");
    CHECK(atomic_load(&wrong) == 0, "every fetch got its own page's bytes");

    int clean = 1, mapped = 1, valid = 0;
    static uint8_t seen[MT_PAGES + 1];
    memset(seen, 0, sizeof(seen));
    for (int f = 0; f < BUFFER_POOL_SIZE; f++) {
        BPFrameKey *k = &bp.keys[f];
        if (bp_frame_get_pin_count(k) != 0 || bp_frame_has(k, BP_FRAME_IO_PROGRESS) ||
            atomic_load(&k->latch.readers) != 0 || atomic_load(&k->latch.writer) != 0)
            clean = 0;
        if (!bp_frame_has(k, BP_FRAME_VALID)) continue;
        valid++;
        if (!bp_frame_has(k, BP_FRAME_BYTES_VALID) || k->page_no == 0 || k->page_no > MT_PAGES ||
            seen[k->page_no]++ ||
            mydb_hash_table_find_frame(&bp.page_hash, TABLE_ID, k->page_no) != f ||
            stamp_of(bp.pages[f]) != k->page_no)
            mapped = 0;
    }
    CHECK(clean, "no pin, read or latch left");
    CHECK(mapped, "every frame that holds a page is found under it in the hash, no page twice");
    /* a frame can be left empty: the victim of a thread that lost the race
     * to load a page (section 15, step B) */
    printf("  (frames holding a page: %d of %d)\n", valid, BUFFER_POOL_SIZE);

    int n = 0, ok = 1, prev = -1;
    for (int f = bp.lru.head; f != MYDB_LRU_LIST_NONE && n <= BUFFER_POOL_SIZE; f = bp.lru.next[f]) {
        if (bp.lru.prev[f] != prev) ok = 0;
        prev = f;
        n++;
    }
    CHECK(ok && n == BUFFER_POOL_SIZE && prev == bp.lru.tail, "LRU list still holds every frame once");

    disk_close(&dm);
    destroy_pool(&bp);
}

/* A dirty victim whose write fails: the fetch fails, and the victim is
 * left as it was (still DIRTY, no write in progress, no pin, latch
 * free), so a later write can retry it (section 16, 2b-5). */
static void test_victim_write_fails(void)
{
    printf("\n[test_victim_write_fails]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    for (int i = 0; i < BUFFER_POOL_SIZE + 1; i++) {
        uint32_t pno;
        alloc_valid_page(&dm, &pno);   /* pages 1 .. N+1 */
    }

    BufferPool *pool = heap_pool();
    init_pool(pool, &dm, TABLE_ID);

    /* fill the pool with dirty pages: every victim needs a write */
    int frame_idx;
    for (uint32_t p = 1; p <= BUFFER_POOL_SIZE; p++) {
        bp_fetch_page(pool, TABLE_ID, p, BP_LATCH_X, BP_FETCH_READ, &frame_idx);
        bp_release_page(pool, frame_idx, BP_LATCH_X, 1);
    }

    /* a read-only fd: reads work, every write fails */
    int real_fd = dm.fd;
    dm.fd = open(TEST_FILE, O_RDONLY);
    CHECK(bp_fetch_page(pool, TABLE_ID, BUFFER_POOL_SIZE + 1, BP_LATCH_S, BP_FETCH_READ, &frame_idx) == NULL,
          "a miss whose dirty victim cannot be written fails");
    BPFrameKey *k0 = &pool->keys[0];   /* page 1, the LRU victim */
    CHECK(bp_frame_has(k0, BP_FRAME_VALID | BP_FRAME_BYTES_VALID | BP_FRAME_DIRTY) &&
          !bp_frame_has(k0, BP_FRAME_IO_PROGRESS) && k0->page_no == 1,
          "the victim still holds its page, still DIRTY, no write in progress");
    CHECK(bp_frame_get_pin_count(k0) == 0 && atomic_load(&k0->latch.readers) == 0 &&
          atomic_load(&k0->latch.writer) == 0, "no pin, latch free");
    CHECK(mydb_hash_table_find_frame(&pool->page_hash, TABLE_ID, BUFFER_POOL_SIZE + 1) ==
          MYDB_HASH_TABLE_NONE, "the missed page was not put in the hash");
    close(dm.fd);

    dm.fd = real_fd;
    uint8_t *p = bp_fetch_page(pool, TABLE_ID, BUFFER_POOL_SIZE + 1, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
    CHECK(p != NULL, "with the file writable again, the same miss works");
    if (p) bp_release_page(pool, frame_idx, BP_LATCH_S, 0);

    disk_close(&dm);
    destroy_pool(pool);
    free(pool);
}

/* ------------------------------------------------------------------ */
/*  Step 6: writing a dirty victim with threads (section 16).           */
/* ------------------------------------------------------------------ */

#define DV_PAGES    (BUFFER_POOL_SIZE + 904)   /* more pages than frames */
#define DV_THREADS  8
#define DV_OPS      20000
#define DV_WORDS    256   /* page region: word 0 = page number, 1.. = version */

/*
 * Page layout for this test, at USER_RECORDS_OFFSET: word 0 holds the
 * page number, words 1 .. DV_WORDS-1 all hold the page's version. Only
 * the page's owner thread (page % DV_THREADS) changes it, under X, so it
 * knows the last version it wrote.
 */
static uint32_t dv_last[DV_PAGES + 1];   /* per page, written only by its owner */

typedef struct {
    BufferPool   *bp;
    int           id;
    unsigned      seed;
    _Atomic long *torn;
    _Atomic long *failed;
} DirtyWorker;

static void *dirty_worker_main(void *arg)
{
    DirtyWorker *w = arg;
    unsigned r = w->seed;
    for (int i = 0; i < DV_OPS; i++) {
        r = r * 1103515245u + 12345u;
        /* 3 in 4: one of this thread's own pages (k * DV_THREADS + id),
         * changed 2 times in 3, so most frames are dirty and most victims
         * have to be written; else any page, read */
        uint32_t pno;
        if ((r >> 28) % 4 != 0)
            pno = (1 + (r >> 4) % (DV_PAGES / DV_THREADS - 1)) * DV_THREADS + (uint32_t)w->id;
        else
            pno = 1 + (r >> 4) % DV_PAGES;
        int      mine = (int)(pno % DV_THREADS) == w->id;
        int      writ = mine && ((r >> 24) % 3 != 0);
        BPLatchMode mode = writ ? BP_LATCH_X : BP_LATCH_S;
        int frame_idx;
        uint8_t *p = bp_fetch_page(w->bp, TABLE_ID, pno, mode, BP_FETCH_READ, &frame_idx);
        if (!p) { atomic_fetch_add(w->failed, 1); continue; }
        uint32_t *reg = (uint32_t *)(p + USER_RECORDS_OFFSET);
        if (writ) {
            uint32_t v = dv_last[pno] + 1;
            for (int j = 1; j < DV_WORDS; j++) reg[j] = v;
            dv_last[pno] = v;
        } else {
            int whole = (reg[0] == pno);
            for (int j = 2; whole && j < DV_WORDS; j++) if (reg[j] != reg[1]) whole = 0;
            if (!whole) atomic_fetch_add(w->torn, 1);
        }
        bp_release_page(w->bp, frame_idx, mode, writ);
    }
    return NULL;
}

/*
 * Many threads change pages while misses evict them all the time, so
 * dirty victims are written while other threads want the same pages.
 * At the end everything is flushed and each page is read straight from
 * disk: it must hold exactly its owner's last version. A victim written
 * without its latch can lose a change (its DIRTY cleared over a newer
 * change) or put half a change on disk. Run under TSan too.
 * With a flusher, one more thread calls bp_flush_table (FLUSHER_TABLE)
 * or bp_flush_dirty_all (FLUSHER_ALL) over and over meanwhile, so the
 * flushes race the victim writes and the changes.
 */
#define FLUSHER_NONE  0
#define FLUSHER_TABLE 1
#define FLUSHER_ALL   2

typedef struct {
    BufferPool  *bp;
    int          kind;     /* FLUSHER_TABLE or FLUSHER_ALL */
    _Atomic int  stop;
    _Atomic long failed;
    long         rounds;
} Flusher;

static void *flusher_main(void *arg)
{
    Flusher *f = arg;
    while (!atomic_load(&f->stop)) {
        int rc = (f->kind == FLUSHER_ALL) ? bp_flush_dirty_all(f->bp)
                                          : bp_flush_table(f->bp, TABLE_ID);
        if (rc != MYDB_OK) atomic_fetch_add(&f->failed, 1);
        f->rounds++;
    }
    return NULL;
}

static void run_dirty_threads(int flusher)
{
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    for (uint32_t i = 0; i < DV_PAGES; i++) {
        uint32_t pno;
        disk_alloc_page(&dm, &pno);          /* pages 1 .. DV_PAGES, version 0 */
        write_stamped_page(&dm, pno);
        dv_last[pno] = 0;
    }

    BufferPool *pool = heap_pool();
    init_pool(pool, &dm, TABLE_ID);

    _Atomic long torn = 0, failed = 0;
    DirtyWorker wk[DV_THREADS];
    pthread_t t[DV_THREADS];
    for (int i = 0; i < DV_THREADS; i++) {
        wk[i] = (DirtyWorker){ .bp = pool, .id = i, .seed = (unsigned)i * 7907u + 3u,
                               .torn = &torn, .failed = &failed };
        pthread_create(&t[i], NULL, dirty_worker_main, &wk[i]);
    }
    Flusher fl = { .bp = pool, .kind = flusher };
    pthread_t tfl;
    if (flusher != FLUSHER_NONE) pthread_create(&tfl, NULL, flusher_main, &fl);
    for (int i = 0; i < DV_THREADS; i++) pthread_join(t[i], NULL);
    if (flusher != FLUSHER_NONE) {
        atomic_store(&fl.stop, 1);
        pthread_join(tfl, NULL);
        printf("  (flushes run meanwhile: %ld)\n", fl.rounds);
        CHECK(atomic_load(&fl.failed) == 0, "every flush succeeded");
    }

    CHECK(atomic_load(&failed) == 0, "every fetch succeeded");
    CHECK(atomic_load(&torn) == 0, "no reader saw a half-changed page");

    int clean = 1;
    for (int f = 0; f < BUFFER_POOL_SIZE; f++) {
        BPFrameKey *k = &pool->keys[f];
        if (bp_frame_get_pin_count(k) != 0 || bp_frame_has(k, BP_FRAME_IO_PROGRESS) ||
            atomic_load(&k->latch.readers) != 0 || atomic_load(&k->latch.writer) != 0)
            clean = 0;
    }
    CHECK(clean, "no pin, write in progress or latch left");

    CHECK(bp_flush_dirty_all(pool) == MYDB_OK, "final flush");
    int lost = 0, bad = 0, written = 0;
    uint8_t buf[PAGE_SIZE];
    for (uint32_t pno = 1; pno <= DV_PAGES; pno++) {
        if (disk_read_page(&dm, pno, buf) != MYDB_OK || page_verify_checksum(buf) != MYDB_OK) { bad++; continue; }
        const uint32_t *reg = (const uint32_t *)(buf + USER_RECORDS_OFFSET);
        int whole = (reg[0] == pno);
        for (int j = 2; whole && j < DV_WORDS; j++) if (reg[j] != reg[1]) whole = 0;
        if (!whole) bad++;
        else if (reg[1] != dv_last[pno]) lost++;
        if (dv_last[pno]) written++;
    }
    printf("  (pages changed: %d of %d)\n", written, DV_PAGES);
    CHECK(bad == 0, "every page on disk is whole, with a valid checksum");
    CHECK(lost == 0, "every page on disk holds its owner's last change (none lost)");

    disk_close(&dm);
    destroy_pool(pool);
    free(pool);
}

static void test_dirty_victim_threads(void)
{
    printf("\n[test_dirty_victim_threads]\n");
    run_dirty_threads(FLUSHER_NONE);
}

static void test_dirty_threads_with_flusher(void)
{
    printf("\n[test_dirty_threads_with_flusher]\n");
    run_dirty_threads(FLUSHER_TABLE);
}

static void test_dirty_threads_with_flush_all(void)
{
    printf("\n[test_dirty_threads_with_flush_all]\n");
    run_dirty_threads(FLUSHER_ALL);
}

/* ------------------------------------------------------------------ */
/*  bp_flush_page under the latch: pinned, SX, waits for X and for      */
/*  another writer.                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    BufferPool  *bp;
    uint32_t     pno;
    _Atomic int  done;   /* 1 once bp_flush_page returned */
    int          rc;
} OneFlush;

static void *one_flush_main(void *arg)
{
    OneFlush *f = arg;
    f->rc = bp_flush_page(f->bp, TABLE_ID, f->pno);
    atomic_store(&f->done, 1);
    return NULL;
}

static int flushed_within(OneFlush *f, long ms)
{
    for (long t = 0; t < ms; t++) { if (atomic_load(&f->done)) return 1; sleep_ms(1); }
    return atomic_load(&f->done);
}

static void test_flush_page_latched(void)
{
    printf("\n[test_flush_page_latched]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    uint32_t pno;
    alloc_valid_page(&dm, &pno);

    BufferPool *pool = heap_pool();
    init_pool(pool, &dm, TABLE_ID);

    /* X held and the page changed: the flush waits, and once X is let go
     * (dirty) it writes the changed bytes, not the old ones */
    int frame_idx;
    uint8_t *page = bp_fetch_page(pool, TABLE_ID, pno, BP_LATCH_X, BP_FETCH_READ, &frame_idx);
    BPFrameKey *k = &pool->keys[frame_idx];
    memset(page + USER_RECORDS_OFFSET, 0xAB, 256);

    OneFlush a = { .bp = pool, .pno = pno };
    pthread_t ta;
    pthread_create(&ta, NULL, one_flush_main, &a);
    sleep_ms(50);
    CHECK(!atomic_load(&a.done), "the flush waits while X is held");
    CHECK(bp_frame_get_pin_count(k) == 2, "the waiting flush holds a pin");
    bp_release_page(pool, frame_idx, BP_LATCH_X, 1);
    CHECK(flushed_within(&a, 2000) && a.rc == MYDB_OK, "the flush finishes once X is let go");
    pthread_join(ta, NULL);

    uint8_t rbuf[PAGE_SIZE];
    disk_read_page(&dm, pno, rbuf);
    uint8_t want[256];
    memset(want, 0xAB, sizeof(want));
    CHECK(page_verify_checksum(rbuf) == MYDB_OK &&
          memcmp(rbuf + USER_RECORDS_OFFSET, want, sizeof(want)) == 0,
          "the change made under X is on disk, with a valid checksum");
    CHECK(!bp_frame_has(k, BP_FRAME_DIRTY | BP_FRAME_IO_PROGRESS) &&
          bp_frame_has(k, BP_FRAME_VALID | BP_FRAME_BYTES_VALID),
          "the frame is clean, still holds the page, no write in progress");

    /* another writer holds SX: the flush waits for it too; readers in S
     * are not kept out */
    page = bp_fetch_page(pool, TABLE_ID, pno, BP_LATCH_SX, BP_FETCH_READ, &frame_idx);
    OneFlush b = { .bp = pool, .pno = pno };
    pthread_t tb;
    pthread_create(&tb, NULL, one_flush_main, &b);
    sleep_ms(50);
    CHECK(!atomic_load(&b.done), "the flush waits while another thread holds SX");
    OneFetch r = { .bp = pool, .pno = pno, .mode = BP_LATCH_S };
    pthread_t tr;
    pthread_create(&tr, NULL, one_fetch_main, &r);
    CHECK(got_within(&r, 2000), "a reader still gets S meanwhile");
    atomic_store(&r.go, 1);
    pthread_join(tr, NULL);
    bp_release_page(pool, frame_idx, BP_LATCH_SX, 0);
    CHECK(flushed_within(&b, 2000) && b.rc == MYDB_OK, "the flush finishes once SX is let go");
    pthread_join(tb, NULL);

    CHECK(bp_frame_get_pin_count(k) == 0 && atomic_load(&k->latch.readers) == 0 &&
          atomic_load(&k->latch.writer) == 0, "all released: no pin, latch free");

    disk_close(&dm);
    destroy_pool(pool);
    free(pool);
}

/* ------------------------------------------------------------------ */
/*  bp_flush_table: page numbers read under the bucket locks, each page */
/*  then flushed like bp_flush_page.                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    BufferPool  *bp;
    int          table_id;
    _Atomic int  done;
    int          rc;
} TableFlush;

static void *table_flush_main(void *arg)
{
    TableFlush *f = arg;
    f->rc = bp_flush_table(f->bp, f->table_id);
    atomic_store(&f->done, 1);
    return NULL;
}

#define FT_PAGES 8

static void test_flush_table_latched(void)
{
    printf("\n[test_flush_table_latched]\n");
    const char *path_a = "/tmp/mydb_test_bp_a.mydb";
    const char *path_b = "/tmp/mydb_test_bp_b.mydb";
    unlink(path_a); unlink(path_b);

    DiskManager dm_a, dm_b;
    disk_create(&dm_a, path_a);
    disk_create(&dm_b, path_b);
    uint32_t pno;
    for (int i = 0; i < FT_PAGES; i++) { alloc_valid_page(&dm_a, &pno); alloc_valid_page(&dm_b, &pno); }

    BufferPool *pool = heap_pool();
    mydb_hash_table_init(&files, 6);
    mydb_hash_table_add_ptr(&files, 1, 0, &dm_a);
    mydb_hash_table_add_ptr(&files, 2, 0, &dm_b);
    bp_init(pool, &files);

    /* every page of both tables changed and dirty: 0x11 for table 1,
     * 0x22 for table 2 */
    int frame_idx;
    for (uint32_t p = 1; p <= FT_PAGES; p++) {
        for (int t = 1; t <= 2; t++) {
            uint8_t *page = bp_fetch_page(pool, t, p, BP_LATCH_X, BP_FETCH_READ, &frame_idx);
            memset(page + USER_RECORDS_OFFSET, t == 1 ? 0x11 : 0x22, 256);
            bp_release_page(pool, frame_idx, BP_LATCH_X, 1);
        }
    }

    /* page 1 of table 1 held in X and changed again: the flush waits for
     * it and writes the newer bytes */
    uint8_t *held = bp_fetch_page(pool, 1, 1, BP_LATCH_X, BP_FETCH_READ, &frame_idx);
    memset(held + USER_RECORDS_OFFSET, 0x33, 256);

    TableFlush f = { .bp = pool, .table_id = 1 };
    pthread_t tf;
    pthread_create(&tf, NULL, table_flush_main, &f);
    sleep_ms(50);
    CHECK(!atomic_load(&f.done), "the table flush waits while one of its pages is held in X");
    bp_release_page(pool, frame_idx, BP_LATCH_X, 1);
    for (int t = 0; t < 2000 && !atomic_load(&f.done); t++) sleep_ms(1);
    CHECK(atomic_load(&f.done) && f.rc == MYDB_OK, "it finishes once X is let go");
    pthread_join(tf, NULL);

    int bad_a = 0, bad_b = 0;
    uint8_t buf[PAGE_SIZE], want[256];
    for (uint32_t p = 1; p <= FT_PAGES; p++) {
        memset(want, p == 1 ? 0x33 : 0x11, sizeof(want));
        disk_read_page(&dm_a, p, buf);
        if (page_verify_checksum(buf) != MYDB_OK ||
            memcmp(buf + USER_RECORDS_OFFSET, want, sizeof(want)) != 0) bad_a++;
        disk_read_page(&dm_b, p, buf);
        if (buf[USER_RECORDS_OFFSET] == 0x22) bad_b++;   /* table 2 must not be written */
    }
    CHECK(bad_a == 0, "every page of table 1 is on disk with its last change");
    CHECK(bad_b == 0, "no page of table 2 was written");

    int dirty_a = 0, dirty_b = 0, left = 0;
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        BPFrameKey *k = &pool->keys[i];
        if (bp_frame_has(k, BP_FRAME_VALID | BP_FRAME_DIRTY)) {
            if (k->table_id == 1) dirty_a++;
            else                  dirty_b++;
        }
        if (bp_frame_get_pin_count(k) != 0 || bp_frame_has(k, BP_FRAME_IO_PROGRESS) ||
            atomic_load(&k->latch.readers) != 0 || atomic_load(&k->latch.writer) != 0) left++;
    }
    CHECK(dirty_a == 0 && dirty_b == FT_PAGES, "table 1 clean, table 2 still dirty");
    CHECK(left == 0, "no pin, write in progress or latch left");

    destroy_pool(pool);
    free(pool);
    disk_close(&dm_a); disk_close(&dm_b);
    unlink(path_a); unlink(path_b);
}

/* ------------------------------------------------------------------ */
/*  bp_flush_dirty_all: every dirty page listed under the bucket locks, */
/*  each then flushed like bp_flush_page.                               */
/* ------------------------------------------------------------------ */

typedef struct {
    BufferPool  *bp;
    _Atomic int  done;
    int          rc;
} AllFlush;

static void *all_flush_main(void *arg)
{
    AllFlush *f = arg;
    f->rc = bp_flush_dirty_all(f->bp);
    atomic_store(&f->done, 1);
    return NULL;
}

static void test_flush_all_latched(void)
{
    printf("\n[test_flush_all_latched]\n");
    const char *path_a = "/tmp/mydb_test_bp_a.mydb";
    const char *path_b = "/tmp/mydb_test_bp_b.mydb";
    unlink(path_a); unlink(path_b);

    DiskManager dm_a, dm_b;
    disk_create(&dm_a, path_a);
    disk_create(&dm_b, path_b);
    uint32_t pno;
    for (int i = 0; i < FT_PAGES; i++) { alloc_valid_page(&dm_a, &pno); alloc_valid_page(&dm_b, &pno); }

    BufferPool *pool = heap_pool();
    mydb_hash_table_init(&files, 6);
    mydb_hash_table_add_ptr(&files, 1, 0, &dm_a);
    mydb_hash_table_add_ptr(&files, 2, 0, &dm_b);
    bp_init(pool, &files);

    /* every page of both tables changed and dirty: 0x11 for table 1,
     * 0x22 for table 2 */
    int frame_idx;
    for (uint32_t p = 1; p <= FT_PAGES; p++) {
        for (int t = 1; t <= 2; t++) {
            uint8_t *page = bp_fetch_page(pool, t, p, BP_LATCH_X, BP_FETCH_READ, &frame_idx);
            memset(page + USER_RECORDS_OFFSET, t == 1 ? 0x11 : 0x22, 256);
            bp_release_page(pool, frame_idx, BP_LATCH_X, 1);
        }
    }

    /* page 1 of table 2 held in X and changed again: the flush waits for
     * it and writes the newer bytes */
    uint8_t *held = bp_fetch_page(pool, 2, 1, BP_LATCH_X, BP_FETCH_READ, &frame_idx);
    memset(held + USER_RECORDS_OFFSET, 0x33, 256);

    AllFlush f = { .bp = pool };
    pthread_t tf;
    pthread_create(&tf, NULL, all_flush_main, &f);
    sleep_ms(50);
    CHECK(!atomic_load(&f.done), "the flush waits while a dirty page is held in X");
    bp_release_page(pool, frame_idx, BP_LATCH_X, 1);
    for (int t = 0; t < 2000 && !atomic_load(&f.done); t++) sleep_ms(1);
    CHECK(atomic_load(&f.done) && f.rc == MYDB_OK, "it finishes once X is let go");
    pthread_join(tf, NULL);

    /* each page in its own table's file, with its last change */
    int bad = 0;
    uint8_t buf[PAGE_SIZE], want[256];
    for (uint32_t p = 1; p <= FT_PAGES; p++) {
        for (int t = 1; t <= 2; t++) {
            memset(want, t == 1 ? 0x11 : (p == 1 ? 0x33 : 0x22), sizeof(want));
            disk_read_page(t == 1 ? &dm_a : &dm_b, p, buf);
            if (page_verify_checksum(buf) != MYDB_OK ||
                memcmp(buf + USER_RECORDS_OFFSET, want, sizeof(want)) != 0) bad++;
        }
    }
    CHECK(bad == 0, "every page of both tables is in its own file with its last change");

    int dirty = 0, left = 0;
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        BPFrameKey *k = &pool->keys[i];
        if (bp_frame_has(k, BP_FRAME_DIRTY)) dirty++;
        if (bp_frame_get_pin_count(k) != 0 || bp_frame_has(k, BP_FRAME_IO_PROGRESS) ||
            atomic_load(&k->latch.readers) != 0 || atomic_load(&k->latch.writer) != 0) left++;
    }
    CHECK(dirty == 0, "no dirty page left");
    CHECK(left == 0, "no pin, write in progress or latch left");

    destroy_pool(pool);
    free(pool);
    disk_close(&dm_a); disk_close(&dm_b);
    unlink(path_a); unlink(path_b);
}

/* ------------------------------------------------------------------ */
/*  bp_evict_table: pages listed under the bucket locks, each pinned    */
/*  through the hash and its key cleared with clear_frame_key.          */
/* ------------------------------------------------------------------ */

/* Dirty pages are dropped without a write; a pinned page is left in the
 * pool and reported, while the table's other pages still go. */
static void test_evict_table_latched(void)
{
    printf("\n[test_evict_table_latched]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    uint32_t pno;
    for (int i = 0; i < FT_PAGES; i++) alloc_valid_page(&dm, &pno);

    BufferPool *pool = heap_pool();
    init_pool(pool, &dm, TABLE_ID);

    int frame_idx;
    for (uint32_t p = 1; p <= FT_PAGES; p++) {
        uint8_t *page = bp_fetch_page(pool, TABLE_ID, p, BP_LATCH_X, BP_FETCH_READ, &frame_idx);
        memset(page + USER_RECORDS_OFFSET, 0x44, 256);
        bp_release_page(pool, frame_idx, BP_LATCH_X, 1);   /* dirty */
    }

    /* page 3 in use: held in S */
    bp_fetch_page(pool, TABLE_ID, 3, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
    CHECK(bp_evict_table(pool, TABLE_ID) == MYDB_ERR, "a page in use: evict reports it");
    CHECK(count_valid(pool) == 1 && mydb_hash_table_find_frame(&pool->page_hash, TABLE_ID, 3) == frame_idx,
          "only the page in use is left, still in the hash");
    CHECK(bp_frame_has(&pool->keys[frame_idx], BP_FRAME_DIRTY) && bp_frame_get_pin_count(&pool->keys[frame_idx]) == 1,
          "it is untouched: still dirty, only the user's pin");
    bp_release_page(pool, frame_idx, BP_LATCH_S, 0);
    CHECK(bp_evict_table(pool, TABLE_ID) == MYDB_OK && count_valid(pool) == 0,
          "once released, evict drops it too");

    int written = 0, left = 0;
    uint8_t buf[PAGE_SIZE];
    for (uint32_t p = 1; p <= FT_PAGES; p++) {
        disk_read_page(&dm, p, buf);
        if (buf[USER_RECORDS_OFFSET] == 0x44) written++;
    }
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        BPFrameKey *k = &pool->keys[i];
        if (atomic_load(&k->state) != 0 || atomic_load(&k->latch.readers) != 0 ||
            atomic_load(&k->latch.writer) != 0) left++;
    }
    CHECK(written == 0, "the dropped changes were never written");
    CHECK(left == 0, "every frame empty: no flag, pin or latch left");

    disk_close(&dm);
    destroy_pool(pool);
    free(pool);
}

/*
 * One thread loads table 1's pages and evicts the table, over and over,
 * while reader threads read table 2, which has more pages than the pool,
 * so their misses evict all the time, table 1's frames included. At the
 * end the pool must be consistent: every frame with a page is found in
 * the hash under its own key, the hash holds no other entries, and
 * nothing is left pinned or latched. Run under TSan too.
 */
#define ET_PAGES_2  (BUFFER_POOL_SIZE + 512)
#define ET_PAGES_1  64
#define ET_READERS  6
#define ET_OPS      20000

typedef struct {
    BufferPool   *bp;
    unsigned      seed;
    _Atomic long *failed;
    _Atomic long *wrong;
} EvictReader;

static void *evict_reader_main(void *arg)
{
    EvictReader *w = arg;
    unsigned r = w->seed;
    for (int i = 0; i < ET_OPS; i++) {
        r = r * 1103515245u + 12345u;
        uint32_t pno = 1 + (r >> 4) % ET_PAGES_2;
        int frame_idx;
        uint8_t *p = bp_fetch_page(w->bp, 2, pno, BP_LATCH_S, BP_FETCH_READ, &frame_idx);
        if (!p) { atomic_fetch_add(w->failed, 1); continue; }
        if (stamp_of(p) != pno) atomic_fetch_add(w->wrong, 1);
        bp_release_page(w->bp, frame_idx, BP_LATCH_S, 0);
    }
    return NULL;
}

typedef struct {
    BufferPool  *bp;
    _Atomic int  stop;
    long         rounds, busy;
    _Atomic long wrong;
} Evictor;

static void *evictor_main(void *arg)
{
    Evictor *e = arg;
    while (!atomic_load(&e->stop)) {
        for (uint32_t p = 1; p <= ET_PAGES_1; p++) {
            int frame_idx;
            uint8_t *page = bp_fetch_page(e->bp, 1, p, BP_LATCH_X, BP_FETCH_READ, &frame_idx);
            if (!page) continue;
            if (stamp_of(page) != p) atomic_fetch_add(&e->wrong, 1);
            bp_release_page(e->bp, frame_idx, BP_LATCH_X, (p & 1));   /* half dirty */
        }
        /* a reader's miss may hold one of these frames as its victim for
         * a moment: then that page stays and MYDB_ERR is returned */
        if (bp_evict_table(e->bp, 1) != MYDB_OK) e->busy++;
        e->rounds++;
    }
    return NULL;
}

static void test_evict_table_threads(void)
{
    printf("\n[test_evict_table_threads]\n");
    const char *path_a = "/tmp/mydb_test_bp_a.mydb";
    const char *path_b = "/tmp/mydb_test_bp_b.mydb";
    unlink(path_a); unlink(path_b);

    DiskManager dm_a, dm_b;
    disk_create(&dm_a, path_a);
    disk_create(&dm_b, path_b);
    uint32_t pno;
    for (uint32_t i = 0; i < ET_PAGES_1; i++) { disk_alloc_page(&dm_a, &pno); write_stamped_page(&dm_a, pno); }
    for (uint32_t i = 0; i < ET_PAGES_2; i++) { disk_alloc_page(&dm_b, &pno); write_stamped_page(&dm_b, pno); }

    BufferPool *pool = heap_pool();
    mydb_hash_table_init(&files, 6);
    mydb_hash_table_add_ptr(&files, 1, 0, &dm_a);
    mydb_hash_table_add_ptr(&files, 2, 0, &dm_b);
    bp_init(pool, &files);

    _Atomic long failed = 0, wrong = 0;
    EvictReader wk[ET_READERS];
    pthread_t t[ET_READERS];
    for (int i = 0; i < ET_READERS; i++) {
        wk[i] = (EvictReader){ .bp = pool, .seed = (unsigned)i * 6151u + 11u,
                               .failed = &failed, .wrong = &wrong };
        pthread_create(&t[i], NULL, evict_reader_main, &wk[i]);
    }
    Evictor ev = { .bp = pool };
    pthread_t te;
    pthread_create(&te, NULL, evictor_main, &ev);
    for (int i = 0; i < ET_READERS; i++) pthread_join(t[i], NULL);
    atomic_store(&ev.stop, 1);
    pthread_join(te, NULL);
    printf("  (evict rounds: %ld, with a page in use: %ld)\n", ev.rounds, ev.busy);

    CHECK(atomic_load(&failed) == 0, "every read succeeded");
    CHECK(atomic_load(&wrong) == 0 && atomic_load(&ev.wrong) == 0,
          "every fetch got the bytes of the page it asked for");
    CHECK(bp_evict_table(pool, 1) == MYDB_OK, "with nothing running, evict succeeds");

    int bad = 0, valid = 0, entries = 0, left = 0;
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        BPFrameKey *k = &pool->keys[i];
        if (bp_frame_has(k, BP_FRAME_VALID)) {
            valid++;
            if (k->table_id == 1 ||
                mydb_hash_table_find_frame(&pool->page_hash, k->table_id, k->page_no) != i) bad++;
        }
        if (bp_frame_get_pin_count(k) != 0 || bp_frame_has(k, BP_FRAME_IO_PROGRESS) ||
            atomic_load(&k->latch.readers) != 0 || atomic_load(&k->latch.writer) != 0) left++;
    }
    for (uint32_t s = 0; s <= pool->page_hash.mask; s++)
        if (pool->page_hash.slots[s].id != MYDB_HASH_TABLE_EMPTY_ID) entries++;
    CHECK(bad == 0, "no page of table 1 left; every other page is in the hash under its own frame");
    CHECK(entries == valid, "the hash holds exactly one entry per frame with a page");
    CHECK(left == 0, "no pin, write in progress or latch left");

    destroy_pool(pool);
    free(pool);
    disk_close(&dm_a); disk_close(&dm_b);
    unlink(path_a); unlink(path_b);
}

int main(void)
{
    printf("=== test_buffer_pool ===\n");

    test_fetch_and_unpin();
    test_dirty_flush();
    test_cache_hit();
    test_lru_eviction();
    test_fill_from_frame0();
    test_lru_order();
    test_failed_load_keeps_mapping();
    test_evict_table_clears_hash();
    test_init_keeps_page_bytes();
    test_storage_init_on_garbage();
    test_page0_rejected();
    test_alloc_page();
    test_two_tables_write_to_own_files();
    test_zero_page_refused();
    test_alloc_page_made_in_pool();
    test_alloc_and_fetch_new();
    test_state_word();
    test_clear_keeps_latch();
    test_hit_latch_modes();
    test_hit_threads();
    test_miss_same_page();
    test_miss_threads();
    test_victim_write_fails();
    test_dirty_victim_threads();
    test_flush_page_latched();
    test_flush_table_latched();
    test_dirty_threads_with_flusher();
    test_flush_all_latched();
    test_dirty_threads_with_flush_all();
    test_evict_table_latched();
    test_evict_table_threads();

    printf("\nResults: %d/%d passed\n", tests_passed, tests_run);
    cleanup();
    return (tests_passed == tests_run) ? 0 : 1;
}
