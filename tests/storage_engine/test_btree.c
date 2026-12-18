#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>

#include "btree.h"
#include "page.h"

#define TEST_FILE "/tmp/mydb_test_btree.mydb"
#define TABLE_ID  1   /* ids start at 1; 0 marks an empty hash slot */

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

/* The pool finds the table's file by TABLE_ID here ((table_id, 0) ->
 * DiskManager*, the storage engine's open-table cache in the engine). */
static MydbHashTable files;

static void init_pool(void)
{
    mydb_hash_table_init(&files, 6);
    mydb_hash_table_add_ptr(&files, TABLE_ID, 0, &dm);
    bp_init(&bp, &files);
}

static void destroy_pool(void)
{
    bp_destroy(&bp);
    mydb_hash_table_destroy(&files);
}

static void setup(void)
{
    unlink(TEST_FILE);
    disk_create(&dm, TEST_FILE);
    init_pool();
    btree_init(&bt, &bp, TABLE_ID, INVALID_PAGE, TYPE_INT, TYPE_INT, 0);
}

static void teardown(void)
{
    bp_flush_table(&bp, TABLE_ID);
    destroy_pool();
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

    CHECK(btree_delete(&bt, &k, NULL) == MYDB_OK, "delete key 10");

    BTreeSearchResult res;
    btree_search(&bt, &k, &res);
    CHECK(res.found == 0, "deleted key 10 not found");

    /* Delete non-existent key */
    k.v.int_val = 999;
    CHECK(btree_delete(&bt, &k, NULL) == MYDB_ERR_NOT_FOUND, "delete missing key fails");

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
    init_pool();
    btree_init(&bt, &bp, TABLE_ID, INVALID_PAGE, TYPE_VARCHAR, TYPE_VARCHAR, 0);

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
    destroy_pool();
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

    int fi_page;
    uint8_t *page = bp_fetch_page(&bp, TABLE_ID, r.page_no, BP_LATCH_S, BP_FETCH_READ, &fi_page);
    if (!page) return 0;
    int ok = (r.slot_no == linear_first_slot(page, key));
    bp_release_page(&bp, fi_page, BP_LATCH_S, 0);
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

/*
 * Non-unique secondary index entries: [klen][column key][PK], ordered by
 * (key, PK) (T-036). make_sec_record builds one; sec_key / sec_pk read
 * the two INT parts back.
 */
static uint16_t make_sec_record(int key, int pk, uint8_t *out)
{
    Value kv; kv.type = TYPE_INT; kv.is_null = 0; kv.v.int_val = key;
    Value pv; pv.type = TYPE_INT; pv.is_null = 0; pv.v.int_val = pk;
    uint16_t klen = btree_key_encode(&kv, out + 2);
    klen = (uint16_t)(klen + btree_key_encode(&pv, out + 2 + klen));
    out[0] = (uint8_t)(klen >> 8); out[1] = (uint8_t)klen;
    return (uint16_t)(2 + klen);
}

static int sec_key(const uint8_t *rec)
{
    Value v; btree_key_decode(rec + 2, 4, TYPE_INT, &v);
    return v.v.int_val;
}

static int sec_pk(const uint8_t *rec)
{
    Value v; btree_key_decode(rec + 6, 4, TYPE_INT, &v);
    return v.v.int_val;
}

static int sec_insert(int key, int pk)
{
    uint8_t rec[64]; uint16_t rlen = make_sec_record(key, pk, rec);
    Value kv; kv.type = TYPE_INT; kv.is_null = 0; kv.v.int_val = key;
    return btree_insert(&bt, &kv, rec, rlen, NULL);
}

/* Key and PK of the entry a search result points to; 0 if none there. */
static int entry_at(BTreeSearchResult r, int *key, int *pk)
{
    int fi_page;
    uint8_t *page = bp_fetch_page(&bp, TABLE_ID, r.page_no, BP_LATCH_S, BP_FETCH_READ, &fi_page);
    if (!page) return 0;
    uint16_t doff, dsz;
    int ok = (page_get_record(page, r.slot_no, &doff, &dsz) == MYDB_OK);
    if (ok) { *key = sec_key(page + doff); *pk = sec_pk(page + doff); }
    bp_release_page(&bp, fi_page, BP_LATCH_S, 0);
    return ok;
}

/* Count entries with key `key` from a cursor opened at it; check they
 * come in PK order. */
static int count_from(int key, int *pk_ordered)
{
    Value kv; kv.type = TYPE_INT; kv.is_null = 0; kv.v.int_val = key;
    Cursor c;
    if (btree_cursor_open_at(&bt, &kv, &c) != MYDB_OK) return -1;
    uint8_t rec[PAGE_SIZE]; uint16_t rlen;
    int n = 0, last_pk = INT32_MIN;
    *pk_ordered = 1;
    while (btree_cursor_next(&c, rec, &rlen) == MYDB_OK && sec_key(rec) == key) {
        if (sec_pk(rec) <= last_pk) *pk_ordered = 0;
        last_pk = sec_pk(rec);
        n++;
    }
    btree_cursor_close(&c);
    return n;
}

/* Non-unique secondary index: equal keys sit next to each other, in PK
 * order, and the search must land on the FIRST of them. */
static void test_binary_search_first_of_duplicates(void)
{
    printf("\n[test_binary_search_first_of_duplicates]\n");
    setup();
    btree_init(&bt, &bp, TABLE_ID, INVALID_PAGE, TYPE_INT, TYPE_INT, 2);

    /* 1..300 once each (PK = key), and key 150 thirty more times with
     * PKs 1030, 1029, ..., 1001: inserted in falling PK order */
    int insert_failures = 0;
    for (int i = 1; i <= 300; i++)
        if (sec_insert(i, i) != MYDB_OK) insert_failures++;
    for (int d = 30; d >= 1; d--)
        if (sec_insert(150, 1000 + d) != MYDB_OK) insert_failures++;
    CHECK(insert_failures == 0, "duplicate inserts into a non-unique index succeed");
    CHECK(sec_insert(150, 1005) == MYDB_ERR_DUPLICATE,
          "the same (key, PK) entry twice is rejected");

    Value kv; kv.type = TYPE_INT; kv.is_null = 0; kv.v.int_val = 150;
    BTreeSearchResult r;
    CHECK(btree_search(&bt, &kv, &r) == MYDB_OK && r.found, "key 150 found");
    int k = 0, pk = 0;
    CHECK(entry_at(r, &k, &pk) && k == 150 && pk == 150,
          "search lands on the first of the equal keys (smallest PK)");

    int ordered;
    CHECK(count_from(150, &ordered) == 31 && ordered,
          "cursor from 150 returns all 31 entries, in PK order");

    /* delete removes this row's entry, not the first one with key 150 */
    Value pv; pv.type = TYPE_INT; pv.is_null = 0; pv.v.int_val = 1017;
    CHECK(btree_delete(&bt, &kv, &pv) == MYDB_OK, "delete (150, 1017)");
    CHECK(btree_delete(&bt, &kv, &pv) == MYDB_ERR_NOT_FOUND, "(150, 1017) is gone");
    CHECK(btree_search(&bt, &kv, &r) == MYDB_OK && entry_at(r, &k, &pk) && pk == 150,
          "(150, 150) is still the first entry");
    CHECK(count_from(150, &ordered) == 30, "30 entries with key 150 left");

    teardown();
}

/*
 * Many rows with one value fill several leaves, so a separator in an
 * internal page equals the value while the leaf to its left still holds
 * entries with it. The search for the value must start in that left leaf
 * (T-036): before, it started in the last leaf and missed the others.
 */
static void test_duplicates_span_leaves(void)
{
    printf("\n[test_duplicates_span_leaves]\n");
    setup();
    btree_init(&bt, &bp, TABLE_ID, INVALID_PAGE, TYPE_INT, TYPE_INT, 2);

    /* 6000 entries: every third has key 7, the rest keys 10000 + i */
    const int N = 6000;
    int insert_failures = 0;
    for (int i = 1; i <= N; i++)
        if (sec_insert((i % 3 == 0) ? 7 : 10000 + i, i) != MYDB_OK) insert_failures++;
    CHECK(insert_failures == 0, "insert 6000 entries, 2000 of them with key 7");
    CHECK(btree_compute_height(&bt) >= 2, "the tree has more than one leaf");

    int ordered;
    CHECK(count_from(7, &ordered) == N / 3 && ordered,
          "cursor from 7 returns all 2000 entries, in PK order");

    /* delete the key-7 entries of every other row; each delete must hit
     * its own entry */
    Value kv; kv.type = TYPE_INT; kv.is_null = 0; kv.v.int_val = 7;
    int del_failures = 0;
    for (int i = 3; i <= N; i += 6) {
        Value pv; pv.type = TYPE_INT; pv.is_null = 0; pv.v.int_val = i;
        if (btree_delete(&bt, &kv, &pv) != MYDB_OK) del_failures++;
    }
    CHECK(del_failures == 0, "delete 1000 of the key-7 entries by (7, PK)");

    Value kv2 = kv;
    Cursor c; uint8_t rec[PAGE_SIZE]; uint16_t rlen;
    int n = 0, wrong = 0;
    if (btree_cursor_open_at(&bt, &kv2, &c) == MYDB_OK) {
        while (btree_cursor_next(&c, rec, &rlen) == MYDB_OK && sec_key(rec) == 7) {
            if (sec_pk(rec) % 6 != 0) wrong++;   /* only PKs 6, 12, 18, ... remain */
            n++;
        }
        btree_cursor_close(&c);
    }
    CHECK(n == N / 6 && wrong == 0, "exactly the other 1000 key-7 entries remain");

    teardown();
}

/* ------------------------------------------------------------------ */
/*  Ascending inserts split at the end (T-018)                         */
/* ------------------------------------------------------------------ */

/* Free bytes on page pno (pinned and unpinned here). */
static uint16_t free_bytes(uint32_t pno)
{
    int fi_p;
    uint8_t *p = bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_S, BP_FETCH_READ, &fi_p);
    uint16_t f = p ? page_free_space(p) : PAGE_SIZE;
    if (p) bp_release_page(&bp, fi_p, BP_LATCH_S, 0);
    return f;
}

static PageHeader header_of(uint32_t pno)
{
    PageHeader h; memset(&h, 0, sizeof(h));
    int fi_p;
    uint8_t *p = bp_fetch_page(&bp, TABLE_ID, pno, BP_LATCH_S, BP_FETCH_READ, &fi_p);
    if (p) { page_read_header(p, &h); bp_release_page(&bp, fi_p, BP_LATCH_S, 0); }
    return h;
}

/* Insert a VARCHAR key "k<8 digits>xxx..." of 100 chars, so pages hold
 * ~140 records and a few thousand rows give a three-level tree. */
static int insert_long_key(int i)
{
    Value k; memset(&k, 0, sizeof(k)); k.type = TYPE_VARCHAR;
    char s[101];
    snprintf(s, sizeof(s), "k%08d", i);
    memset(s + 9, 'x', 91); s[100] = '\0';
    k.v.varchar_val.len = 100;
    memcpy(k.v.varchar_val.data, s, 100);

    uint8_t enc[MAX_VARCHAR_LEN + 2]; uint16_t klen = btree_key_encode(&k, enc);
    uint8_t rec[MAX_VARCHAR_LEN + 8];
    rec[0] = (uint8_t)(klen >> 8); rec[1] = (uint8_t)klen;
    memcpy(rec + 2, enc, klen);
    rec[2 + klen] = 0; rec[3 + klen] = 0;   /* empty value */
    return btree_insert(&bt, &k, rec, (uint16_t)(4 + klen), NULL);
}

/*
 * Ascending keys: every leaf and every internal page except the last on
 * its level must be (almost) full. With a middle split they stay about
 * half full, because no later key ever lands in a left half again.
 * "Almost full" = less than 10% of the page free.
 */
static void test_ascending_fills_pages(void)
{
    printf("\n[test_ascending_fills_pages]\n");
    unlink(TEST_FILE);
    disk_create(&dm, TEST_FILE);
    init_pool();
    btree_init(&bt, &bp, TABLE_ID, INVALID_PAGE, TYPE_VARCHAR, TYPE_VARCHAR, 0);

    const int N = 60000;
    int failures = 0;
    for (int i = 0; i < N; i++)
        if (insert_long_key(i) != MYDB_OK) failures++;
    CHECK(failures == 0, "60000 ascending inserts succeed");
    CHECK(btree_compute_height(&bt) == 3, "tree has 3 levels (root, internal, leaf)");

    const uint16_t limit = PAGE_SIZE / 10;

    /* Level below the root: the root's leftmost child, then one child
     * per root record. All are internal pages. */
    int fi_root;
    uint8_t *root = bp_fetch_page(&bp, TABLE_ID, bt.root_page_no, BP_LATCH_S, BP_FETCH_READ, &fi_root);
    uint32_t mids[64]; int n_mid = 0;
    if (root) {
        PageHeader rh; page_read_header(root, &rh);
        mids[n_mid++] = rh.prev_page;
        uint16_t n = page_dir_count(root);
        for (uint16_t i = 0; i < n && n_mid < 64; i++) {
            const uint8_t *r = root + page_dir_get(root, i);
            uint16_t klen = (uint16_t)((r[0] << 8) | r[1]);
            const uint8_t *c = r + 2 + klen;
            mids[n_mid++] = ((uint32_t)c[0] << 24) | ((uint32_t)c[1] << 16) |
                            ((uint32_t)c[2] << 8)  | c[3];
        }
        bp_release_page(&bp, fi_root, BP_LATCH_S, 0);
    }
    int mid_half_empty = 0;
    for (int i = 0; i < n_mid - 1; i++)
        if (free_bytes(mids[i]) >= limit) mid_half_empty++;
    printf("  (%d internal pages under the root)\n", n_mid);
    CHECK(n_mid >= 2 && mid_half_empty == 0,
          "every internal page but the last is >90% full");

    /* Leaves: start at the leftmost leaf, follow next_page. */
    uint32_t pno = header_of(mids[0]).prev_page;
    int leaves = 0, leaf_half_empty = 0;
    while (pno != INVALID_PAGE) {
        PageHeader h = header_of(pno);
        if (h.next_page != INVALID_PAGE && free_bytes(pno) >= limit) leaf_half_empty++;
        leaves++;
        pno = h.next_page;
    }
    printf("  (%d leaves)\n", leaves);
    CHECK(leaf_half_empty == 0, "every leaf but the last is >90% full");

    /* every key still found, in order */
    int lookup_failures = 0;
    for (int i = 0; i < N; i += 7) {
        Value k; memset(&k, 0, sizeof(k)); k.type = TYPE_VARCHAR;
        char s[101];
        snprintf(s, sizeof(s), "k%08d", i);
        memset(s + 9, 'x', 91);
        k.v.varchar_val.len = 100;
        memcpy(k.v.varchar_val.data, s, 100);
        BTreeSearchResult r;
        if (btree_search(&bt, &k, &r) != MYDB_OK || !r.found) lookup_failures++;
    }
    CHECK(lookup_failures == 0, "every key found after end splits");

    Cursor c; int count = 0;
    uint8_t rec[PAGE_SIZE]; uint16_t rlen;
    if (btree_cursor_open(&bt, &c) == MYDB_OK) {
        while (btree_cursor_next(&c, rec, &rlen) == MYDB_OK) count++;
        btree_cursor_close(&c);
    }
    CHECK(count == N, "cursor returns every row");

    teardown();
}

/*
 * A root split keeps the root's page number: the root's contents move
 * to a new page and the root page becomes the parent. Fill a tree to 3
 * levels (the root splits twice), in ascending and in random order, and
 * check the root never moved, every key is found, the scan is complete
 * and the leaf chain links both ways.
 */
static void root_keeps_its_page(int random_order)
{
    unlink(TEST_FILE);
    disk_create(&dm, TEST_FILE);
    init_pool();
    btree_init(&bt, &bp, TABLE_ID, INVALID_PAGE, TYPE_VARCHAR, TYPE_VARCHAR, 0);

    const int N = 30000;
    int *keys = malloc(sizeof(int) * N);
    for (int i = 0; i < N; i++) keys[i] = i;
    if (random_order) {
        srand(777);
        for (int i = N - 1; i > 0; i--) {
            int j = rand() % (i + 1);
            int t = keys[i]; keys[i] = keys[j]; keys[j] = t;
        }
    }

    int failures = insert_long_key(keys[0]) != MYDB_OK;
    uint32_t root = bt.root_page_no;
    int moved = 0;
    for (int i = 1; i < N; i++) {
        if (insert_long_key(keys[i]) != MYDB_OK) failures++;
        if (bt.root_page_no != root) moved++;
    }
    CHECK(failures == 0, "every insert succeeds");
    CHECK(btree_compute_height(&bt) >= 3, "the tree has 3 levels (the root split twice)");
    CHECK(moved == 0 && bt.root_page_no == root, "the root page number never changed");
    CHECK(header_of(root).page_type == PAGE_TYPE_INTERNAL, "the root page is now internal");

    int lookup_failures = 0;
    for (int i = 0; i < N; i += 3) {
        Value k; memset(&k, 0, sizeof(k)); k.type = TYPE_VARCHAR;
        char s[101];
        snprintf(s, sizeof(s), "k%08d", i);
        memset(s + 9, 'x', 91);
        k.v.varchar_val.len = 100;
        memcpy(k.v.varchar_val.data, s, 100);
        BTreeSearchResult r;
        if (btree_search(&bt, &k, &r) != MYDB_OK || !r.found) lookup_failures++;
    }
    CHECK(lookup_failures == 0, "every key found");

    Cursor c; int count = 0, ordered = 1;
    uint8_t rec[PAGE_SIZE], prev[PAGE_SIZE]; uint16_t rlen, plen = 0;
    if (btree_cursor_open(&bt, &c) == MYDB_OK) {
        while (btree_cursor_next(&c, rec, &rlen) == MYDB_OK) {
            if (count > 0 && memcmp(prev, rec, rlen < plen ? rlen : plen) >= 0) ordered = 0;
            memcpy(prev, rec, rlen); plen = rlen;
            count++;
        }
        btree_cursor_close(&c);
    }
    CHECK(count == N && ordered, "the scan returns every row, in order");

    /* Leftmost leaf: follow leftmost children down from the root. */
    uint32_t pno = root;
    while (header_of(pno).page_type == PAGE_TYPE_INTERNAL) pno = header_of(pno).prev_page;
    int bad_links = 0;
    uint32_t prev_pno = INVALID_PAGE;
    while (pno != INVALID_PAGE) {
        PageHeader h = header_of(pno);
        if (h.prev_page != prev_pno) bad_links++;
        prev_pno = pno;
        pno = h.next_page;
    }
    CHECK(bad_links == 0, "every leaf's prev_page points at the leaf before it");

    free(keys);
    teardown();
}

static void test_root_keeps_its_page(void)
{
    printf("\n[test_root_keeps_its_page: ascending]\n");
    root_keeps_its_page(0);
    printf("\n[test_root_keeps_its_page: random]\n");
    root_keeps_its_page(1);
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
    test_duplicates_span_leaves();
    test_ascending_fills_pages();
    test_root_keeps_its_page();

    printf("\nResults: %d/%d passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
