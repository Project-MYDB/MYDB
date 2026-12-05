#include <stdio.h>
#include <string.h>

#include "mydb_hash_table.h"

static int tests_run    = 0;
static int tests_passed = 0;

/* The table's size is set by its owner at init. Most tests use the buffer
 * pool's size (2^13 = 8192 slots), so the slot numbers below are the same
 * as when this was the buffer pool's own page hash. */
#define TEST_BITS   13
#define TEST_SLOTS  (1u << TEST_BITS)

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

/* Fill out[0..n) with page numbers of table_id whose home slot in h is
 * `home`, so they all collide. */
static void colliding_pages(const MydbHashTable *h, int32_t table_id, uint32_t home,
                            uint32_t *out, int n)
{
    int got = 0;
    for (uint32_t p = 1; got < n; p++)
        if (mydb_hash_table_home_slot(h, table_id, p) == home) out[got++] = p;
}

/* Slot index where (table_id, page_no) sits now, or -1. */
static int slot_of(const MydbHashTable *h, int32_t table_id, uint32_t page_no)
{
    for (int i = 0; i < (1 << h->bits); i++)
        if (h->slots[i].id != MYDB_HASH_TABLE_EMPTY_ID &&
            h->slots[i].id == table_id && h->slots[i].number == page_no)
            return i;
    return -1;
}

/* ------------------------------------------------------------------ */

static void test_empty(void)
{
    printf("\n[test_empty]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, TEST_BITS);
    CHECK(mydb_hash_table_find_frame(&h, 1, 5) == MYDB_HASH_TABLE_NONE, "empty table finds nothing");
    mydb_hash_table_remove(&h, 1, 5);
    CHECK(mydb_hash_table_find_frame(&h, 1, 5) == MYDB_HASH_TABLE_NONE, "removing a missing page is a no-op");
    mydb_hash_table_destroy(&h);
}

static void test_add_find(void)
{
    printf("\n[test_add_find]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, TEST_BITS);

    mydb_hash_table_add_frame(&h, 1, 5, 10);
    mydb_hash_table_add_frame(&h, 2, 5, 20);   /* same page_no, other table */
    mydb_hash_table_add_frame(&h, 1, 6, 30);

    CHECK(mydb_hash_table_find_frame(&h, 1, 5) == 10, "table 1 page 5 -> frame 10");
    CHECK(mydb_hash_table_find_frame(&h, 2, 5) == 20, "table 2 page 5 -> frame 20 (table_id counts)");
    CHECK(mydb_hash_table_find_frame(&h, 1, 6) == 30, "table 1 page 6 -> frame 30");
    CHECK(mydb_hash_table_find_frame(&h, 3, 5) == MYDB_HASH_TABLE_NONE, "table 3 page 5 is not there");

    mydb_hash_table_remove(&h, 1, 5);
    CHECK(mydb_hash_table_find_frame(&h, 1, 5) == MYDB_HASH_TABLE_NONE, "removed page is gone");
    CHECK(mydb_hash_table_find_frame(&h, 2, 5) == 20 && mydb_hash_table_find_frame(&h, 1, 6) == 30,
          "other pages still found");
    mydb_hash_table_destroy(&h);
}

static void test_spread(void)
{
    printf("\n[test_spread]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, TEST_BITS);
    /* Consecutive pages must not land in consecutive slots. */
    int adjacent = 0;
    for (uint32_t p = 1; p < 1000; p++) {
        uint32_t a = mydb_hash_table_home_slot(&h, 1, p), b = mydb_hash_table_home_slot(&h, 1, p + 1);
        if (((b - a) & h.mask) <= 1) adjacent++;
    }
    CHECK(adjacent < 10, "consecutive pages do not get consecutive home slots");

    int same = 0;
    for (uint32_t p = 1; p < 1000; p++)
        if (mydb_hash_table_home_slot(&h, 1, p) == mydb_hash_table_home_slot(&h, 2, p)) same++;
    CHECK(same < 10, "same page of two tables rarely shares a home slot");
    mydb_hash_table_destroy(&h);
}

/* Three pages with home slot H sit at H, H+1, H+2. */
static void test_collisions(void)
{
    printf("\n[test_collisions]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, TEST_BITS);
    const uint32_t H = 100;
    uint32_t p[3];
    colliding_pages(&h, 1, H, p, 3);

    for (int i = 0; i < 3; i++) mydb_hash_table_add_frame(&h, 1, p[i], i);
    CHECK(slot_of(&h, 1, p[0]) == H && slot_of(&h, 1, p[1]) == H + 1 &&
          slot_of(&h, 1, p[2]) == H + 2, "colliding pages take the next free slots");
    CHECK(mydb_hash_table_find_frame(&h, 1, p[0]) == 0 && mydb_hash_table_find_frame(&h, 1, p[1]) == 1 &&
          mydb_hash_table_find_frame(&h, 1, p[2]) == 2, "all three found");

    /* Remove the middle one: the last one shifts back into the hole */
    mydb_hash_table_remove(&h, 1, p[1]);
    CHECK(mydb_hash_table_find_frame(&h, 1, p[1]) == MYDB_HASH_TABLE_NONE, "middle page removed");
    CHECK(mydb_hash_table_find_frame(&h, 1, p[2]) == 2, "page after the hole still found");
    CHECK(slot_of(&h, 1, p[2]) == H + 1 && h.slots[H + 2].id == MYDB_HASH_TABLE_EMPTY_ID,
          "backward shift moved it into the hole, no gap left");

    /* Remove the first one: the rest shift back to the home slot */
    mydb_hash_table_remove(&h, 1, p[0]);
    CHECK(mydb_hash_table_find_frame(&h, 1, p[2]) == 2 && slot_of(&h, 1, p[2]) == H,
          "after removing the first, the last sits at the home slot");
    mydb_hash_table_destroy(&h);
}

/* An entry whose home slot is after the hole must not move back into it:
 * a lookup for it starts at its home and would never see the hole. */
static void test_shift_keeps_own_home(void)
{
    printf("\n[test_shift_keeps_own_home]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, TEST_BITS);
    const uint32_t H = 200;
    uint32_t a, b;
    colliding_pages(&h, 1, H, &a, 1);
    colliding_pages(&h, 1, H + 1, &b, 1);

    mydb_hash_table_add_frame(&h, 1, a, 1);   /* slot H   */
    mydb_hash_table_add_frame(&h, 1, b, 2);   /* slot H+1, its own home */
    mydb_hash_table_remove(&h, 1, a);

    CHECK(slot_of(&h, 1, b) == H + 1, "entry at its own home slot stays put");
    CHECK(mydb_hash_table_find_frame(&h, 1, b) == 2, "and is still found");
    mydb_hash_table_destroy(&h);
}

/* Collisions at the last slot wrap around to slot 0. */
static void test_wraparound(void)
{
    printf("\n[test_wraparound]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, TEST_BITS);
    const uint32_t H = TEST_SLOTS - 1;
    uint32_t p[3];
    colliding_pages(&h, 1, H, p, 3);

    for (int i = 0; i < 3; i++) mydb_hash_table_add_frame(&h, 1, p[i], i);
    CHECK(slot_of(&h, 1, p[1]) == 0 && slot_of(&h, 1, p[2]) == 1,
          "entries after the last slot wrap to slots 0 and 1");

    mydb_hash_table_remove(&h, 1, p[0]);
    CHECK(mydb_hash_table_find_frame(&h, 1, p[1]) == 1 && mydb_hash_table_find_frame(&h, 1, p[2]) == 2,
          "after removing the one at the last slot, the wrapped ones are found");
    CHECK(slot_of(&h, 1, p[1]) == (int)H && slot_of(&h, 1, p[2]) == 0,
          "they shifted back across the wrap");
    mydb_hash_table_destroy(&h);
}

/* Random adds and removes up to a full pool, checked against a plain
 * array of what should be there. */
#define REF_TABLES 4
#define REF_PAGES  3000
static void test_random_against_reference(void)
{
    printf("\n[test_random_against_reference]\n");
    MydbHashTable h;
    static int ref[REF_TABLES][REF_PAGES];   /* frame, or -1 */
    mydb_hash_table_init(&h, TEST_BITS);
    for (int t = 0; t < REF_TABLES; t++)
        for (int p = 0; p < REF_PAGES; p++) ref[t][p] = -1;

    uint64_t rng = 12345;
    int count = 0, wrong = 0, max_count = 0;
    for (int step = 0; step < 300000; step++) {
        rng = rng * 6364136223846793005ull + 1442695040888963407ull;
        int t = (int)((rng >> 33) % REF_TABLES);   /* ref row; the id is t + 1 */
        int p = (int)((rng >> 40) % REF_PAGES);

        if (ref[t][p] >= 0) {
            mydb_hash_table_remove(&h, t + 1, (uint32_t)p);
            ref[t][p] = -1;
            count--;
        } else if (count < BUFFER_POOL_SIZE) {
            int frame = step % BUFFER_POOL_SIZE;
            mydb_hash_table_add_frame(&h, t + 1, (uint32_t)p, frame);
            ref[t][p] = frame;
            count++;
            if (count > max_count) max_count = count;
        }

        if (step % 1000 == 0) {
            for (int tt = 0; tt < REF_TABLES; tt++)
                for (int pp = 0; pp < REF_PAGES; pp++) {
                    int want = ref[tt][pp] >= 0 ? ref[tt][pp] : MYDB_HASH_TABLE_NONE;
                    if (mydb_hash_table_find_frame(&h, tt + 1, (uint32_t)pp) != want) wrong++;
                }
        }
    }
    printf("  (peak %d entries of %d slots)\n", max_count, TEST_SLOTS);
    CHECK(max_count == BUFFER_POOL_SIZE, "the table reached a full pool's worth of entries");
    CHECK(wrong == 0, "every lookup matched the reference after 300000 adds/removes");
    mydb_hash_table_destroy(&h);
}

/* init allocates 2^bits slots, all empty; bad sizes fail; destroy frees
 * and is safe twice. */
static void test_init_destroy(void)
{
    printf("\n[test_init_destroy]\n");
    MydbHashTable h;
    CHECK(mydb_hash_table_init(&h, 0) == MYDB_ERR && h.slots == NULL,
          "bits 0 fails and allocates nothing");
    CHECK(mydb_hash_table_init(&h, MYDB_HASH_TABLE_MAX_BITS + 1) == MYDB_ERR &&
          h.slots == NULL, "bits above the max fails");
    mydb_hash_table_destroy(&h);   /* safe after a failed init */

    CHECK(mydb_hash_table_init(&h, 4) == MYDB_OK && h.slots != NULL &&
          h.bits == 4 && h.mask == 15, "bits 4: 16 slots, mask 15");
    int empty = 1;
    for (int i = 0; i < 16; i++)
        if (h.slots[i].id != MYDB_HASH_TABLE_EMPTY_ID) empty = 0;
    CHECK(empty, "every slot starts empty");
    CHECK(((uintptr_t)h.slots % 16) == 0, "slots are 16-byte aligned");

    mydb_hash_table_destroy(&h);
    CHECK(h.slots == NULL && h.bits == 0, "destroy frees the slots");
    mydb_hash_table_destroy(&h);   /* second destroy is a no-op */
    CHECK(h.slots == NULL, "destroy twice is safe");
}

/* id 0 marks an empty slot: it is never stored, a lookup for it finds
 * nothing, removing it does nothing. Any frame value works, 0 included. */
static void test_id_zero_is_empty(void)
{
    printf("\n[test_id_zero_is_empty]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, 6);
    CHECK(mydb_hash_table_find_frame(&h, 0, 0) == MYDB_HASH_TABLE_NONE &&
          mydb_hash_table_find_frame(&h, 0, 5) == MYDB_HASH_TABLE_NONE,
          "id 0 is never found in an empty table");

    mydb_hash_table_add_frame(&h, 1, 0, 0);    /* frame 0 */
    mydb_hash_table_add_frame(&h, 2, 7, 0);    /* frame 0 again, other key */
    CHECK(mydb_hash_table_find_frame(&h, 1, 0) == 0 &&
          mydb_hash_table_find_frame(&h, 2, 7) == 0, "frame 0 is a normal value");
    CHECK(mydb_hash_table_find_frame(&h, 0, 0) == MYDB_HASH_TABLE_NONE,
          "id 0 is still not found with entries present");

    mydb_hash_table_remove(&h, 0, 0);          /* no-op */
    CHECK(mydb_hash_table_find_frame(&h, 1, 0) == 0 &&
          mydb_hash_table_find_frame(&h, 2, 7) == 0, "removing id 0 changes nothing");

    mydb_hash_table_remove(&h, 1, 0);
    int empty = 0;
    for (int i = 0; i < 64; i++)
        if (h.slots[i].id == MYDB_HASH_TABLE_EMPTY_ID) empty++;
    CHECK(empty == 63 && mydb_hash_table_find_frame(&h, 2, 7) == 0,
          "a removed slot is empty again (id 0)");
    mydb_hash_table_destroy(&h);
}

/* Pointer values (the open-table cache: (table_id, 0) -> DiskManager*).
 * Keys that collide, a removal that shifts the others back, and "not
 * found" as NULL. */
static void test_pointers(void)
{
    printf("\n[test_pointers]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, 6);
    int obj[40];

    CHECK(mydb_hash_table_find_ptr(&h, 1, 0) == NULL, "empty table: NULL");
    for (int t = 1; t <= 32; t++)                  /* half full */
        mydb_hash_table_add_ptr(&h, t, 0, &obj[t]);
    int ok = 1;
    for (int t = 1; t <= 32; t++)
        if (mydb_hash_table_find_ptr(&h, t, 0) != &obj[t]) ok = 0;
    CHECK(ok, "every pointer found");
    CHECK(mydb_hash_table_find_ptr(&h, 33, 0) == NULL &&
          mydb_hash_table_find_ptr(&h, 1, 1) == NULL, "missing keys: NULL");

    for (int t = 1; t <= 32; t += 2) mydb_hash_table_remove(&h, t, 0);
    ok = 1;
    for (int t = 1; t <= 32; t++) {
        void *want = (t % 2) ? NULL : (void *)&obj[t];
        if (mydb_hash_table_find_ptr(&h, t, 0) != want) ok = 0;
    }
    CHECK(ok, "after removing the odd ids: odd gone, even still found");
    mydb_hash_table_destroy(&h);
}

/* A small table (the size another owner might pick): 64 slots, filled to
 * half, then emptied, every lookup right along the way. */
static void test_small_table(void)
{
    printf("\n[test_small_table]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, 6);
    uint32_t home_max = 0;
    for (uint32_t p = 1; p <= 1000; p++) {
        uint32_t home = mydb_hash_table_home_slot(&h, 7, p);
        if (home > home_max) home_max = home;
    }
    CHECK(home_max < 64, "home slots stay inside the 64 slots");

    for (int i = 0; i < 32; i++) mydb_hash_table_add_frame(&h, i + 1, 0, i);
    int ok = 1;
    for (int i = 0; i < 32; i++)
        if (mydb_hash_table_find_frame(&h, i + 1, 0) != i) ok = 0;
    CHECK(ok, "32 keys (id, 0) in 64 slots: all found");
    CHECK(mydb_hash_table_find_frame(&h, 99, 0) == MYDB_HASH_TABLE_NONE,
          "a missing key is not found");

    for (int i = 0; i < 32; i += 2) mydb_hash_table_remove(&h, i + 1, 0);
    ok = 1;
    for (int i = 0; i < 32; i++) {
        int want = (i % 2 == 0) ? MYDB_HASH_TABLE_NONE : i;
        if (mydb_hash_table_find_frame(&h, i + 1, 0) != want) ok = 0;
    }
    CHECK(ok, "after removing every other key, the rest are still found");
    mydb_hash_table_destroy(&h);
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("=== test_mydb_hash_table ===\n");

    test_init_destroy();
    test_small_table();
    test_id_zero_is_empty();
    test_pointers();
    test_empty();
    test_add_find();
    test_spread();
    test_collisions();
    test_shift_keeps_own_home();
    test_wraparound();
    test_random_against_reference();

    printf("\nResults: %d/%d passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
