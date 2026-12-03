#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <assert.h>
#include <stdlib.h>
#include <stdint.h>

#include "buffer_pool.h"
#include "page.h"
#include "storage.h"

#define TEST_FILE "/tmp/mydb_test_bp.mydb"
#define TABLE_ID  1   /* ids start at 1; 0 marks an empty hash slot */

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

static void cleanup(void) { unlink(TEST_FILE); }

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
    disk_alloc_page(&dm, &pno); /* page 1 */
    uint8_t wbuf[PAGE_SIZE];
    page_init(wbuf, pno, PAGE_TYPE_DATA);
    /* Stamp a recognisable pattern into the user-record region */
    memset(wbuf + USER_RECORDS_OFFSET, 0xAB, 256);
    page_set_checksum(wbuf);
    disk_write_page(&dm, pno, wbuf);

    static BufferPool bp;
    bp_init(&bp);

    /* Fetch the page — should load from disk */
    uint8_t *page = bp_fetch_page(&bp, &dm, TABLE_ID, pno);
    CHECK(page != NULL, "bp_fetch_page returns non-NULL");
    CHECK(memcmp(page, wbuf, PAGE_SIZE) == 0, "fetched data matches disk");

    /* Unpin without marking dirty */
    CHECK(bp_unpin_page(&bp, TABLE_ID, pno, 0) == MYDB_OK, "unpin succeeds");

    disk_close(&dm);
    bp_destroy(&bp);
}

static void test_dirty_flush(void)
{
    printf("\n[test_dirty_flush]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    uint32_t pno;
    disk_alloc_page(&dm, &pno);

    static BufferPool bp;
    bp_init(&bp);

    /* Fetch, init as a valid page, modify the body, unpin as dirty */
    uint8_t *page = bp_fetch_page(&bp, &dm, TABLE_ID, pno);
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
    bp_destroy(&bp);
}

static void test_cache_hit(void)
{
    printf("\n[test_cache_hit]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    uint32_t pno;
    disk_alloc_page(&dm, &pno);

    static BufferPool bp;
    bp_init(&bp);

    uint8_t *p1 = bp_fetch_page(&bp, &dm, TABLE_ID, pno);
    memset(p1, 0x77, PAGE_SIZE);
    bp_unpin_page(&bp, TABLE_ID, pno, 0);

    /* Fetch the same page again — must return the same frame pointer */
    uint8_t *p2 = bp_fetch_page(&bp, &dm, TABLE_ID, pno);
    CHECK(p1 == p2, "second fetch returns same frame (cache hit)");
    bp_unpin_page(&bp, TABLE_ID, pno, 0);

    disk_close(&dm);
    bp_destroy(&bp);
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
        disk_alloc_page(&dm, &pno);
    }

    static BufferPool bp;
    bp_init(&bp);

    /* Fill all 64 frames by fetching pages 1..64 and immediately unpinning */
    for (int i = 1; i <= BUFFER_POOL_SIZE; i++) {
        uint8_t *p = bp_fetch_page(&bp, &dm, TABLE_ID, (uint32_t)i);
        CHECK(p != NULL, "fetch succeeds while frames available");
        bp_unpin_page(&bp, TABLE_ID, (uint32_t)i, 0);
    }

    /* Fetching one more page (65) should evict the LRU frame (page 1) */
    uint8_t *p65 = bp_fetch_page(&bp, &dm, TABLE_ID, BUFFER_POOL_SIZE + 1);
    CHECK(p65 != NULL, "fetch page 65 succeeds via LRU eviction");
    bp_unpin_page(&bp, TABLE_ID, BUFFER_POOL_SIZE + 1, 0);

    disk_close(&dm);
    bp_destroy(&bp);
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
        disk_alloc_page(&dm, &pno); /* pages 1, 2, 3 */
    }

    static BufferPool bp;
    bp_init(&bp);

    /* Fetch pages 1..3; each one must land in the next frame from 0 */
    for (int i = 0; i < 3; i++) {
        uint32_t pno = (uint32_t)(i + 1);
        uint8_t *p = bp_fetch_page(&bp, &dm, TABLE_ID, pno);
        CHECK(p == bp.pages[i], "page lands in the next frame from frame 0");
        bp_unpin_page(&bp, TABLE_ID, pno, 0);
    }

    disk_close(&dm);
    bp_destroy(&bp);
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
        disk_alloc_page(&dm, &pno);   /* pages 1 .. N+2 */
    }

    static BufferPool bp;
    bp_init(&bp);

    /* Fill the pool: page i+1 lands in frame i; LRU tail is page 1 */
    for (int i = 1; i <= BUFFER_POOL_SIZE; i++) {
        bp_fetch_page(&bp, &dm, TABLE_ID, (uint32_t)i);
        bp_unpin_page(&bp, TABLE_ID, (uint32_t)i, 0);
    }

    /* Hit on page 1 moves it to MRU, so page 2 (frame 1) is now LRU */
    uint8_t *p1 = bp_fetch_page(&bp, &dm, TABLE_ID, 1);
    CHECK(p1 == bp.pages[0], "hit on page 1 returns frame 0");
    bp_unpin_page(&bp, TABLE_ID, 1, 0);

    /* Pin page 2, so the next miss must skip it and evict page 3 (frame 2) */
    bp_fetch_page(&bp, &dm, TABLE_ID, 2);
    uint8_t *pn1 = bp_fetch_page(&bp, &dm, TABLE_ID, BUFFER_POOL_SIZE + 1);
    CHECK(pn1 == bp.pages[2], "miss skips pinned page 2 and evicts page 3");
    bp_unpin_page(&bp, TABLE_ID, BUFFER_POOL_SIZE + 1, 0);
    bp_unpin_page(&bp, TABLE_ID, 2, 0);

    /* Page 1 was touched, so it survived; page 3 was evicted */
    CHECK(bp_fetch_page(&bp, &dm, TABLE_ID, 1) == bp.pages[0],
          "recently used page 1 is still cached");
    bp_unpin_page(&bp, TABLE_ID, 1, 0);

    /* Page 2 was touched by the pinned fetch, so the LRU page is now page 4
     * (frame 3) */
    uint8_t *pn2 = bp_fetch_page(&bp, &dm, TABLE_ID, BUFFER_POOL_SIZE + 2);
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
    bp_destroy(&bp);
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
        disk_alloc_page(&dm, &pno);   /* pages 1 .. N+1, zeroed */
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
    bp_init(&bp);

    /* Fill the pool: page 1 in frame 0 is the LRU victim */
    for (int i = 1; i <= BUFFER_POOL_SIZE; i++) {
        bp_fetch_page(&bp, &dm, TABLE_ID, (uint32_t)i);
        bp_unpin_page(&bp, TABLE_ID, (uint32_t)i, 0);
    }

    CHECK(bp_fetch_page(&bp, &dm, TABLE_ID, bad) == NULL,
          "fetch of the corrupt page fails");
    CHECK(bp.keys[0].is_valid == 0 && bp.num_valid == BUFFER_POOL_SIZE - 1,
          "the victim frame is left empty");

    uint8_t *p1 = bp_fetch_page(&bp, &dm, TABLE_ID, 1);
    PageHeader ph;
    if (p1) page_read_header(p1, &ph);
    CHECK(p1 != NULL && ph.page_no == 1,
          "page 1 is read again from disk, not served from the stale frame");
    bp_unpin_page(&bp, TABLE_ID, 1, 0);

    disk_close(&dm);
    bp_destroy(&bp);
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
    disk_alloc_page(&dm, &pno);   /* page 1 */

    static BufferPool bp;
    bp_init(&bp);

    bp_fetch_page(&bp, &dm, 7, 1);
    bp_unpin_page(&bp, 7, 1, 0);
    CHECK(bp_evict_table(&bp, 7) == MYDB_OK && bp.num_valid == 0,
          "evict table empties its frame");
    CHECK(bp_unpin_page(&bp, 7, 1, 0) == MYDB_ERR,
          "the evicted page is no longer found");

    disk_close(&dm);
    bp_destroy(&bp);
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
    CHECK(se->initialized == 1 && se->num_open == 0 &&
          se->last_written_dm == NULL, "engine fields are set");

    int keys_clear = 1;
    for (int i = 0; i < BUFFER_POOL_SIZE; i++)
        if (se->bp.keys[i].is_valid || se->bp.keys[i].is_dirty) keys_clear = 0;
    CHECK(keys_clear && se->bp.num_valid == 0, "buffer pool keys are cleared");
    CHECK(se->bp.lru.head == BUFFER_POOL_SIZE - 1 && se->bp.lru.tail == 0,
          "LRU list is set up");
    CHECK((uintptr_t)se->bp.pages[0] % BP_PAGE_ALIGN == 0 &&
          (uintptr_t)se->bp.pages[1] % BP_PAGE_ALIGN == 0,
          "page bytes start on a 4 KB OS page boundary");

    storage_shutdown(se);
    free(se);
}

/* bp_init clears the keys but leaves the page bytes alone (T-015). */
static void test_init_keeps_page_bytes(void)
{
    printf("\n[test_init_keeps_page_bytes]\n");

    static BufferPool bp;
    memset(bp.pages[0], 0xAA, PAGE_SIZE);
    memset(bp.pages[BUFFER_POOL_SIZE - 1], 0xAA, PAGE_SIZE);
    bp.keys[0].is_valid = 1;

    bp_init(&bp);

    CHECK(bp.keys[0].is_valid == 0, "bp_init clears the frame keys");
    CHECK(bp.pages[0][0] == 0xAA && bp.pages[0][PAGE_SIZE - 1] == 0xAA &&
          bp.pages[BUFFER_POOL_SIZE - 1][0] == 0xAA,
          "bp_init leaves the page bytes untouched");
    bp_destroy(&bp);
}

static void test_page0_rejected(void)
{
    printf("\n[test_page0_rejected]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);

    static BufferPool bp;
    bp_init(&bp);

    /* page 0 must never go through the buffer pool */
    CHECK(bp_fetch_page(&bp, &dm, TABLE_ID, 0) == NULL,
          "bp_fetch_page(page 0) returns NULL");

    disk_close(&dm);
    bp_destroy(&bp);
}

static void test_alloc_page(void)
{
    printf("\n[test_alloc_page]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);

    static BufferPool bp;
    bp_init(&bp);

    uint32_t new_pno;
    uint8_t *p = bp_alloc_page(&bp, &dm, TABLE_ID, &new_pno);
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
    bp_destroy(&bp);
}

/* ------------------------------------------------------------------ */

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

    printf("\nResults: %d/%d passed\n", tests_passed, tests_run);
    cleanup();
    return (tests_passed == tests_run) ? 0 : 1;
}
