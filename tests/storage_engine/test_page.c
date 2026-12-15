#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <stdint.h>

#include "page.h"

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

/* Shared page buffer used across tests */
static uint8_t pg[PAGE_SIZE];

/* ------------------------------------------------------------------ */

static void test_init(void)
{
    printf("\n[test_init]\n");

    CHECK(page_init(pg, 7, PAGE_TYPE_DATA) == MYDB_OK, "page_init succeeds");

    PageHeader hdr;
    page_read_header(pg, &hdr);
    CHECK(hdr.page_no        == 7,                 "page_no set correctly");
    CHECK(hdr.page_type      == PAGE_TYPE_DATA,    "page_type set correctly");
    CHECK(hdr.prev_page      == INVALID_PAGE,      "prev_page is INVALID_PAGE");
    CHECK(hdr.next_page      == INVALID_PAGE,      "next_page is INVALID_PAGE");
    CHECK(hdr.num_records    == 0,                 "num_records == 0");
    CHECK(hdr.free_offset    == USER_RECORDS_OFFSET, "free_offset == 64");
    CHECK(hdr.num_dir_slots  == 0,                 "num_dir_slots == 0");

    /* Infimum should point to Supremum initially */
    RecordHeader inf, sup;
    rec_hdr_decode(pg + INFIMUM_OFFSET, &inf);
    rec_hdr_decode(pg + SUPREMUM_OFFSET, &sup);
    CHECK(inf.next_offset == SUPREMUM_DATA, "infimum->next points to supremum data");
    CHECK(sup.next_offset == 0,             "supremum->next is 0 (end of chain)");
}

static void test_insert_and_get(void)
{
    printf("\n[test_insert_and_get]\n");
    page_init(pg, 1, PAGE_TYPE_DATA);

    /* Insert a 10-byte record at slot 0 */
    uint8_t rec1[10] = {
        0x00, 0x04,        /* key_len = 4 */
        0xAA, 0xAA, 0xAA, 0xAA,
        0x00, 0x02,        /* value_len = 2 */
        0xBB, 0xBB
    };
    CHECK(page_insert_record(pg, rec1, 10, 0) == MYDB_OK,
          "insert record 1 succeeds");

    PageHeader hdr;
    page_read_header(pg, &hdr);
    CHECK(hdr.num_records   == 1,  "num_records == 1");
    CHECK(hdr.num_dir_slots == 1,  "num_dir_slots == 1");
    CHECK(hdr.free_offset   == USER_RECORDS_OFFSET + RECORD_HEADER_SIZE + 10,
          "free_offset advanced correctly");

    /* Read it back */
    uint16_t doff, dsz;
    CHECK(page_get_record(pg, 0, &doff, &dsz) == MYDB_OK, "get record 1");
    printf("record size: %u", dsz);
    CHECK(dsz == 10, "record 1 size == 10");
    CHECK(memcmp(pg + doff, rec1, 10) == 0, "record 1 data matches");

    /* Insert a second record by appending at slot 1 */
    uint8_t rec2[20] = {
        0x00, 0x08,                    /* key_len = 8 */
        0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC,        /* 8 key bytes */

        0x00, 0x08,                    /* value_len = 8 */
        0xDD, 0xDD, 0xDD, 0xDD,
        0xDD, 0xDD, 0xDD, 0xDD         /* 8 value bytes */
    };
    CHECK(page_insert_record(pg, rec2, 20, 1) == MYDB_OK,
          "insert record 2 succeeds");

    uint16_t doff2, dsz2;
    CHECK(page_get_record(pg, 1, &doff2, &dsz2) == MYDB_OK, "get record 2");
    CHECK(dsz2 == 20, "record 2 size == 20");
    CHECK(memcmp(pg + doff2, rec2, 20) == 0, "record 2 data matches");
}

static void test_delete(void)
{
    printf("\n[test_delete]\n");
    page_init(pg, 1, PAGE_TYPE_DATA);

    uint8_t rec[8];
    memset(rec, 0xCC, 8);
    page_insert_record(pg, rec, 8, 0);

    CHECK(page_delete_record(pg, 0) == MYDB_OK, "delete record succeeds");

    PageHeader hdr;
    page_read_header(pg, &hdr);
    CHECK(hdr.num_records   == 0, "num_records == 0 after delete");
    CHECK(hdr.num_dir_slots == 0, "num_dir_slots == 0 after delete");

    /* Slot 0 no longer references a record */
    uint16_t doff, dsz;
    CHECK(page_get_record(pg, 0, &doff, &dsz) == MYDB_ERR_NOT_FOUND,
          "get on now-empty directory returns NOT_FOUND");

    /* Deleting again must fail (directory is empty) */
    CHECK(page_delete_record(pg, 0) == MYDB_ERR_NOT_FOUND, "delete on empty fails");
}

static void test_compact(void)
{
    printf("\n[test_compact]\n");
    page_init(pg, 1, PAGE_TYPE_DATA);

    /* Insert 3 records, appending each */
    uint8_t r[3][8];
    uint16_t doff, dzs;

    for (int i = 0; i < 3; i++) {
        r[i][0] = 0x00;      /* key_len high byte */
        r[i][1] = 0x02;      /* key_len = 2 */

        /* Two key bytes with unique values per record */
        r[i][2] = (uint8_t)(0x10 + i);
        r[i][3] = (uint8_t)(0x10 + i);

        r[i][4] = 0x00;      /* value_len high byte */
        r[i][5] = 0x02;      /* value_len = 2 */

        /* Two value bytes with unique values per record */
        r[i][6] = (uint8_t)(0x20 + i);
        r[i][7] = (uint8_t)(0x20 + i);

        page_insert_record(pg, r[i], sizeof(r[i]), (uint16_t)i);

    }

    /* Delete the middle one (slot 1) — slot 2 shifts down to slot 1 */
    page_delete_record(pg, 1);

    uint16_t free_before = page_free_space(pg);

    /* Compact */
    CHECK(page_compact(pg) == MYDB_OK, "page_compact succeeds");

    PageHeader hdr_after;
    page_read_header(pg, &hdr_after);
    uint16_t free_after = page_free_space(pg);

    CHECK(hdr_after.num_records == 2, "num_records == 2 after compact");
    CHECK(free_after > free_before,   "free space increased after compact");

    /* Remaining records (slot 0 and 1 in the new page) should hold r[0] and r[2] */
    uint16_t doff0, dsz0, doff2, dsz2;
    CHECK(page_get_record(pg, 0, &doff0, &dsz0) == MYDB_OK, "slot 0 live after compact");
    CHECK(page_get_record(pg, 1, &doff2, &dsz2) == MYDB_OK, "slot 1 live after compact");
    CHECK(dsz0 == 8 && memcmp(pg + doff0, r[0], 8) == 0, "slot 0 data is r[0]");
    CHECK(dsz2 == 8 && memcmp(pg + doff2, r[2], 8) == 0, "slot 1 data is r[2]");
}

static void test_full_page(void)
{
    printf("\n[test_full_page]\n");
    page_init(pg, 1, PAGE_TYPE_DATA);

    /* Valid clustered-leaf record of exactly 50 bytes:
     *
     * [key_len:2B][key_bytes][value_len:2B][value_bytes]
     *
     * Choose:
     *   key_len   = 20
     *   value_len = 26
     *
     * Total size:
     *   2 + 20 + 2 + 26 = 50 bytes
     */

    uint8_t rec[50];

    /* key_len = 20 */
    rec[0] = 0x00;
    rec[1] = 0x14;   /* 20 */

    /* 20 key bytes */
    memset(&rec[2], 0x55, 20);

    /* value_len = 26 */
    rec[22] = 0x00;
    rec[23] = 0x1A;  /* 26 */

    /* 26 value bytes */
    memset(&rec[24], 0x66, 26);

    uint16_t count = 0;

    while (page_insert_record(pg, rec, sizeof(rec), count) == MYDB_OK) {
        count++;
    }

    CHECK(count > 0, "inserted at least one record before full");

    /* The next insert must fail with FULL */
    CHECK(page_insert_record(pg, rec, sizeof(rec), count) == MYDB_ERR_FULL,
          "insert into full page returns MYDB_ERR_FULL");

    printf("  INFO: filled page with %u records of %zu bytes each\n",
           count, sizeof(rec));

}

static void test_checksum(void)
{
    printf("\n[test_checksum]\n");
    page_init(pg, 3, PAGE_TYPE_DATA);

    page_set_checksum(pg);
    CHECK(page_verify_checksum(pg) == MYDB_OK, "checksum valid after set");

    /* Corrupt one byte in the middle of the page */
    pg[1000] ^= 0xFF;
    CHECK(page_verify_checksum(pg) == MYDB_ERR, "checksum detects corruption");
}

/* The checksum bytes (0..3 and the trailer copy) belong to
 * page_set_checksum alone: the buffer pool writes them while other
 * threads may hold the page in S and read its header
 * (BP_LATCH_IMPLEMENTATION.pdf, section 16). */
static void test_header_leaves_checksum(void)
{
    printf("\n[test_header_leaves_checksum]\n");
    page_init(pg, 4, PAGE_TYPE_DATA);
    page_set_checksum(pg);
    uint8_t head[4], tail[4];
    memcpy(head, pg, 4);
    memcpy(tail, pg + PAGE_SIZE - PAGE_TRAILER_SIZE, 4);

    PageHeader h;
    page_read_header(pg, &h);
    h.next_page = 77;
    page_write_header(pg, &h);
    CHECK(memcmp(pg, head, 4) == 0 && memcmp(pg + PAGE_SIZE - PAGE_TRAILER_SIZE, tail, 4) == 0,
          "page_write_header leaves the checksum bytes as they were");
    page_read_header(pg, &h);
    CHECK(h.next_page == 77 && h.page_no == 4, "the other header fields still round-trip");
    CHECK(page_verify_checksum(pg) == MYDB_ERR,
          "the old checksum no longer matches: only page_set_checksum updates it");
    page_set_checksum(pg);
    CHECK(page_verify_checksum(pg) == MYDB_OK, "and page_set_checksum makes it valid again");
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("=== test_page ===\n");

    test_init();
    test_insert_and_get();
    test_delete();
    test_compact();
    test_full_page();
    test_checksum();
    test_header_leaves_checksum();

    printf("\nResults: %d/%d passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
