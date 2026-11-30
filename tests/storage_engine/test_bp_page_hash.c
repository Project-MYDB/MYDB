#include <stdio.h>
#include <string.h>

#include "bp_page_hash.h"

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

/* Fill out[0..n) with page numbers of table_id whose home slot is `home`,
 * so they all collide. */
static void colliding_pages(int32_t table_id, uint32_t home, uint32_t *out, int n)
{
    int got = 0;
    for (uint32_t p = 1; got < n; p++)
        if (bp_page_hash_home_slot(table_id, p) == home) out[got++] = p;
}

/* Slot index where (table_id, page_no) sits now, or -1. */
static int slot_of(const BPPageHash *h, int32_t table_id, uint32_t page_no)
{
    for (int i = 0; i < BP_PAGE_HASH_SLOTS; i++)
        if (h->slots[i].frame != BP_PAGE_HASH_NONE &&
            h->slots[i].table_id == table_id && h->slots[i].page_no == page_no)
            return i;
    return -1;
}

/* ------------------------------------------------------------------ */

static void test_empty(void)
{
    printf("\n[test_empty]\n");
    static BPPageHash h;
    bp_page_hash_init(&h);
    CHECK(bp_page_hash_find(&h, 1, 5) == BP_PAGE_HASH_NONE, "empty table finds nothing");
    bp_page_hash_remove(&h, 1, 5);
    CHECK(bp_page_hash_find(&h, 1, 5) == BP_PAGE_HASH_NONE, "removing a missing page is a no-op");
}

static void test_add_find(void)
{
    printf("\n[test_add_find]\n");
    static BPPageHash h;
    bp_page_hash_init(&h);

    bp_page_hash_add(&h, 1, 5, 10);
    bp_page_hash_add(&h, 2, 5, 20);   /* same page_no, other table */
    bp_page_hash_add(&h, 1, 6, 30);

    CHECK(bp_page_hash_find(&h, 1, 5) == 10, "table 1 page 5 -> frame 10");
    CHECK(bp_page_hash_find(&h, 2, 5) == 20, "table 2 page 5 -> frame 20 (table_id counts)");
    CHECK(bp_page_hash_find(&h, 1, 6) == 30, "table 1 page 6 -> frame 30");
    CHECK(bp_page_hash_find(&h, 3, 5) == BP_PAGE_HASH_NONE, "table 3 page 5 is not there");

    bp_page_hash_remove(&h, 1, 5);
    CHECK(bp_page_hash_find(&h, 1, 5) == BP_PAGE_HASH_NONE, "removed page is gone");
    CHECK(bp_page_hash_find(&h, 2, 5) == 20 && bp_page_hash_find(&h, 1, 6) == 30,
          "other pages still found");
}

static void test_spread(void)
{
    printf("\n[test_spread]\n");
    /* Consecutive pages must not land in consecutive slots. */
    int adjacent = 0;
    for (uint32_t p = 1; p < 1000; p++) {
        uint32_t a = bp_page_hash_home_slot(1, p), b = bp_page_hash_home_slot(1, p + 1);
        if (((b - a) & BP_PAGE_HASH_MASK) <= 1) adjacent++;
    }
    CHECK(adjacent < 10, "consecutive pages do not get consecutive home slots");

    int same = 0;
    for (uint32_t p = 1; p < 1000; p++)
        if (bp_page_hash_home_slot(1, p) == bp_page_hash_home_slot(2, p)) same++;
    CHECK(same < 10, "same page of two tables rarely shares a home slot");
}

/* Three pages with home slot H sit at H, H+1, H+2. */
static void test_collisions(void)
{
    printf("\n[test_collisions]\n");
    static BPPageHash h;
    bp_page_hash_init(&h);
    const uint32_t H = 100;
    uint32_t p[3];
    colliding_pages(1, H, p, 3);

    for (int i = 0; i < 3; i++) bp_page_hash_add(&h, 1, p[i], i);
    CHECK(slot_of(&h, 1, p[0]) == H && slot_of(&h, 1, p[1]) == H + 1 &&
          slot_of(&h, 1, p[2]) == H + 2, "colliding pages take the next free slots");
    CHECK(bp_page_hash_find(&h, 1, p[0]) == 0 && bp_page_hash_find(&h, 1, p[1]) == 1 &&
          bp_page_hash_find(&h, 1, p[2]) == 2, "all three found");

    /* Remove the middle one: the last one shifts back into the hole */
    bp_page_hash_remove(&h, 1, p[1]);
    CHECK(bp_page_hash_find(&h, 1, p[1]) == BP_PAGE_HASH_NONE, "middle page removed");
    CHECK(bp_page_hash_find(&h, 1, p[2]) == 2, "page after the hole still found");
    CHECK(slot_of(&h, 1, p[2]) == H + 1 && h.slots[H + 2].frame == BP_PAGE_HASH_NONE,
          "backward shift moved it into the hole, no gap left");

    /* Remove the first one: the rest shift back to the home slot */
    bp_page_hash_remove(&h, 1, p[0]);
    CHECK(bp_page_hash_find(&h, 1, p[2]) == 2 && slot_of(&h, 1, p[2]) == H,
          "after removing the first, the last sits at the home slot");
}

/* An entry whose home slot is after the hole must not move back into it:
 * a lookup for it starts at its home and would never see the hole. */
static void test_shift_keeps_own_home(void)
{
    printf("\n[test_shift_keeps_own_home]\n");
    static BPPageHash h;
    bp_page_hash_init(&h);
    const uint32_t H = 200;
    uint32_t a, b;
    colliding_pages(1, H, &a, 1);
    colliding_pages(1, H + 1, &b, 1);

    bp_page_hash_add(&h, 1, a, 1);   /* slot H   */
    bp_page_hash_add(&h, 1, b, 2);   /* slot H+1, its own home */
    bp_page_hash_remove(&h, 1, a);

    CHECK(slot_of(&h, 1, b) == H + 1, "entry at its own home slot stays put");
    CHECK(bp_page_hash_find(&h, 1, b) == 2, "and is still found");
}

/* Collisions at the last slot wrap around to slot 0. */
static void test_wraparound(void)
{
    printf("\n[test_wraparound]\n");
    static BPPageHash h;
    bp_page_hash_init(&h);
    const uint32_t H = BP_PAGE_HASH_SLOTS - 1;
    uint32_t p[3];
    colliding_pages(1, H, p, 3);

    for (int i = 0; i < 3; i++) bp_page_hash_add(&h, 1, p[i], i);
    CHECK(slot_of(&h, 1, p[1]) == 0 && slot_of(&h, 1, p[2]) == 1,
          "entries after the last slot wrap to slots 0 and 1");

    bp_page_hash_remove(&h, 1, p[0]);
    CHECK(bp_page_hash_find(&h, 1, p[1]) == 1 && bp_page_hash_find(&h, 1, p[2]) == 2,
          "after removing the one at the last slot, the wrapped ones are found");
    CHECK(slot_of(&h, 1, p[1]) == (int)H && slot_of(&h, 1, p[2]) == 0,
          "they shifted back across the wrap");
}

/* Random adds and removes up to a full pool, checked against a plain
 * array of what should be there. */
#define REF_TABLES 4
#define REF_PAGES  3000
static void test_random_against_reference(void)
{
    printf("\n[test_random_against_reference]\n");
    static BPPageHash h;
    static int ref[REF_TABLES][REF_PAGES];   /* frame, or -1 */
    bp_page_hash_init(&h);
    for (int t = 0; t < REF_TABLES; t++)
        for (int p = 0; p < REF_PAGES; p++) ref[t][p] = -1;

    uint64_t rng = 12345;
    int count = 0, wrong = 0, max_count = 0;
    for (int step = 0; step < 300000; step++) {
        rng = rng * 6364136223846793005ull + 1442695040888963407ull;
        int t = (int)((rng >> 33) % REF_TABLES);
        int p = (int)((rng >> 40) % REF_PAGES);

        if (ref[t][p] >= 0) {
            bp_page_hash_remove(&h, t, (uint32_t)p);
            ref[t][p] = -1;
            count--;
        } else if (count < BUFFER_POOL_SIZE) {
            int frame = step % BUFFER_POOL_SIZE;
            bp_page_hash_add(&h, t, (uint32_t)p, frame);
            ref[t][p] = frame;
            count++;
            if (count > max_count) max_count = count;
        }

        if (step % 1000 == 0) {
            for (int tt = 0; tt < REF_TABLES; tt++)
                for (int pp = 0; pp < REF_PAGES; pp++) {
                    int want = ref[tt][pp] >= 0 ? ref[tt][pp] : BP_PAGE_HASH_NONE;
                    if (bp_page_hash_find(&h, tt, (uint32_t)pp) != want) wrong++;
                }
        }
    }
    printf("  (peak %d entries of %d slots)\n", max_count, BP_PAGE_HASH_SLOTS);
    CHECK(max_count == BUFFER_POOL_SIZE, "the table reached a full pool's worth of entries");
    CHECK(wrong == 0, "every lookup matched the reference after 300000 adds/removes");
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("=== test_page_hash ===\n");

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
