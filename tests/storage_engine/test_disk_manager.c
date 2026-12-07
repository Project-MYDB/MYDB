#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

#include "disk_manager.h"

#define TEST_FILE "/tmp/mydb_test_disk.mydb"

/* Simple test runner helpers */
static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

/* Remove leftover test file before each test group */
static void cleanup(void) { unlink(TEST_FILE); }

/* ------------------------------------------------------------------ */

static void test_create_and_open(void)
{
    printf("\n[test_create_and_open]\n");
    cleanup();

    DiskManager dm;

    /* Create a new file */
    CHECK(disk_create(&dm, TEST_FILE) == MYDB_OK, "disk_create succeeds");
    CHECK(dm.num_pages == 1, "num_pages == 1 after create");
    CHECK(dm.fd >= 0, "fd is valid");
    disk_close(&dm);

    /* Open the same file and check the header persisted */
    CHECK(disk_open(&dm, TEST_FILE) == MYDB_OK, "disk_open succeeds");
    CHECK(dm.num_pages == 1, "num_pages == 1 after reopen");

    FileHeader fh;
    disk_read_header(&dm, &fh);
    CHECK(fh.id.magic == MYDB_MAGIC, "magic number matches");
    CHECK(fh.id.version == MYDB_FORMAT_VERSION, "version == MYDB_FORMAT_VERSION");
    CHECK(fh.id.file_type == FILETYPE_RELATION, "file_type == FILETYPE_RELATION");
    CHECK(fh.table_id == 0, "table_id starts at 0 (caller stamps it later)");
    CHECK(fh.flags == 0, "flags start clear (no AUTO_INCREMENT column yet)");

    disk_close(&dm);

    /* Creating the same file again must fail */
    CHECK(disk_create(&dm, TEST_FILE) == MYDB_ERR, "disk_create fails if file exists");
}

static void test_alloc_and_rw(void)
{
    printf("\n[test_alloc_and_rw]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);

    /* Allocate 3 pages */
    uint32_t p1, p2, p3;
    CHECK(disk_alloc_page(&dm, &p1) == MYDB_OK && p1 == 1, "alloc page 1");
    CHECK(disk_alloc_page(&dm, &p2) == MYDB_OK && p2 == 2, "alloc page 2");
    CHECK(disk_alloc_page(&dm, &p3) == MYDB_OK && p3 == 3, "alloc page 3");
    CHECK(dm.num_pages == 4, "num_pages == 4 after 3 allocs");

    /* Write a known pattern to page 2 */
    uint8_t wbuf[PAGE_SIZE];
    memset(wbuf, 0xAB, PAGE_SIZE);
    CHECK(disk_write_page(&dm, 2, wbuf) == MYDB_OK, "write page 2");

    /* Read it back */
    uint8_t rbuf[PAGE_SIZE];
    CHECK(disk_read_page(&dm, 2, rbuf) == MYDB_OK, "read page 2");
    CHECK(memcmp(wbuf, rbuf, PAGE_SIZE) == 0, "read matches write");

    /* Verify page 1 is still zeroed */
    memset(wbuf, 0, PAGE_SIZE);
    CHECK(disk_read_page(&dm, 1, rbuf) == MYDB_OK, "read page 1");
    CHECK(memcmp(wbuf, rbuf, PAGE_SIZE) == 0, "page 1 is zeroed");

    disk_close(&dm);

    /* Reopen and verify num_pages persisted */
    disk_open(&dm, TEST_FILE);
    CHECK(dm.num_pages == 4, "num_pages persists across close/open");
    disk_close(&dm);
}

static void test_header_update(void)
{
    printf("\n[test_header_update]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);

    /* Update the header (e.g., stamp table_id after CREATE TABLE assigns one) */
    FileHeader fh;
    disk_read_header(&dm, &fh);
    fh.table_id = 1;
    fh.flags   |= FILEHDR_FLAG_AUTO_INCREMENT;
    disk_write_header(&dm, &fh);
    disk_close(&dm);

    /* Verify changes persisted */
    disk_open(&dm, TEST_FILE);
    disk_read_header(&dm, &fh);
    CHECK(fh.table_id == 1, "table_id persisted");
    CHECK(fh.flags & FILEHDR_FLAG_AUTO_INCREMENT, "AUTO_INCREMENT flag persisted");
    disk_close(&dm);
}

static void test_out_of_range_read(void)
{
    printf("\n[test_out_of_range_read]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);

    uint8_t buf[PAGE_SIZE];
    /* page 5 does not exist (only page 0 was created) */
    CHECK(disk_read_page(&dm, 5, buf) == MYDB_ERR, "read out-of-range page fails");

    disk_close(&dm);
}

/*
 * Review finding 14: pread_all / pwrite_all go on after a short read or
 * write. A file that ends in the middle of a page gives a short read and
 * then a read of 0 bytes: that must be an error, not an endless loop.
 */
static void test_truncated_page(void)
{
    printf("\n[test_truncated_page]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    uint32_t pno;
    disk_alloc_page(&dm, &pno);

    uint8_t wbuf[PAGE_SIZE], rbuf[PAGE_SIZE];
    for (int i = 0; i < PAGE_SIZE; i++) wbuf[i] = (uint8_t)(i * 7);
    CHECK(disk_write_page(&dm, pno, wbuf) == MYDB_OK, "write a full page");
    CHECK(disk_read_page(&dm, pno, rbuf) == MYDB_OK &&
          memcmp(rbuf, wbuf, PAGE_SIZE) == 0, "read it back whole");

    /* cut the file 100 bytes into the page */
    CHECK(ftruncate(dm.fd, (off_t)pno * PAGE_SIZE + 100) == 0, "truncate mid page");
    CHECK(disk_read_page(&dm, pno, rbuf) == MYDB_ERR, "reading the cut page fails");

    /* writing the page again restores it */
    CHECK(disk_write_page(&dm, pno, wbuf) == MYDB_OK &&
          disk_read_page(&dm, pno, rbuf) == MYDB_OK &&
          memcmp(rbuf, wbuf, PAGE_SIZE) == 0, "write it again, read it whole");

    disk_close(&dm);
}

/*
 * Review finding 17: disk_alloc_page writes only the 4-byte num_pages
 * field of the header (it never reads the header), and moves the count
 * in memory only after its writes succeed.
 */
static void test_alloc_header_count(void)
{
    printf("\n[test_alloc_header_count]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    uint32_t pno;
    CHECK(disk_alloc_page(&dm, &pno) == MYDB_OK && pno == 1, "alloc page 1");

    int real_fd = dm.fd;

    /* read-only fd: every write fails, the count must not move */
    dm.fd = open(TEST_FILE, O_RDONLY);
    CHECK(disk_alloc_page(&dm, &pno) == MYDB_ERR, "alloc on a read-only fd fails");
    CHECK(dm.num_pages == 2, "the failed alloc left the count at 2");
    close(dm.fd);

    /* write-only fd: the header is not read, so the alloc works */
    dm.fd = open(TEST_FILE, O_WRONLY);
    CHECK(disk_alloc_page(&dm, &pno) == MYDB_OK && pno == 2,
          "alloc on a write-only fd gives page 2");
    CHECK(dm.num_pages == 3, "count is 3");
    close(dm.fd);

    dm.fd = real_fd;
    CHECK(disk_alloc_page(&dm, &pno) == MYDB_OK && pno == 3, "next alloc gives page 3");
    disk_close(&dm);

    /* the header on disk holds the count, and the rest of it is intact */
    CHECK(disk_open(&dm, TEST_FILE) == MYDB_OK, "reopen succeeds");
    CHECK(dm.num_pages == 4, "header num_pages == 4 after reopen");
    disk_close(&dm);
}

static void test_destroy(void)
{
    printf("\n[test_destroy]\n");
    cleanup();

    DiskManager dm;
    disk_create(&dm, TEST_FILE);
    disk_close(&dm);

    CHECK(disk_destroy(TEST_FILE) == MYDB_OK, "disk_destroy succeeds");
    /* Trying to open a destroyed file must fail */
    CHECK(disk_open(&dm, TEST_FILE) == MYDB_ERR, "open after destroy fails");
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("=== test_disk_manager ===\n");

    test_create_and_open();
    test_alloc_and_rw();
    test_header_update();
    test_out_of_range_read();
    test_truncated_page();
    test_alloc_header_count();
    test_destroy();

    printf("\nResults: %d/%d passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
