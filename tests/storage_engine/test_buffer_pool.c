#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <assert.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>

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
    uint8_t *page = bp_fetch_page(&bp, TABLE_ID, pno);
    CHECK(page != NULL, "bp_fetch_page returns non-NULL");
    CHECK(memcmp(page, wbuf, PAGE_SIZE) == 0, "fetched data matches disk");

    /* Unpin without marking dirty */
    CHECK(bp_unpin_page(&bp, TABLE_ID, pno, 0) == MYDB_OK, "unpin succeeds");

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
    uint8_t *page = bp_fetch_page(&bp, TABLE_ID, pno);
    page_init(page, pno, PAGE_TYPE_DATA);
    memset(page + USER_RECORDS_OFFSET, 0xCD, 256);
    bp_unpin_page(&bp, TABLE_ID, pno, 1); /* dirty=1 */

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

    uint8_t *p1 = bp_fetch_page(&bp, TABLE_ID, pno);
    memset(p1, 0x77, PAGE_SIZE);
    bp_unpin_page(&bp, TABLE_ID, pno, 0);

    /* Fetch the same page again — must return the same frame pointer */
    uint8_t *p2 = bp_fetch_page(&bp, TABLE_ID, pno);
    CHECK(p1 == p2, "second fetch returns same frame (cache hit)");
    bp_unpin_page(&bp, TABLE_ID, pno, 0);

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
        uint8_t *p = bp_fetch_page(&bp, TABLE_ID, (uint32_t)i);
        CHECK(p != NULL, "fetch succeeds while frames available");
        bp_unpin_page(&bp, TABLE_ID, (uint32_t)i, 0);
    }

    /* Fetching one more page (65) should evict the LRU frame (page 1) */
    uint8_t *p65 = bp_fetch_page(&bp, TABLE_ID, BUFFER_POOL_SIZE + 1);
    CHECK(p65 != NULL, "fetch page 65 succeeds via LRU eviction");
    bp_unpin_page(&bp, TABLE_ID, BUFFER_POOL_SIZE + 1, 0);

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
        uint8_t *p = bp_fetch_page(&bp, TABLE_ID, pno);
        CHECK(p == bp.pages[i], "page lands in the next frame from frame 0");
        bp_unpin_page(&bp, TABLE_ID, pno, 0);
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
    for (int i = 1; i <= BUFFER_POOL_SIZE; i++) {
        bp_fetch_page(&bp, TABLE_ID, (uint32_t)i);
        bp_unpin_page(&bp, TABLE_ID, (uint32_t)i, 0);
    }

    /* Hit on page 1 moves it to MRU, so page 2 (frame 1) is now LRU */
    uint8_t *p1 = bp_fetch_page(&bp, TABLE_ID, 1);
    CHECK(p1 == bp.pages[0], "hit on page 1 returns frame 0");
    bp_unpin_page(&bp, TABLE_ID, 1, 0);

    /* Pin page 2, so the next miss must skip it and evict page 3 (frame 2) */
    bp_fetch_page(&bp, TABLE_ID, 2);
    uint8_t *pn1 = bp_fetch_page(&bp, TABLE_ID, BUFFER_POOL_SIZE + 1);
    CHECK(pn1 == bp.pages[2], "miss skips pinned page 2 and evicts page 3");
    bp_unpin_page(&bp, TABLE_ID, BUFFER_POOL_SIZE + 1, 0);
    bp_unpin_page(&bp, TABLE_ID, 2, 0);

    /* Page 1 was touched, so it survived; page 3 was evicted */
    CHECK(bp_fetch_page(&bp, TABLE_ID, 1) == bp.pages[0],
          "recently used page 1 is still cached");
    bp_unpin_page(&bp, TABLE_ID, 1, 0);

    /* Page 2 was touched by the pinned fetch, so the LRU page is now page 4
     * (frame 3) */
    uint8_t *pn2 = bp_fetch_page(&bp, TABLE_ID, BUFFER_POOL_SIZE + 2);
    CHECK(pn2 == bp.pages[3], "next miss evicts page 4, the new LRU");
    bp_unpin_page(&bp, TABLE_ID, BUFFER_POOL_SIZE + 2, 0);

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

/* A miss whose load fails (bad checksum) must leave the victim frame
 * empty, not still keyed as the evicted page with the new bytes in it
 * (T-037). Before the fix, the next fetch of page 1 was a "hit" that
 * returned the corrupt page's bytes. */
static void test_failed_load_empties_victim(void)
{
    printf("\n[test_failed_load_empties_victim]\n");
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
    for (int i = 1; i <= BUFFER_POOL_SIZE; i++) {
        bp_fetch_page(&bp, TABLE_ID, (uint32_t)i);
        bp_unpin_page(&bp, TABLE_ID, (uint32_t)i, 0);
    }

    CHECK(bp_fetch_page(&bp, TABLE_ID, bad) == NULL,
          "fetch of the corrupt page fails");
    CHECK(!bp_frame_has(&bp.keys[0], BP_FRAME_VALID) && count_valid(&bp) == BUFFER_POOL_SIZE - 1,
          "the victim frame is left empty");

    uint8_t *p1 = bp_fetch_page(&bp, TABLE_ID, 1);
    PageHeader ph;
    if (p1) page_read_header(p1, &ph);
    CHECK(p1 != NULL && ph.page_no == 1,
          "page 1 is read again from disk, not served from the stale frame");
    bp_unpin_page(&bp, TABLE_ID, 1, 0);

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

    bp_fetch_page(&bp, 7, 1);
    bp_unpin_page(&bp, 7, 1, 0);
    CHECK(bp_evict_table(&bp, 7) == MYDB_OK && count_valid(&bp) == 0,
          "evict table empties its frame");
    CHECK(bp_unpin_page(&bp, 7, 1, 0) == MYDB_ERR,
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
    CHECK(bp_fetch_page(&bp, TABLE_ID, 0) == NULL,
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
    uint8_t *p = bp_alloc_page(&bp, TABLE_ID, &new_pno);
    CHECK(p != NULL,    "bp_alloc_page returns non-NULL");
    CHECK(new_pno == 1, "first allocated page is page 1");

    /* Init the page, write something into the body, and flush */
    page_init(p, new_pno, PAGE_TYPE_DATA);
    memset(p + USER_RECORDS_OFFSET, 0xEE, 256);
    bp_unpin_page(&bp, TABLE_ID, new_pno, 1);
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
            uint8_t *page = bp_fetch_page(&bp, t, p);
            if (!page) { fetch_failures++; continue; }
            uint32_t mark[2] = { (uint32_t)t, p };
            memcpy(page + 100, mark, sizeof(mark));
            bp_unpin_page(&bp, t, p, 1);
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

    CHECK(bp_fetch_page(&bp, 3, 1) == NULL, "a table with no file: fetch returns NULL");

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
    uint8_t *p = bp_alloc_page(&bp, TABLE_ID, &pno);
    page_init(p, pno, PAGE_TYPE_DATA);
    memset(p + USER_RECORDS_OFFSET, 0x5A, 256);
    bp_unpin_page(&bp, TABLE_ID, pno, 1);
    CHECK(bp_flush_page(&bp, TABLE_ID, pno) == MYDB_OK, "page written");
    bp_evict_table(&bp, TABLE_ID);
    CHECK(bp_fetch_page(&bp, TABLE_ID, pno) != NULL, "the written page reads back");
    bp_unpin_page(&bp, TABLE_ID, pno, 0);
    bp_evict_table(&bp, TABLE_ID);

    /* wipe it on disk */
    uint8_t zeros[PAGE_SIZE];
    memset(zeros, 0, PAGE_SIZE);
    disk_write_page(&dm, pno, zeros);
    CHECK(bp_fetch_page(&bp, TABLE_ID, pno) == NULL, "a page of zeros is refused");
    CHECK(count_valid(&bp) == 0, "and no frame holds it");

    disk_close(&dm);
    destroy_pool(&bp);
}

/*
 * Review finding 13: bp_alloc_page makes the new page in the pool, zeroed
 * and dirty, without reading it from disk. Being dirty, it is written
 * (with a checksum) even if the caller unpins it clean.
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
    uint8_t *p = bp_alloc_page(&bp, TABLE_ID, &pno);
    int zero = (p != NULL);
    for (int i = 0; zero && i < PAGE_SIZE; i++)
        if (p[i] != 0) zero = 0;
    CHECK(zero, "the new frame is all zeros");

    int fi = mydb_hash_table_find_frame(&bp.page_hash, TABLE_ID, pno);
    CHECK(fi >= 0 && bp_frame_has(&bp.keys[fi], BP_FRAME_DIRTY) && bp_frame_get_pin_count(&bp.keys[fi]) == 1,
          "it is keyed, pinned once, and dirty");

    page_init(p, pno, PAGE_TYPE_INDEX);
    bp_unpin_page(&bp, TABLE_ID, pno, 0);   /* unpinned clean */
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

    bp_fetch_page(&bp, TABLE_ID, pno);
    int fi = mydb_hash_table_find_frame(&bp.page_hash, TABLE_ID, pno);
    BPFrameKey *k = (fi >= 0) ? &bp.keys[fi] : &bp.keys[0];
    CHECK(fi >= 0 && atomic_load(&k->state) == (BP_FRAME_VALID | BP_FRAME_BYTES_VALID | 1),
          "a load: VALID and BYTES_VALID, one pin, not dirty");
    CHECK(k->table_id == TABLE_ID && k->page_no == pno, "the key names the page");

    bp_fetch_page(&bp, TABLE_ID, pno);
    CHECK(bp_frame_get_pin_count(k) == 2, "a hit adds a pin");
    bp_unpin_page(&bp, TABLE_ID, pno, 1);
    CHECK(bp_frame_get_pin_count(k) == 1 && bp_frame_has(k, BP_FRAME_DIRTY), "unpin dirty: one pin left, DIRTY");
    bp_unpin_page(&bp, TABLE_ID, pno, 0);
    CHECK(bp_frame_get_pin_count(k) == 0 && bp_frame_has(k, BP_FRAME_DIRTY), "unpin clean keeps DIRTY");
    CHECK(bp_unpin_page(&bp, TABLE_ID, pno, 0) == MYDB_ERR && bp_frame_get_pin_count(k) == 0,
          "an unpin with no pin is refused and does not wrap the count");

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

    bp_fetch_page(&bp, TABLE_ID, pno);
    bp_unpin_page(&bp, TABLE_ID, pno, 0);
    int fi = mydb_hash_table_find_frame(&bp.page_hash, TABLE_ID, pno);
    BPFrameKey *k = (fi >= 0) ? &bp.keys[fi] : &bp.keys[0];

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

int main(void)
{
    printf("=== test_buffer_pool ===\n");

    test_fetch_and_unpin();
    test_dirty_flush();
    test_cache_hit();
    test_lru_eviction();
    test_fill_from_frame0();
    test_lru_order();
    test_failed_load_empties_victim();
    test_evict_table_clears_hash();
    test_init_keeps_page_bytes();
    test_storage_init_on_garbage();
    test_page0_rejected();
    test_alloc_page();
    test_two_tables_write_to_own_files();
    test_zero_page_refused();
    test_alloc_page_made_in_pool();
    test_state_word();
    test_clear_keeps_latch();

    printf("\nResults: %d/%d passed\n", tests_passed, tests_run);
    cleanup();
    return (tests_passed == tests_run) ? 0 : 1;
}
