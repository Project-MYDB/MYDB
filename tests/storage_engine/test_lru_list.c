#include <stdio.h>

#include "lru_list.h"

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

/* Walk head -> tail, copy the items into out[], and check that every
 * prev link points back at the item before. Returns the item count, or
 * -1 if a link is wrong or the walk runs past max. */
static int list_items(const LruList *l, int *out, int max)
{
    int n = 0, prev = LRU_LIST_NONE;
    for (int i = l->head; i != LRU_LIST_NONE; i = l->next[i]) {
        if (n >= max || l->prev[i] != prev) return -1;
        out[n++] = i;
        prev = i;
    }
    if (l->tail != prev) return -1;
    return n;
}

/* Check the list holds exactly want[0..n), MRU first. */
static int list_is(const LruList *l, const int *want, int n)
{
    int got[16];
    if (list_items(l, got, 16) != n) return 0;
    for (int i = 0; i < n; i++)
        if (got[i] != want[i]) return 0;
    return 1;
}

/* ------------------------------------------------------------------ */

static void test_empty(void)
{
    printf("\n[test_empty]\n");
    static LruList l;
    lru_list_init(&l);
    CHECK(l.head == LRU_LIST_NONE && l.tail == LRU_LIST_NONE,
          "new list has no head and no tail");
}

static void test_push_front(void)
{
    printf("\n[test_push_front]\n");
    static LruList l;
    lru_list_init(&l);

    lru_list_push_front(&l, 5);
    CHECK(l.head == 5 && l.tail == 5, "one item is both head and tail");

    lru_list_push_front(&l, 2);
    lru_list_push_front(&l, 9);
    int want[] = { 9, 2, 5 };
    CHECK(list_is(&l, want, 3), "pushed items come out MRU first: 9 2 5");
}

static void test_remove(void)
{
    printf("\n[test_remove]\n");
    static LruList l;
    lru_list_init(&l);
    for (int i = 0; i < 5; i++) lru_list_push_front(&l, i);   /* 4 3 2 1 0 */

    lru_list_remove(&l, 2);   /* middle */
    int w1[] = { 4, 3, 1, 0 };
    CHECK(list_is(&l, w1, 4), "remove from the middle: 4 3 1 0");

    lru_list_remove(&l, 4);   /* head */
    int w2[] = { 3, 1, 0 };
    CHECK(list_is(&l, w2, 3), "remove the head: 3 1 0");

    lru_list_remove(&l, 0);   /* tail */
    int w3[] = { 3, 1 };
    CHECK(list_is(&l, w3, 2), "remove the tail: 3 1");

    lru_list_remove(&l, 3);
    lru_list_remove(&l, 1);
    CHECK(l.head == LRU_LIST_NONE && l.tail == LRU_LIST_NONE,
          "removing the last item empties the list");

    lru_list_push_front(&l, 7);
    CHECK(l.head == 7 && l.tail == 7, "an emptied list can be used again");
}

static void test_move_to_front(void)
{
    printf("\n[test_move_to_front]\n");
    static LruList l;
    lru_list_init(&l);
    for (int i = 0; i < 4; i++) lru_list_push_front(&l, i);   /* 3 2 1 0 */

    lru_list_move_to_front(&l, 3);   /* already head */
    int w1[] = { 3, 2, 1, 0 };
    CHECK(list_is(&l, w1, 4), "moving the head changes nothing");

    lru_list_move_to_front(&l, 1);   /* middle */
    int w2[] = { 1, 3, 2, 0 };
    CHECK(list_is(&l, w2, 4), "move a middle item: 1 3 2 0");

    lru_list_move_to_front(&l, 0);   /* tail */
    int w3[] = { 0, 1, 3, 2 };
    CHECK(list_is(&l, w3, 4), "move the tail: 0 1 3 2, new tail is 2");
}

static void test_walk_lru_to_mru(void)
{
    printf("\n[test_walk_lru_to_mru]\n");
    static LruList l;
    lru_list_init(&l);
    for (int i = 0; i < 3; i++) lru_list_push_front(&l, i);   /* 2 1 0 */

    /* the walk lru_find_victim uses: tail, then prev */
    int got[3], n = 0;
    for (int i = l.tail; i != LRU_LIST_NONE && n < 3; i = l.prev[i])
        got[n++] = i;
    CHECK(n == 3 && got[0] == 0 && got[1] == 1 && got[2] == 2,
          "tail -> prev walk visits LRU first: 0 1 2");
}

static void test_full_capacity(void)
{
    printf("\n[test_full_capacity]\n");
    static LruList l;
    lru_list_init(&l);
    for (int i = 0; i < LRU_LIST_CAPACITY; i++) lru_list_push_front(&l, i);

    /* walk the whole list and check the links */
    int n = 0, prev = LRU_LIST_NONE, ok = 1;
    for (int i = l.head; i != LRU_LIST_NONE && n <= LRU_LIST_CAPACITY; i = l.next[i]) {
        if (l.prev[i] != prev) ok = 0;
        prev = i;
        n++;
    }
    CHECK(ok && n == LRU_LIST_CAPACITY && l.head == LRU_LIST_CAPACITY - 1 &&
          l.tail == 0, "full list: every item once, head N-1, tail 0");
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("=== test_lru_list ===\n");

    test_empty();
    test_push_front();
    test_remove();
    test_move_to_front();
    test_walk_lru_to_mru();
    test_full_capacity();

    printf("\nResults: %d/%d passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
