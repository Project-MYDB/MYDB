#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "bp_hash_lock.h"
#include "buffer_pool.h"
#include "mydb_hash_table.h"

/*
 * test_bp_hash_lock — the page hash's bucket locks
 * (BP_LATCH_IMPLEMENTATION.pdf, section 18): the reader/writer spin lock
 * alone, which buckets a walk holds (one bucket, a run crossing into the
 * next, a run wrapping past the last slot), which buckets a lookup that
 * stops at the key holds (bp_hash_find_frame), and many threads adding,
 * finding and removing colliding keys under the walk locks (run it under
 * TSan too: the slots are plain memory, so a walk that misses a bucket
 * shows up as a data race).
 */

#define BITS  BP_HASH_BITS                        /* the pool's page hash size */
#define SLOTS (1u << BITS)
#define NB    (SLOTS >> BP_HASH_BUCKET_SHIFT)          /* number of buckets */

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

static void sleep_ms(long ms)
{
    nanosleep(&(struct timespec){ .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L }, NULL);
}

static BPHashLock *new_locks(void)
{
    BPHashLock *l = aligned_alloc(alignof(BPHashLock), NB * sizeof(BPHashLock));
    for (uint32_t b = 0; b < NB; b++) bp_hash_lock_init(&l[b]);
    return l;
}

/* The buckets whose word is not 0, as a count; and whether all are 0. */
static int held_count(BPHashLock *l)
{
    int n = 0;
    for (uint32_t b = 0; b < NB; b++)
        if (atomic_load(&l[b].word) != 0 || atomic_load(&l[b].writer) != 0) n++;
    return n;
}

/* The next page number (table id 1) at or after *from whose home slot is
 * `slot`. Brute force over Fibonacci hashing: about SLOTS tries a key. */
static uint32_t number_with_home(const MydbHashTable *h, uint32_t slot, uint32_t *from)
{
    for (uint32_t n = *from; ; n++)
        if (mydb_hash_table_home_slot(h, 1, n) == slot) { *from = n + 1; return n; }
}

/* ------------------------------------------------------------------ */
/* The lock alone                                                      */

typedef struct {
    BPHashLock  *l;
    bool         x;
    _Atomic int  done;
    pthread_t    tid;
} Locker;

static void *locker_main(void *arg)
{
    Locker *k = arg;
    if (k->x) { bp_hash_lock_x(k->l); bp_hash_unlock_x(k->l); }
    else      { bp_hash_lock_s(k->l); bp_hash_unlock_s(k->l); }
    atomic_store(&k->done, 1);
    return NULL;
}

static void start_locker(Locker *k, BPHashLock *l, bool x)
{
    k->l = l;
    k->x = x;
    atomic_init(&k->done, 0);
    pthread_create(&k->tid, NULL, locker_main, k);
}

static int done_within(Locker *k, long ms)
{
    for (long t = 0; t < ms; t++) {
        if (atomic_load(&k->done)) return 1;
        sleep_ms(1);
    }
    return atomic_load(&k->done);
}

static void test_lock_alone(void)
{
    printf("\n[test_lock_alone]\n");
    BPHashLock *l = new_locks();

    bp_hash_lock_s(&l[0]);
    bp_hash_lock_s(&l[0]);
    CHECK(atomic_load(&l[0].word) == 2, "S + S: two readers counted");

    Locker x;
    start_locker(&x, &l[0], true);
    for (int t = 0; t < 1000 && atomic_load(&l[0].word) != (BP_HASH_LOCK_WRITER | 2); t++)
        sleep_ms(1);
    CHECK(atomic_load(&l[0].word) == (BP_HASH_LOCK_WRITER | 2),
          "X waiting: writer bit set, the two readers still inside");

    Locker s;
    start_locker(&s, &l[0], false);
    CHECK(!done_within(&s, 50), "a new S does not get in while X waits");
    CHECK(!atomic_load(&x.done), "X still waits for the readers");

    bp_hash_unlock_s(&l[0]);
    bp_hash_unlock_s(&l[0]);
    CHECK(done_within(&x, 5000) && done_within(&s, 5000), "X, then the new S, get in");
    pthread_join(x.tid, NULL);
    pthread_join(s.tid, NULL);
    CHECK(held_count(l) == 0, "the word is back to 0");

    bp_hash_lock_x(&l[3]);
    CHECK(atomic_load(&l[3].word) == BP_HASH_LOCK_WRITER, "X alone: just the writer bit");
    bp_hash_unlock_x(&l[3]);
    CHECK(held_count(l) == 0, "and back to 0");
    free(l);
}

/* ------------------------------------------------------------------ */
/* Which buckets a walk holds                                          */

/* A key alone, home in the middle of a bucket: that one bucket. */
/* Waiters that outlast the spin sleep on the writer futex: two readers
 * and a writer queue behind a held X, then each is woken and gets in. */
static void test_lock_sleepers(void)
{
    printf("\n[test_lock_sleepers]\n");
    BPHashLock *l = new_locks();

    bp_hash_lock_x(&l[5]);
    Locker s1, s2, x;
    start_locker(&s1, &l[5], false);
    start_locker(&s2, &l[5], false);
    start_locker(&x, &l[5], true);
    CHECK(!done_within(&s1, 50) && !atomic_load(&s2.done) && !atomic_load(&x.done),
          "S, S and X all wait while X is held");
    CHECK(atomic_load(&l[5].writer) == 2, "they sleep on the writer futex (word 2)");

    bp_hash_unlock_x(&l[5]);
    CHECK(done_within(&s1, 5000) && done_within(&s2, 5000) && done_within(&x, 5000),
          "each one is woken and gets in");
    pthread_join(s1.tid, NULL);
    pthread_join(s2.tid, NULL);
    pthread_join(x.tid, NULL);
    CHECK(held_count(l) == 0, "both words back to 0");
    free(l);
}

static void test_walk_one_bucket(void)
{
    printf("\n[test_walk_one_bucket]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, BITS);
    BPHashLock *l = new_locks();
    uint32_t from = 1;
    uint32_t n = number_with_home(&h, 16 * 100 + 7, &from);

    BPHashWalk w;
    bp_hash_walk_lock(&h, l, 1, n, true, &w);
    CHECK(w.lo == 100 && w.hi == 100 && w.low_hi == -1, "X walk holds bucket 100 only");
    CHECK(atomic_load(&l[100].word) == BP_HASH_LOCK_WRITER && held_count(l) == 1,
          "bucket 100 is held in X, nothing else");
    mydb_hash_table_add_frame(&h, 1, n, 42);
    bp_hash_walk_unlock(l, &w);
    CHECK(held_count(l) == 0, "unlock frees it");

    bp_hash_walk_lock(&h, l, 1, n, false, &w);
    CHECK(atomic_load(&l[100].word) == 1 && held_count(l) == 1, "S walk: one reader on bucket 100");
    CHECK(mydb_hash_table_find_frame(&h, 1, n) == 42, "the key is found under it");
    bp_hash_walk_unlock(l, &w);
    CHECK(held_count(l) == 0, "unlock frees it");

    free(l);
    mydb_hash_table_destroy(&h);
}

/* A run that starts near the end of bucket 200 and spills into 201. */
static void test_walk_crosses_bucket(void)
{
    printf("\n[test_walk_crosses_bucket]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, BITS);
    BPHashLock *l = new_locks();
    uint32_t from = 1;
    uint32_t home = 16 * 200 + 14;
    uint32_t k[4];
    for (int i = 0; i < 4; i++) k[i] = number_with_home(&h, home, &from);
    for (int i = 0; i < 3; i++) mydb_hash_table_add_frame(&h, 1, k[i], i);  /* slots 14, 15, 16 */

    BPHashWalk w;
    bp_hash_walk_lock(&h, l, 1, k[3], true, &w);
    CHECK(w.lo == 200 && w.hi == 201 && w.low_hi == -1, "the walk holds buckets 200 and 201");
    CHECK(held_count(l) == 2, "and nothing else");
    mydb_hash_table_add_frame(&h, 1, k[3], 3);   /* slot 16*201 + 1 */
    bp_hash_walk_unlock(l, &w);
    CHECK(held_count(l) == 0, "unlock frees both");

    /* remove the first: the backward shift moves entries across the
     * bucket border, all inside the held run */
    bp_hash_walk_lock(&h, l, 1, k[0], true, &w);
    mydb_hash_table_remove(&h, 1, k[0]);
    bp_hash_walk_unlock(l, &w);
    int ok = mydb_hash_table_find_frame(&h, 1, k[0]) == MYDB_HASH_TABLE_NONE;
    for (int i = 1; i < 4; i++) ok = ok && mydb_hash_table_find_frame(&h, 1, k[i]) == i;
    CHECK(ok, "after a remove across the border every other key is still found");

    free(l);
    mydb_hash_table_destroy(&h);
}

/* A run from slot SLOTS - 2 that wraps to slot 0 and on; then one whose low
 * part covers more than bucket 0. */
static void test_walk_wraps(void)
{
    printf("\n[test_walk_wraps]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, BITS);
    BPHashLock *l = new_locks();
    uint32_t from = 1;
    uint32_t k[5];
    for (int i = 0; i < 5; i++) k[i] = number_with_home(&h, SLOTS - 2, &from);
    for (int i = 0; i < 4; i++) mydb_hash_table_add_frame(&h, 1, k[i], i);  /* last two slots, 0, 1 */

    BPHashWalk w;
    bp_hash_walk_lock(&h, l, 1, k[4], true, &w);
    CHECK(w.low_hi == 0 && w.lo == NB - 1 && w.hi == NB - 1,
          "wrapped walk holds bucket 0 and the last bucket");
    CHECK(held_count(l) == 2 && atomic_load(&l[0].word) == BP_HASH_LOCK_WRITER &&
          atomic_load(&l[NB - 1].word) == BP_HASH_LOCK_WRITER, "both in X, nothing else");
    mydb_hash_table_add_frame(&h, 1, k[4], 4);   /* slot 2 */
    bp_hash_walk_unlock(l, &w);
    CHECK(held_count(l) == 0, "unlock frees both");

    /* fill slots 3 .. 20 with keys at home 3: the run from SLOTS - 2 now goes
     * through bucket 1 (slots 16 .. 31) */
    uint32_t from2 = 1;
    for (int i = 0; i < 18; i++)
        mydb_hash_table_add_frame(&h, 1, number_with_home(&h, 3, &from2), 100 + i);
    bp_hash_walk_lock(&h, l, 1, k[0], false, &w);
    CHECK(w.low_hi == 1 && w.lo == NB - 1 && w.hi == NB - 1,
          "a longer wrapped run holds buckets 0, 1 and the last");
    CHECK(held_count(l) == 3 && atomic_load(&l[1].word) == 1, "all three in S");
    int ok = 1;
    for (int i = 0; i < 5; i++) ok = ok && mydb_hash_table_find_frame(&h, 1, k[i]) == i;
    CHECK(ok, "every wrapped key is found under the walk");
    bp_hash_walk_unlock(l, &w);
    CHECK(held_count(l) == 0, "unlock frees all three");

    free(l);
    mydb_hash_table_destroy(&h);
}

/* ------------------------------------------------------------------ */
/* Which buckets a lookup holds: it stops at the key                    */

/* Run from slot 16*200 + 14: keys in slots 14, 15 (bucket 200) and 16, 17
 * (bucket 201), then an empty slot. */
static void test_find_stops_at_key(void)
{
    printf("\n[test_find_stops_at_key]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, BITS);
    BPHashLock *l = new_locks();
    uint32_t from = 1;
    uint32_t k[5];
    for (int i = 0; i < 5; i++) k[i] = number_with_home(&h, 16 * 200 + 14, &from);
    for (int i = 0; i < 4; i++) mydb_hash_table_add_frame(&h, 1, k[i], 10 + i);

    BPHashWalk w;
    int f = bp_hash_find_frame(&h, l, 1, k[1], &w);
    CHECK(f == 11, "key in the home bucket: its frame");
    CHECK(w.lo == 200 && w.hi == 200 && w.low_hi == -1 && held_count(l) == 1 &&
          atomic_load(&l[200].word) == 1, "holds only bucket 200, in S (the run goes on into 201)");
    bp_hash_walk_unlock(l, &w);
    CHECK(held_count(l) == 0, "unlock frees it");

    f = bp_hash_find_frame(&h, l, 1, k[3], &w);
    CHECK(f == 13, "key in the next bucket: its frame");
    CHECK(w.lo == 200 && w.hi == 201 && held_count(l) == 2, "holds buckets 200 and 201");
    bp_hash_walk_unlock(l, &w);

    f = bp_hash_find_frame(&h, l, 1, k[4], &w);
    CHECK(f == MYDB_HASH_TABLE_NONE, "a key not in the table: NONE");
    CHECK(w.lo == 200 && w.hi == 201 && held_count(l) == 2,
          "a miss holds the whole run to the empty slot, as the full walk does");
    bp_hash_walk_unlock(l, &w);
    CHECK(held_count(l) == 0, "unlock frees both");

    f = bp_hash_find_frame(&h, l, 2, k[0], &w);
    CHECK(f == MYDB_HASH_TABLE_NONE, "same page number, other table id: NONE");
    bp_hash_walk_unlock(l, &w);

    free(l);
    mydb_hash_table_destroy(&h);
}

/* Run from slot SLOTS - 2: keys in the last two slots, 0, 1, then an empty slot 2. */
static void test_find_wraps(void)
{
    printf("\n[test_find_wraps]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, BITS);
    BPHashLock *l = new_locks();
    uint32_t from = 1;
    uint32_t k[5];
    for (int i = 0; i < 5; i++) k[i] = number_with_home(&h, SLOTS - 2, &from);
    for (int i = 0; i < 4; i++) mydb_hash_table_add_frame(&h, 1, k[i], 20 + i);

    BPHashWalk w;
    int f = bp_hash_find_frame(&h, l, 1, k[1], &w);
    CHECK(f == 21 && w.lo == NB - 1 && w.hi == NB - 1 && w.low_hi == -1 && held_count(l) == 1,
          "key in the last slot: found before the end, no wrap, last bucket only");
    bp_hash_walk_unlock(l, &w);

    f = bp_hash_find_frame(&h, l, 1, k[3], &w);
    CHECK(f == 23, "key in slot 1, past the wrap: its frame");
    CHECK(w.low_hi == 0 && w.lo == NB - 1 && w.hi == NB - 1 && held_count(l) == 2 &&
          atomic_load(&l[0].word) == 1 && atomic_load(&l[NB - 1].word) == 1,
          "holds bucket 0 and the last bucket in S");
    bp_hash_walk_unlock(l, &w);
    CHECK(held_count(l) == 0, "unlock frees both");

    /* slots 2 .. 19 filled with keys at home 2: the run now goes through
     * bucket 1, but a hit in slot 1 still stops in bucket 0 */
    uint32_t from2 = 1;
    for (int i = 0; i < 18; i++)
        mydb_hash_table_add_frame(&h, 1, number_with_home(&h, 2, &from2), 100 + i);
    f = bp_hash_find_frame(&h, l, 1, k[3], &w);
    CHECK(f == 23 && w.low_hi == 0 && held_count(l) == 2,
          "a wrapped hit stops at the key: bucket 1 is not taken");
    bp_hash_walk_unlock(l, &w);

    f = bp_hash_find_frame(&h, l, 1, k[4], &w);
    CHECK(f == MYDB_HASH_TABLE_NONE && w.low_hi == 1 && held_count(l) == 3,
          "a wrapped miss walks to the empty slot: buckets 0, 1 and the last");
    bp_hash_walk_unlock(l, &w);
    CHECK(held_count(l) == 0, "unlock frees all three");

    free(l);
    mydb_hash_table_destroy(&h);
}

static void test_lock_all(void)
{
    printf("\n[test_lock_all]\n");
    MydbHashTable h;
    mydb_hash_table_init(&h, BITS);
    BPHashLock *l = new_locks();
    bp_hash_lock_all_s(&h, l);
    CHECK(held_count(l) == (int)NB, "every bucket held");
    bp_hash_lock_all_s(&h, l);
    CHECK(atomic_load(&l[0].word) == 2 && atomic_load(&l[NB - 1].word) == 2,
          "S: two scanners at once");
    bp_hash_unlock_all_s(&h, l);
    bp_hash_unlock_all_s(&h, l);
    CHECK(held_count(l) == 0, "all free again");
    free(l);
    mydb_hash_table_destroy(&h);
}

/* ------------------------------------------------------------------ */
/* Threads: every thread adds, finds and removes its own keys, and looks
 * up the others' keys, all with homes near the end and the start of the
 * table, so runs cross buckets and wrap all the time. A key's frame is
 * its index in keys[], so a lookup can tell a right answer from a
 * wrong one. */

#define T_THREADS      8
#define T_KEYS_EACH    6
#define T_KEYS         (T_THREADS * T_KEYS_EACH)
#define T_ITERS        5000

typedef struct {
    MydbHashTable  h;
    BPHashLock    *locks;
    uint32_t       keys[T_KEYS];
    _Atomic long   wrong;          /* lookups that returned a wrong frame */
} Shared;

typedef struct {
    Shared   *sh;
    int       first;               /* this thread's keys: first .. first + T_KEYS_EACH - 1 */
    unsigned  seed;
} Worker;

static int find_walked(Shared *sh, uint32_t n)
{
    BPHashWalk w;
    bp_hash_walk_lock(&sh->h, sh->locks, 1, n, false, &w);
    int f = mydb_hash_table_find_frame(&sh->h, 1, n);
    bp_hash_walk_unlock(sh->locks, &w);
    return f;
}

/* The lookup the buffer pool uses: stops at the key. */
static int find_early(Shared *sh, uint32_t n)
{
    BPHashWalk w;
    int f = bp_hash_find_frame(&sh->h, sh->locks, 1, n, &w);
    bp_hash_walk_unlock(sh->locks, &w);
    return f;
}

static void *worker_main(void *arg)
{
    Worker *wk = arg;
    Shared *sh = wk->sh;
    for (int it = 0; it < T_ITERS; it++) {
        int ki = wk->first + it % T_KEYS_EACH;
        uint32_t n = sh->keys[ki];
        BPHashWalk w;

        bp_hash_walk_lock(&sh->h, sh->locks, 1, n, true, &w);
        mydb_hash_table_add_frame(&sh->h, 1, n, ki);
        bp_hash_walk_unlock(sh->locks, &w);

        if (find_walked(sh, n) != ki) atomic_fetch_add(&sh->wrong, 1);
        if (find_early(sh, n) != ki) atomic_fetch_add(&sh->wrong, 1);

        /* someone else's key: absent, or found with its own frame, with
         * both lookups */
        int oi = rand_r(&wk->seed) % T_KEYS;
        int f  = find_walked(sh, sh->keys[oi]);
        if (f != MYDB_HASH_TABLE_NONE && f != oi) atomic_fetch_add(&sh->wrong, 1);
        oi = rand_r(&wk->seed) % T_KEYS;
        f  = find_early(sh, sh->keys[oi]);
        if (f != MYDB_HASH_TABLE_NONE && f != oi) atomic_fetch_add(&sh->wrong, 1);

        bp_hash_walk_lock(&sh->h, sh->locks, 1, n, true, &w);
        mydb_hash_table_remove(&sh->h, 1, n);
        bp_hash_walk_unlock(sh->locks, &w);

        if (find_walked(sh, n) != MYDB_HASH_TABLE_NONE) atomic_fetch_add(&sh->wrong, 1);
        if (find_early(sh, n) != MYDB_HASH_TABLE_NONE) atomic_fetch_add(&sh->wrong, 1);
    }
    return NULL;
}

static void test_threads(void)
{
    printf("\n[test_threads]\n");
    static Shared sh;
    mydb_hash_table_init(&sh.h, BITS);
    sh.locks = new_locks();
    atomic_init(&sh.wrong, 0);

    /* homes in the last 6 slots and 0 .. 5, spread over the threads */
    uint32_t from = 1;
    for (int i = 0; i < T_KEYS; i++) {
        uint32_t home = (SLOTS - 6 + (uint32_t)(i % 12)) & (SLOTS - 1);
        sh.keys[i] = number_with_home(&sh.h, home, &from);
    }

    Worker wk[T_THREADS];
    pthread_t t[T_THREADS];
    for (int i = 0; i < T_THREADS; i++) {
        wk[i] = (Worker){ .sh = &sh, .first = i * T_KEYS_EACH, .seed = (unsigned)i + 1 };
        pthread_create(&t[i], NULL, worker_main, &wk[i]);
    }
    for (int i = 0; i < T_THREADS; i++) pthread_join(t[i], NULL);

    CHECK(atomic_load(&sh.wrong) == 0, "no lookup returned a wrong answer");
    int empty = 1;
    for (uint32_t i = 0; i < (1u << BITS); i++)
        if (sh.h.slots[i].id != MYDB_HASH_TABLE_EMPTY_ID) empty = 0;
    CHECK(empty, "every key removed: the table is empty");
    CHECK(held_count(sh.locks) == 0, "no bucket lock left held");

    free(sh.locks);
    mydb_hash_table_destroy(&sh.h);
}

int main(void)
{
    printf("=== test_bp_hash_lock ===\n");
    test_lock_alone();
    test_lock_sleepers();
    test_walk_one_bucket();
    test_walk_crosses_bucket();
    test_walk_wraps();
    test_find_stops_at_key();
    test_find_wraps();
    test_lock_all();
    test_threads();
    printf("\n%d/%d tests passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
