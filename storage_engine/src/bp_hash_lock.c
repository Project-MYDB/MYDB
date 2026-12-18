#define _GNU_SOURCE
#include <assert.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "bp_hash_lock.h"

/*
 * bp_hash_lock.c — locking the buckets a page hash walk passes (see
 * bp_hash_lock.h). The lock's fast paths are inline in the header; its
 * waiting parts are here.
 */

static_assert(sizeof(_Atomic uint32_t) == sizeof(uint32_t),
              "futex needs a plain 32-bit word");

/*
 * Waiting. From the lock study (lock_study, variant L5); the three
 * numbers were picked there, not tuned:
 *   SPIN      rounds of cpu_relax() before sleeping (MariaDB's default
 *             spin count, innodb_sync_spin_loops). Sleeping at once was
 *             the slowest variant: a bucket is usually free again within
 *             a few dozen nanoseconds, and a futex sleep costs microseconds.
 *   GAP_MAX   a reader that finds the writer still waiting for readers to
 *             leave reads the word with growing gaps (1, 2, 4 .. GAP_MAX
 *             pauses), so fewer copies of the line are in the way of the
 *             leaving readers' fetch_sub and of the writer.
 *   STALL     if the reader count has not gone down for this many reads,
 *             a reader inside was probably descheduled: sleep instead of
 *             spinning on.
 */
#define SPIN     30
#define GAP_MAX  32
#define STALL     4

static void futex_wait(_Atomic uint32_t *addr, uint32_t val)
{
    syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, val, NULL, NULL, 0);
}

void bp_hash_wake(_Atomic uint32_t *addr)
{
    syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
}

void bp_hash_lock_init(BPHashLock *l)
{
    atomic_init(&l->word, 0);
    atomic_init(&l->writer, 0);
}

/* Take `writer` after the quick CAS failed: spin, then sleep. While
 * sleepers may exist the mutex word is 2, so the unlock wakes one. */
void bp_hash_writer_wait(BPHashLock *l)
{
    _Atomic uint32_t *m = &l->writer;
    for (int i = 0; i < SPIN; i++) {
        cpu_relax();
        uint32_t free_word = 0;
        if (atomic_load_explicit(m, memory_order_relaxed) == 0 &&
            atomic_compare_exchange_weak_explicit(m, &free_word, 1,
                memory_order_acquire, memory_order_relaxed))
            return;
    }
    while (atomic_exchange_explicit(m, 2, memory_order_acquire) != 0)
        futex_wait(m, 2);
}

/* X holds `writer` and has set bit 31: wait for the readers inside to
 * leave. The last one out wakes us (bp_hash_unlock_s). */
void bp_hash_lock_x_wait(BPHashLock *l)
{
    for (int i = 0; i < SPIN; i++) {
        cpu_relax();
        if (atomic_load_explicit(&l->word, memory_order_acquire) == BP_HASH_LOCK_WRITER)
            return;
    }
    uint32_t w;
    while ((w = atomic_load_explicit(&l->word, memory_order_acquire)) != BP_HASH_LOCK_WRITER)
        futex_wait(&l->word, w);   /* returns at once if the word changed */
}

/*
 * A reader turned away by a writer. seen > bit 31: the writer still
 * waits for readers to leave, so wait with growing gaps; seen == bit 31:
 * the writer holds it, its own work is short, so spin plainly. While
 * waiting only read the word (the line stays shared) and fetch_add again
 * only once bit 31 is clear. After the spin, sleep on `writer`: its
 * holder is the writer, so we wake when it leaves, and while we hold
 * `writer` nobody can set bit 31, so the reader always gets in.
 */
void bp_hash_lock_s_wait(BPHashLock *l, uint32_t seen)
{
    int gap = 1, stall = 0;
    for (int i = 0; i < SPIN; i++) {
        if (seen > BP_HASH_LOCK_WRITER) {
            for (int k = 0; k < gap; k++) cpu_relax();
            if (gap < GAP_MAX) gap *= 2;
        } else {
            cpu_relax();
        }
        uint32_t w = atomic_load_explicit(&l->word, memory_order_relaxed);
        if (!(w & BP_HASH_LOCK_WRITER)) {
            uint32_t got = atomic_fetch_add_explicit(&l->word, 1, memory_order_acquire);
            if (!(got & BP_HASH_LOCK_WRITER)) return;
            bp_hash_unlock_s(l);          /* a writer got in first: back out */
            seen = got;
            stall = 0;
            continue;
        }
        if (w > BP_HASH_LOCK_WRITER && seen > BP_HASH_LOCK_WRITER && w >= seen) {
            if (++stall >= STALL) break;  /* readers not leaving */
        } else {
            stall = 0;
        }
        seen = w;
    }

    uint32_t free_word = 0;
    if (!atomic_compare_exchange_strong_explicit(&l->writer, &free_word, 1,
            memory_order_acquire, memory_order_relaxed))
        bp_hash_writer_wait(l);
    uint32_t got = atomic_fetch_add_explicit(&l->word, 1, memory_order_acquire);
    assert(!(got & BP_HASH_LOCK_WRITER)); (void)got;
    if (atomic_exchange_explicit(&l->writer, 0, memory_order_release) == 2)
        bp_hash_wake(&l->writer);
}

static void lock_one(BPHashLock *locks, uint32_t b, bool x)
{
    if (x) bp_hash_lock_x(&locks[b]);
    else   bp_hash_lock_s(&locks[b]);
}

static void unlock_one(BPHashLock *locks, uint32_t b, bool x)
{
    if (x) bp_hash_unlock_x(&locks[b]);
    else   bp_hash_unlock_s(&locks[b]);
}

/* Is bucket b one of the walk's held buckets? */
static bool walk_holds(const BPHashWalk *w, uint32_t b)
{
    if (w->lo <= b && b <= w->hi) return true;
    return w->low_hi >= 0 && b <= (uint32_t)w->low_hi;
}

/* Nothing held: the upper range is empty (lo > hi), no lower range. */
static void walk_clear(BPHashWalk *w)
{
    w->lo     = 1;
    w->hi     = 0;
    w->low_hi = -1;
}

void bp_hash_walk_unlock(BPHashLock *locks, BPHashWalk *w)
{
    for (uint32_t b = w->lo; b <= w->hi; b++)
        unlock_one(locks, b, w->x);
    for (int32_t b = 0; b <= w->low_hi; b++)
        unlock_one(locks, (uint32_t)b, w->x);
    walk_clear(w);
}

static bool is_key(const MydbHashTableSlot *s, int32_t id, uint32_t number)
{
    return s->number == number && s->id == id;
}

/* Where a walk stops: the first empty slot, or for a lookup also the key. */
static bool walk_stops(const MydbHashTable *h, uint32_t i, int32_t id, uint32_t number,
                       bool at_key)
{
    const MydbHashTableSlot *s = &h->slots[i];
    return s->id == MYDB_HASH_TABLE_EMPTY_ID || (at_key && is_key(s, id, number));
}

/*
 * The walk behind bp_hash_walk_lock and bp_hash_find_frame. at_key false:
 * stop at the first empty slot. at_key true (a lookup): stop at the key
 * if it comes first. Returns the slot it stopped at.
 */
static uint32_t walk_lock(const MydbHashTable *h, BPHashLock *locks,
                          int32_t id, uint32_t number, bool x, bool at_key, BPHashWalk *w)
{
    const uint32_t home  = mydb_hash_table_home_slot(h, id, number);
    const uint32_t hb    = home >> BP_HASH_BUCKET_SHIFT;
    const uint32_t last  = bp_hash_num_buckets(h) - 1;

    /* The usual case: from the home bucket up, one bucket at a time, each
     * locked before its first slot is read, until the walk stops. */
    w->x = x;
    walk_clear(w);
    lock_one(locks, hb, x);
    w->lo = w->hi = hb;
    for (uint32_t i = home; ; ) {
        if (walk_stops(h, i, id, number, at_key)) return i;
        i = (i + 1) & h->mask;
        if (i == 0) break;                          /* the walk wraps */
        uint32_t b = i >> BP_HASH_BUCKET_SHIFT;
        if (b != w->hi) {
            lock_one(locks, b, x);
            w->hi = b;
        }
    }

    /* The walk wraps past the last slot. Let everything go and lock again
     * in ascending order: the low buckets first, then the top ones. */
    for (;;) {
        bp_hash_walk_unlock(locks, w);

        /* buckets 0, 1, ... from slot 0 up to where the walk stops */
        lock_one(locks, 0, x);
        w->low_hi = 0;
        for (uint32_t j = 0; !walk_stops(h, j, id, number, at_key); ) {
            j = (j + 1) & h->mask;
            assert(j != 0);                         /* the table is never full */
            uint32_t b = j >> BP_HASH_BUCKET_SHIFT;
            if ((int32_t)b > w->low_hi) {
                lock_one(locks, b, x);
                w->low_hi = (int32_t)b;
            }
        }

        /* then from the home bucket (or past the low run, if it reached
         * that far) up to the last bucket */
        uint32_t start = hb > (uint32_t)w->low_hi ? hb : (uint32_t)w->low_hi + 1;
        for (uint32_t b = start; b <= last; b++)
            lock_one(locks, b, x);
        if (start <= last) {
            w->lo = start;
            w->hi = last;
        }

        /* Between letting go and locking again the run may have grown
         * past what the low walk covered: walk from home again with
         * everything held, and go round if the stop is not covered. */
        for (uint32_t i = home; ; i = (i + 1) & h->mask) {
            if (!walk_holds(w, i >> BP_HASH_BUCKET_SHIFT)) break;
            if (walk_stops(h, i, id, number, at_key)) return i;
        }
    }
}

void bp_hash_walk_lock(const MydbHashTable *h, BPHashLock *locks,
                       int32_t id, uint32_t number, bool x, BPHashWalk *w)
{
    (void)walk_lock(h, locks, id, number, x, false, w);
}

int bp_hash_find_frame(const MydbHashTable *h, BPHashLock *locks,
                       int32_t id, uint32_t number, BPHashWalk *w)
{
    uint32_t i = walk_lock(h, locks, id, number, false, true, w);
    const MydbHashTableSlot *s = &h->slots[i];
    return s->id == MYDB_HASH_TABLE_EMPTY_ID ? MYDB_HASH_TABLE_NONE : s->value.frame;
}

void bp_hash_lock_all_s(const MydbHashTable *h, BPHashLock *locks)
{
    uint32_t n = bp_hash_num_buckets(h);
    for (uint32_t b = 0; b < n; b++)
        bp_hash_lock_s(&locks[b]);
}

void bp_hash_unlock_all_s(const MydbHashTable *h, BPHashLock *locks)
{
    uint32_t n = bp_hash_num_buckets(h);
    for (uint32_t b = 0; b < n; b++)
        bp_hash_unlock_s(&locks[b]);
}
