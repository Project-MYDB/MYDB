#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#include "bp_latch.h"

/*
 * test_bp_latch — the page latch (BP_LATCH_IMPLEMENTATION.pdf, Part 1):
 * which modes mix, upgrade and downgrade, the three blocking cases, and
 * many threads reading and changing shared counters under the latch
 * (run it under TSan too: the counters are plain, so a latch that lets a
 * reader and a writer in together shows up as a data race).
 */

#define WRITER_BIT (1u << 31)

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

/* A broken latch can leave a thread asleep forever: report it as a FAIL
 * and stop, instead of hanging in pthread_join. */
static void give_up(const char *why)
{
    printf("  FAIL: %s, a thread never returned; stopping\n", why);
    printf("\n%d/%d tests passed\n", tests_passed, tests_run + 1);
    fflush(stdout);
    _exit(1);
}

/* True when both words are back to 0: nobody holds or waits. */
static bool latch_free(BPLatch *l)
{
    return atomic_load(&l->writer) == 0 && atomic_load(&l->readers) == 0;
}

/* ------------------------------------------------------------------ */
/* One thread taking the latch in `mode` (and, for SX, upgrading to X);
 * done flips to 1 once it holds what it asked for. It then waits for
 * `release` before unlocking, so the main thread can look at it. */

typedef struct {
    BPLatch      *l;
    BPLatchMode   mode;
    bool          upgrade;      /* SX, then bp_latch_sx_to_x */
    _Atomic int   done;
    _Atomic int   release;
    pthread_t     tid;
} Locker;

static void *locker_main(void *arg)
{
    Locker *k = arg;
    bp_latch_lock(k->l, k->mode);
    if (k->upgrade) bp_latch_sx_to_x(k->l);
    atomic_store(&k->done, 1);
    while (!atomic_load(&k->release)) sleep_ms(1);
    bp_latch_unlock(k->l, k->upgrade ? BP_LATCH_X : k->mode);
    return NULL;
}

static void start_locker(Locker *k, BPLatch *l, BPLatchMode mode, bool upgrade)
{
    k->l       = l;
    k->mode    = mode;
    k->upgrade = upgrade;
    atomic_init(&k->done, 0);
    atomic_init(&k->release, 0);
    pthread_create(&k->tid, NULL, locker_main, k);
}

/* Waits up to ms for the locker to get the latch; 1 if it did. */
static int gets_it_within(Locker *k, long ms)
{
    for (long t = 0; t < ms; t++) {
        if (atomic_load(&k->done)) return 1;
        sleep_ms(1);
    }
    return atomic_load(&k->done);
}

static void finish_locker(Locker *k, const char *why)
{
    if (!gets_it_within(k, 5000)) give_up(why);
    atomic_store(&k->release, 1);
    pthread_join(k->tid, NULL);
}

/* ------------------------------------------------------------------ */

/* Every pair of modes through try_lock, matching the table in bp_latch.h. */
static void test_modes_mix(void)
{
    printf("\n[test_modes_mix]\n");
    BPLatch l;
    bp_latch_init(&l);
    CHECK(latch_free(&l), "init leaves both words 0");

    /* S held */
    CHECK(bp_latch_try_lock(&l, BP_LATCH_S), "S on a free latch");
    CHECK(bp_latch_try_lock(&l, BP_LATCH_S), "S + S");
    CHECK(atomic_load(&l.readers) == 2, "two S holders counted");
    CHECK(bp_latch_try_lock(&l, BP_LATCH_SX), "S + SX");
    bp_latch_unlock(&l, BP_LATCH_SX);
    CHECK(!bp_latch_try_lock(&l, BP_LATCH_X), "S + X refused");
    CHECK(atomic_load(&l.writer) == 0 && atomic_load(&l.readers) == 2,
          "a refused X try leaves nothing behind");
    bp_latch_unlock(&l, BP_LATCH_S);
    bp_latch_unlock(&l, BP_LATCH_S);
    CHECK(latch_free(&l), "free after both S unlock");

    /* SX held */
    CHECK(bp_latch_try_lock(&l, BP_LATCH_SX), "SX on a free latch");
    CHECK(bp_latch_try_lock(&l, BP_LATCH_S), "SX + S");
    bp_latch_unlock(&l, BP_LATCH_S);
    CHECK(!bp_latch_try_lock(&l, BP_LATCH_SX), "SX + SX refused");
    CHECK(!bp_latch_try_lock(&l, BP_LATCH_X), "SX + X refused");
    bp_latch_unlock(&l, BP_LATCH_SX);
    CHECK(latch_free(&l), "free after SX unlock");

    /* X held */
    CHECK(bp_latch_try_lock(&l, BP_LATCH_X), "X on a free latch");
    CHECK(atomic_load(&l.readers) == WRITER_BIT, "X sets the WRITER bit");
    CHECK(!bp_latch_try_lock(&l, BP_LATCH_S), "X + S refused");
    CHECK(!bp_latch_try_lock(&l, BP_LATCH_SX), "X + SX refused");
    CHECK(!bp_latch_try_lock(&l, BP_LATCH_X), "X + X refused");
    bp_latch_unlock(&l, BP_LATCH_X);
    CHECK(latch_free(&l), "free after X unlock");

    /* the waiting versions on a free latch */
    bp_latch_lock(&l, BP_LATCH_X);
    bp_latch_unlock(&l, BP_LATCH_X);
    bp_latch_lock(&l, BP_LATCH_SX);
    bp_latch_unlock(&l, BP_LATCH_SX);
    bp_latch_lock(&l, BP_LATCH_S);
    bp_latch_unlock(&l, BP_LATCH_S);
    CHECK(latch_free(&l), "lock / unlock in each mode leaves the latch free");
}

/* SX -> X -> SX -> release, with S coming and going around it. */
static void test_upgrade_downgrade(void)
{
    printf("\n[test_upgrade_downgrade]\n");
    BPLatch l;
    bp_latch_init(&l);

    bp_latch_lock(&l, BP_LATCH_SX);
    bp_latch_sx_to_x(&l);
    CHECK(atomic_load(&l.readers) == WRITER_BIT, "upgrade with no S: X at once");
    CHECK(!bp_latch_try_lock(&l, BP_LATCH_S), "after upgrade, S refused");

    bp_latch_x_to_sx(&l);
    CHECK(atomic_load(&l.readers) == 0 && atomic_load(&l.writer) != 0,
          "downgrade clears WRITER, keeps the mutex");
    CHECK(bp_latch_try_lock(&l, BP_LATCH_S), "after downgrade, S allowed");
    CHECK(!bp_latch_try_lock(&l, BP_LATCH_SX), "after downgrade, SX still refused");
    bp_latch_unlock(&l, BP_LATCH_S);
    bp_latch_unlock(&l, BP_LATCH_SX);
    CHECK(latch_free(&l), "free after the SX release");
}

/* X waits for the S holders already inside, and keeps new S out meanwhile. */
static void test_x_waits_for_s(void)
{
    printf("\n[test_x_waits_for_s]\n");
    BPLatch l;
    bp_latch_init(&l);
    bp_latch_lock(&l, BP_LATCH_S);
    bp_latch_lock(&l, BP_LATCH_S);

    Locker x;
    start_locker(&x, &l, BP_LATCH_X, false);
    CHECK(!gets_it_within(&x, 50), "X does not get in while two S are held");
    CHECK(atomic_load(&l.readers) == WRITER_BIT + 2, "X waits with WRITER set");
    CHECK(!bp_latch_try_lock(&l, BP_LATCH_S), "a new S is refused while X waits");

    bp_latch_unlock(&l, BP_LATCH_S);
    CHECK(!gets_it_within(&x, 50), "still waiting with one S left");
    bp_latch_unlock(&l, BP_LATCH_S);
    CHECK(gets_it_within(&x, 5000), "X gets in once the last S leaves");
    finish_locker(&x, "X after the S holders left");
    CHECK(latch_free(&l), "free at the end");
}

/* S waits while X is held, on the mutex, and gets in after the unlock. */
static void test_s_waits_for_x(void)
{
    printf("\n[test_s_waits_for_x]\n");
    BPLatch l;
    bp_latch_init(&l);
    bp_latch_lock(&l, BP_LATCH_X);

    Locker s1, s2;
    start_locker(&s1, &l, BP_LATCH_S, false);
    start_locker(&s2, &l, BP_LATCH_S, false);
    CHECK(!gets_it_within(&s1, 50) && !atomic_load(&s2.done), "S waits while X is held");

    bp_latch_unlock(&l, BP_LATCH_X);
    CHECK(gets_it_within(&s1, 5000) && gets_it_within(&s2, 5000),
          "both waiting S get in after the X unlock");
    CHECK(atomic_load(&l.readers) == 2, "both are counted as S holders");
    finish_locker(&s1, "first S after X");
    finish_locker(&s2, "second S after X");
    CHECK(latch_free(&l), "free at the end");
}

/* An SX holder upgrading to X waits for the S holders, without deadlock. */
static void test_upgrade_waits_for_s(void)
{
    printf("\n[test_upgrade_waits_for_s]\n");
    BPLatch l;
    bp_latch_init(&l);
    bp_latch_lock(&l, BP_LATCH_S);

    Locker u;
    start_locker(&u, &l, BP_LATCH_SX, true);
    CHECK(!gets_it_within(&u, 50), "SX -> X waits while an S is held");
    CHECK(atomic_load(&l.readers) == WRITER_BIT + 1, "upgrade waits with WRITER set");
    bp_latch_unlock(&l, BP_LATCH_S);
    CHECK(gets_it_within(&u, 5000), "upgrade finishes once the S leaves");
    finish_locker(&u, "upgrade after S left");
    CHECK(latch_free(&l), "free at the end");
}

/* SX waits for another SX, and X waits for an SX. */
static void test_sx_excludes_sx_and_x(void)
{
    printf("\n[test_sx_excludes_sx_and_x]\n");
    BPLatch l;
    bp_latch_init(&l);
    bp_latch_lock(&l, BP_LATCH_SX);

    Locker sx, x;
    start_locker(&sx, &l, BP_LATCH_SX, false);
    start_locker(&x, &l, BP_LATCH_X, false);
    CHECK(!gets_it_within(&sx, 50) && !atomic_load(&x.done),
          "SX and X wait while an SX is held");
    bp_latch_unlock(&l, BP_LATCH_SX);
    /* one of them gets in first, the other after it releases */
    for (long t = 0; t < 5000 && !atomic_load(&sx.done) && !atomic_load(&x.done); t++)
        sleep_ms(1);
    CHECK(atomic_load(&sx.done) + atomic_load(&x.done) == 1, "exactly one gets in");
    Locker *first  = atomic_load(&sx.done) ? &sx : &x;
    Locker *second = first == &sx ? &x : &sx;
    finish_locker(first, "first of SX / X");
    finish_locker(second, "second of SX / X");
    CHECK(latch_free(&l), "free at the end");
}

/* ------------------------------------------------------------------ */
/* Stress: threads read four plain counters under S and check they are
 * equal, bump all four under X, and read then bump them through SX -> X
 * -> SX. A reader seeing them unequal saw a half-done write. */

#define STRESS_THREADS 8
#define STRESS_ITERS   50000

typedef struct {
    BPLatch      l;
    uint64_t     c[4];          /* plain: only the latch protects them */
    _Atomic long torn;          /* reads that saw unequal counters */
    _Atomic long try_bumps;     /* writes made through try_lock(X) */
} Stress;

static bool counters_equal(const Stress *s)
{
    return s->c[0] == s->c[1] && s->c[1] == s->c[2] && s->c[2] == s->c[3];
}

static void bump(Stress *s)
{
    for (int i = 0; i < 4; i++) s->c[i]++;
}

static void *stress_main(void *arg)
{
    Stress *s = arg;
    for (int i = 0; i < STRESS_ITERS; i++) {
        switch (i % 5) {
        case 0:
        case 1:                                     /* reader */
            bp_latch_lock(&s->l, BP_LATCH_S);
            if (!counters_equal(s)) atomic_fetch_add(&s->torn, 1);
            bp_latch_unlock(&s->l, BP_LATCH_S);
            break;
        case 2:                                     /* writer */
            bp_latch_lock(&s->l, BP_LATCH_X);
            bump(s);
            bp_latch_unlock(&s->l, BP_LATCH_X);
            break;
        case 3:                                     /* SX: read, upgrade, write, downgrade */
            bp_latch_lock(&s->l, BP_LATCH_SX);
            if (!counters_equal(s)) atomic_fetch_add(&s->torn, 1);
            bp_latch_sx_to_x(&s->l);
            bump(s);
            bp_latch_x_to_sx(&s->l);
            if (!counters_equal(s)) atomic_fetch_add(&s->torn, 1);
            bp_latch_unlock(&s->l, BP_LATCH_SX);
            break;
        case 4:                                     /* try versions: S, or X when S fails */
            if (bp_latch_try_lock(&s->l, BP_LATCH_S)) {
                if (!counters_equal(s)) atomic_fetch_add(&s->torn, 1);
                bp_latch_unlock(&s->l, BP_LATCH_S);
            } else if (bp_latch_try_lock(&s->l, BP_LATCH_X)) {
                bump(s);
                bp_latch_unlock(&s->l, BP_LATCH_X);
                atomic_fetch_add(&s->try_bumps, 1);
            }
            break;
        }
    }
    return NULL;
}

/* Every thread writes in cases 2 and 3 of each 5 iterations, plus the
 * writes case 4 made through try_lock(X), counted as they happen. */
static void test_stress(void)
{
    printf("\n[test_stress]\n");
    static Stress s;
    bp_latch_init(&s.l);
    atomic_init(&s.torn, 0);
    atomic_init(&s.try_bumps, 0);

    pthread_t t[STRESS_THREADS];
    for (int i = 0; i < STRESS_THREADS; i++) pthread_create(&t[i], NULL, stress_main, &s);
    for (int i = 0; i < STRESS_THREADS; i++) pthread_join(t[i], NULL);

    uint64_t expect = (uint64_t)STRESS_THREADS * 2 * (STRESS_ITERS / 5)
                    + (uint64_t)atomic_load(&s.try_bumps);
    CHECK(atomic_load(&s.torn) == 0, "no reader saw a half-done write");
    CHECK(counters_equal(&s), "the four counters end equal");
    CHECK(s.c[0] == expect, "every write counted: none lost");
    CHECK(latch_free(&s.l), "latch free after all threads finish");
}

int main(void)
{
    printf("=== test_bp_latch ===\n");
    test_modes_mix();
    test_upgrade_downgrade();
    test_x_waits_for_s();
    test_s_waits_for_x();
    test_upgrade_waits_for_s();
    test_sx_excludes_sx_and_x();
    test_stress();
    printf("\n%d/%d tests passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
