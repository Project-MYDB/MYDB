#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>

#include "btree.h"
#include "page.h"

#define TEST_FILE "/tmp/mydb_test_btree.mydb"
#define TABLE_ID  0

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

static DiskManager dm;
static BufferPool  bp;
static BTree       bt;

static void setup(void)
{
    unlink(TEST_FILE);
    disk_create(&dm, TEST_FILE);
    bp_init(&bp);
    btree_init(&bt, &bp, &dm, TABLE_ID, INVALID_PAGE, TYPE_INT, 0);
}

static void teardown(void)
{
    bp_flush_table(&bp, TABLE_ID);
    disk_close(&dm);
    unlink(TEST_FILE);
}

/* Build a simple clustered record: [key_len:2][key:4][val_len:2][val:n] */
static uint16_t make_record(int key_int, const char *val, uint8_t *out)
{
    Value kv; kv.type = TYPE_INT; kv.is_null = 0; kv.v.int_val = key_int;
    uint8_t enc[4]; uint16_t klen = btree_key_encode(&kv, enc);

    uint16_t vlen = (uint16_t)strlen(val);
    out[0] = (uint8_t)(klen >> 8); out[1] = (uint8_t)klen;
    memcpy(out + 2, enc, klen);
    out[2 + klen] = (uint8_t)(vlen >> 8); out[3 + klen] = (uint8_t)vlen;
    memcpy(out + 4 + klen, val, vlen);
    return (uint16_t)(4 + klen + vlen);
}

/* ------------------------------------------------------------------ */

static void test_insert_search(void)
{
    printf("\n[test_insert_search]\n");
    setup();

    Value k; k.type = TYPE_INT; k.is_null = 0;
    uint8_t rec[64]; uint16_t rlen;
    RID rid;

    /* Insert key 42 */
    k.v.int_val = 42;
    rlen = make_record(42, "hello", rec);
    CHECK(btree_insert(&bt, &k, rec, rlen, &rid) == MYDB_OK, "insert 42");
    CHECK(bt.root_page_no != INVALID_PAGE, "root page created");

    /* Search for key 42 */
    BTreeSearchResult res;
    CHECK(btree_search(&bt, &k, &res) == MYDB_OK, "search 42");
    CHECK(res.found == 1, "key 42 found");

    /* Search for non-existent key */
    k.v.int_val = 99;
    CHECK(btree_search(&bt, &k, &res) == MYDB_OK, "search 99 ok");
    CHECK(res.found == 0, "key 99 not found");

    /* Duplicate insert must fail */
    k.v.int_val = 42;
    rlen = make_record(42, "dup", rec);
    CHECK(btree_insert(&bt, &k, rec, rlen, &rid) == MYDB_ERR_DUPLICATE,
          "duplicate insert rejected");

    teardown();
}

static void test_delete(void)
{
    printf("\n[test_delete]\n");
    setup();

    Value k; k.type = TYPE_INT; k.is_null = 0;
    uint8_t rec[64]; uint16_t rlen; RID rid;

    k.v.int_val = 10;
    rlen = make_record(10, "ten", rec);
    btree_insert(&bt, &k, rec, rlen, &rid);

    CHECK(btree_delete(&bt, &k) == MYDB_OK, "delete key 10");

    BTreeSearchResult res;
    btree_search(&bt, &k, &res);
    CHECK(res.found == 0, "deleted key 10 not found");

    /* Delete non-existent key */
    k.v.int_val = 999;
    CHECK(btree_delete(&bt, &k) == MYDB_ERR_NOT_FOUND, "delete missing key fails");

    teardown();
}

static void test_scan_ordered(void)
{
    printf("\n[test_scan_ordered]\n");
    setup();

    /* Insert 5 keys out of order */
    int keys[] = {30, 10, 50, 20, 40};
    Value k; k.type = TYPE_INT; k.is_null = 0;
    uint8_t rec[64]; uint16_t rlen; RID rid;

    for (int i = 0; i < 5; i++) {
        k.v.int_val = keys[i];
        rlen = make_record(keys[i], "v", rec);
        btree_insert(&bt, &k, rec, rlen, &rid);
    }

    /* Scan: should come out in ascending key order */
    Cursor cur;
    btree_cursor_open(&bt, &cur);

    int prev = -1;
    int count = 0;
    uint8_t buf[256]; uint16_t len;
    int ordered = 1;

    while (btree_cursor_next(&cur, buf, &len) == MYDB_OK) {
        /* Decode key from the record */
        uint16_t klen = ((uint16_t)buf[0] << 8) | buf[1];
        Value decoded_key;
        btree_key_decode(buf + 2, klen, TYPE_INT, &decoded_key);
        int kval = decoded_key.v.int_val;

        if (kval <= prev) ordered = 0;
        prev = kval;
        count++;
    }
    btree_cursor_close(&cur);

    CHECK(count == 5, "scan returns all 5 records");
    CHECK(ordered,    "scan returns records in ascending order");

    teardown();
}

static void test_splits(void)
{
    printf("\n[test_splits]\n");
    setup();

    /*
     * Insert enough records to force leaf splits.
     * Each record is ~20 bytes; a 16KB page holds ~680 such records.
     * We use 1000 to guarantee at least one split.
     */
    Value k; k.type = TYPE_INT; k.is_null = 0;
    uint8_t rec[32]; uint16_t rlen; RID rid;

    for (int i = 1; i <= 1000; i++) {
        k.v.int_val = i;
        rlen = make_record(i, "data", rec);
        int rc = btree_insert(&bt, &k, rec, rlen, &rid);
        if (rc != MYDB_OK) {
            printf("  FAIL: insert %d failed (rc=%d)\n", i, rc);
            teardown(); return;
        }
    }
    CHECK(1, "inserted 1000 records without error");

    /* Verify all 1000 can be found */
    int all_found = 1;
    BTreeSearchResult res;
    for (int i = 1; i <= 1000; i++) {
        k.v.int_val = i;
        btree_search(&bt, &k, &res);
        if (!res.found) { all_found = 0; break; }
    }
    CHECK(all_found, "all 1000 records found by key search");

    /* Scan must return exactly 1000 records in order */
    Cursor cur;
    btree_cursor_open(&bt, &cur);
    int count = 0, ordered = 1, prev = 0;
    uint8_t buf[256]; uint16_t len;
    while (btree_cursor_next(&cur, buf, &len) == MYDB_OK) {
        uint16_t klen = ((uint16_t)buf[0] << 8) | buf[1];
        Value dkey; btree_key_decode(buf + 2, klen, TYPE_INT, &dkey);
        if (dkey.v.int_val <= prev) ordered = 0;
        prev = dkey.v.int_val;
        count++;
    }
    btree_cursor_close(&cur);
    CHECK(count == 1000, "scan returns all 1000 records");
    CHECK(ordered,       "scan is in ascending order after splits");

    teardown();
}

static void test_varchar_key(void)
{
    printf("\n[test_varchar_key]\n");

    unlink(TEST_FILE);
    disk_create(&dm, TEST_FILE);
    bp_init(&bp);
    btree_init(&bt, &bp, &dm, TABLE_ID, INVALID_PAGE, TYPE_VARCHAR, 0);

    Value k; k.type = TYPE_VARCHAR; k.is_null = 0;
    uint8_t rec[64]; RID rid;

    const char *words[] = {"banana", "apple", "cherry", "date"};
    for (int i = 0; i < 4; i++) {
        uint16_t wlen = (uint16_t)strlen(words[i]);
        k.v.varchar_val.len = wlen;
        memcpy(k.v.varchar_val.data, words[i], wlen);

        uint8_t enc[MAX_VARCHAR_LEN+2]; uint16_t klen = btree_key_encode(&k, enc);
        uint16_t vlen = 0;
        rec[0]=(uint8_t)(klen>>8); rec[1]=(uint8_t)klen;
        memcpy(rec+2, enc, klen);
        rec[2+klen]=0; rec[3+klen]=0; /* empty value */
        uint16_t rlen = (uint16_t)(4 + klen + vlen);
        btree_insert(&bt, &k, rec, rlen, &rid);
    }

    /* Search for "cherry" */
    uint16_t clen = (uint16_t)strlen("cherry");
    k.v.varchar_val.len = clen;
    memcpy(k.v.varchar_val.data, "cherry", clen);
    BTreeSearchResult res;
    btree_search(&bt, &k, &res);
    CHECK(res.found == 1, "varchar key 'cherry' found");

    /* Scan must return in alphabetical order */
    Cursor cur; btree_cursor_open(&bt, &cur);
    char prev_str[32] = "";
    int ordered = 1, count = 0;
    uint8_t buf[128]; uint16_t len;
    while (btree_cursor_next(&cur, buf, &len) == MYDB_OK) {
        uint16_t klen = ((uint16_t)buf[0]<<8)|buf[1];
        Value dkey; btree_key_decode(buf+2, klen, TYPE_VARCHAR, &dkey);
        char cur_str[32];
        memcpy(cur_str, dkey.v.varchar_val.data, dkey.v.varchar_val.len);
        cur_str[dkey.v.varchar_val.len] = '\0';
        if (strcmp(cur_str, prev_str) < 0) ordered = 0;
        strcpy(prev_str, cur_str);
        count++;
    }
    btree_cursor_close(&cur);
    CHECK(count == 4, "varchar scan returns 4 records");
    CHECK(ordered,    "varchar scan is in alphabetical order");

    bp_flush_table(&bp, TABLE_ID);
    disk_close(&dm);
    unlink(TEST_FILE);
}

/* ------------------------------------------------------------------ */
/*  Regression test for issue #2 from the storage engine review.       */
/*                                                                     */
/*  Insert keys in random order across enough rows to force at least   */
/*  one internal-node split, then look up every key. Before the slot   */
/*  directory was made key-ordered, internal_search assumed slot order */
/*  matched key order — true for monotonic inserts, false for random.  */
/*  Random inserts that crossed an internal split would route searches */
/*  to the wrong child and return "not found" for live rows.           */
/* ------------------------------------------------------------------- */
static void test_random_insert_with_internal_splits(void)
{
    printf("\n[test_random_insert_with_internal_splits]\n");
    setup();

    /* Insert 1500 rows in shuffled order — enough for ≥1 internal split. */
    const int N = 1500;
    int *keys = malloc(sizeof(int) * N);
    for (int i = 0; i < N; i++) keys[i] = i;
    /* Fisher-Yates shuffle with deterministic seed */
    srand(424242);
    for (int i = N - 1; i > 0; i--) {
        int j = rand() % (i + 1);
        int t = keys[i]; keys[i] = keys[j]; keys[j] = t;
    }

    int insert_failures = 0;
    for (int i = 0; i < N; i++) {
        uint8_t rec[64];
        char val[16]; snprintf(val, sizeof(val), "v%d", keys[i]);
        uint16_t rlen = make_record(keys[i], val, rec);
        Value kv; kv.type = TYPE_INT; kv.is_null = 0; kv.v.int_val = keys[i];
        if (btree_insert(&bt, &kv, rec, rlen, NULL) != MYDB_OK) insert_failures++;
    }
    CHECK(insert_failures == 0, "all 1500 random-order inserts succeed");

    /* Look up every key — every one must be found. */
    int lookup_failures = 0;
    for (int i = 0; i < N; i++) {
        Value kv; kv.type = TYPE_INT; kv.is_null = 0; kv.v.int_val = i;
        BTreeSearchResult r;
        if (btree_search(&bt, &kv, &r) != MYDB_OK || !r.found) lookup_failures++;
    }
    CHECK(lookup_failures == 0,
          "every key found after random-order inserts crossing internal splits");

    free(keys);
    teardown();
}

/* ------------------------------------------------------------------ */
/*  In-page binary search                                              */
/* ------------------------------------------------------------------ */

/* Key of the record in directory slot i, compared with an INT key. */
static int slot_cmp_int(const uint8_t *page, uint16_t i, int key)
{
    const uint8_t *rec = page + page_dir_get(page, i);
    uint16_t rklen = (uint16_t)((rec[0] << 8) | rec[1]);
    Value kv; kv.type = TYPE_INT; kv.is_null = 0; kv.v.int_val = key;
    uint8_t enc[8]; uint16_t klen = btree_key_encode(&kv, enc);
    return btree_key_compare(rec + 2, rklen, enc, klen, TYPE_INT);
}

/* The old front-to-back answer: first slot whose key >= key. */
static uint16_t linear_first_slot(const uint8_t *page, int key)
{
    uint16_t n = page_dir_count(page);
    for (uint16_t i = 0; i < n; i++)
        if (slot_cmp_int(page, i, key) >= 0) return i;
    return n;
}

/* Search `key` and check the result against a linear scan of the same
 * leaf. Returns 1 if slot and found flag agree. */
static int search_matches_linear(int key, int want_found)
{
    Value kv; kv.type = TYPE_INT; kv.is_null = 0; kv.v.int_val = key;
    BTreeSearchResult r;
    if (btree_search(&bt, &kv, &r) != MYDB_OK) return 0;
    if (r.found != want_found) return 0;

    uint8_t *page = bp_fetch_page(&bp, &dm, TABLE_ID, r.page_no);
    if (!page) return 0;
    int ok = (r.slot_no == linear_first_slot(page, key));
    bp_unpin_page(&bp, TABLE_ID, r.page_no, 0);
    return ok;
}

/* Even keys in random order, enough for several levels. Every even key
 * is found, every odd key is not, and the slot returned is the same one
 * the old linear scan gave, both for hits and for insertion points. */
static void test_binary_search_matches_linear(void)
{
    printf("\n[test_binary_search_matches_linear]\n");
    setup();

    const int N = 20000;
    int *keys = malloc(sizeof(int) * N);
    for (int i = 0; i < N; i++) keys[i] = 2 * (i + 1);   /* 2, 4, ..., 2N */
    srand(777);
    for (int i = N - 1; i > 0; i--) {
        int j = rand() % (i + 1);
        int t = keys[i]; keys[i] = keys[j]; keys[j] = t;
    }

    int insert_failures = 0;
    for (int i = 0; i < N; i++) {
        uint8_t rec[64];
        uint16_t rlen = make_record(keys[i], "v", rec);
        Value kv; kv.type = TYPE_INT; kv.is_null = 0; kv.v.int_val = keys[i];
        if (btree_insert(&bt, &kv, rec, rlen, NULL) != MYDB_OK) insert_failures++;
    }
    CHECK(insert_failures == 0, "20000 random-order inserts succeed");

    int hit_bad = 0, miss_bad = 0;
    for (int k = 2; k <= 2 * N; k += 2)
        if (!search_matches_linear(k, 1)) hit_bad++;
    for (int k = 1; k <= 2 * N + 1; k += 2)
        if (!search_matches_linear(k, 0)) miss_bad++;
    CHECK(hit_bad == 0,  "every present key found, at the linear-scan slot");
    CHECK(miss_bad == 0, "every absent key missed, slot = linear-scan insertion point");

    CHECK(search_matches_linear(-1000, 0), "key below the smallest: miss, slot 0 of first leaf");
    CHECK(search_matches_linear(2 * N + 1000, 0), "key above the largest: miss, past the last slot");

    /* scan order still ascending (insertion slots were right) */
    Cursor c;
    int prev = -1, ordered = 1, count = 0;
    uint8_t rec[PAGE_SIZE]; uint16_t rlen;
    int opened = (btree_cursor_open(&bt, &c) == MYDB_OK);
    while (opened && btree_cursor_next(&c, rec, &rlen) == MYDB_OK) {
        uint16_t klen = (uint16_t)((rec[0] << 8) | rec[1]);
        Value v; btree_key_decode(rec + 2, klen, TYPE_INT, &v);
        if (v.v.int_val <= prev) ordered = 0;
        prev = v.v.int_val;
        count++;
    }
    if (opened) btree_cursor_close(&c);
    CHECK(ordered && count == N, "cursor returns all keys in ascending order");

    free(keys);
    teardown();
}

/* Non-unique secondary index: equal keys sit next to each other and the
 * search must land on the FIRST of them, as the linear scan did. */
static void test_binary_search_first_of_duplicates(void)
{
    printf("\n[test_binary_search_first_of_duplicates]\n");
    setup();
    btree_init(&bt, &bp, &dm, TABLE_ID, INVALID_PAGE, TYPE_INT, 2);

    /* 1..300 once each, and key 150 thirty more times */
    int insert_failures = 0;
    for (int i = 1; i <= 300; i++) {
        uint8_t rec[64]; uint16_t rlen = make_record(i, "a", rec);
        Value kv; kv.type = TYPE_INT; kv.is_null = 0; kv.v.int_val = i;
        if (btree_insert(&bt, &kv, rec, rlen, NULL) != MYDB_OK) insert_failures++;
    }
    for (int d = 0; d < 30; d++) {
        uint8_t rec[64]; uint16_t rlen = make_record(150, "dup", rec);
        Value kv; kv.type = TYPE_INT; kv.is_null = 0; kv.v.int_val = 150;
        if (btree_insert(&bt, &kv, rec, rlen, NULL) != MYDB_OK) insert_failures++;
    }
    CHECK(insert_failures == 0, "duplicate inserts into a non-unique index succeed");

    Value kv; kv.type = TYPE_INT; kv.is_null = 0; kv.v.int_val = 150;
    BTreeSearchResult r;
    CHECK(btree_search(&bt, &kv, &r) == MYDB_OK && r.found, "key 150 found");

    uint8_t *page = bp_fetch_page(&bp, &dm, TABLE_ID, r.page_no);
    int first = page && slot_cmp_int(page, r.slot_no, 150) == 0 &&
                (r.slot_no == 0 || slot_cmp_int(page, (uint16_t)(r.slot_no - 1), 150) < 0);
    if (page) bp_unpin_page(&bp, TABLE_ID, r.page_no, 0);
    CHECK(first, "search lands on the first of the equal keys");

    teardown();
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("=== test_btree ===\n");

    test_insert_search();
    test_delete();
    test_scan_ordered();
    test_splits();
    test_varchar_key();
    test_random_insert_with_internal_splits();
    test_binary_search_matches_linear();
    test_binary_search_first_of_duplicates();

    printf("\nResults: %d/%d passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
