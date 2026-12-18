#ifndef BP_HASH_LOCK_H
#define BP_HASH_LOCK_H

#include <sched.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "cpu_relax.h"
#include "mydb_hash_table.h"

/*
 * bp_hash_lock.h — the buffer pool page hash's bucket locks
 * (BP_LATCH_IMPLEMENTATION.pdf, sections 13 and 18).
 *
 * The page hash (mydb_hash_table) is cut into buckets of 16 consecutive
 * slots, and each bucket has one reader/writer spin lock: bucket k covers
 * slots 16k .. 16k + 15, so the bucket of a slot is slot >> 4. Lookups
 * take bucket locks in S, inserts and removes take them in X.
 *
 * C only, like bp_frame.h: the lock is _Atomic, so buffer_pool.h only
 * names the type and holds a pointer to the locks.
 */

#define BP_HASH_BUCKET_SHIFT 4                        /* 16 slots per bucket */
#define BP_HASH_LOCK_WRITER  (1u << 31)               /* bits 0..30: S holders */

/*
 * One bucket lock: one 32-bit word on its own cache line. Bits 0..30
 * count S holders, bit 31 marks a writer. S adds 1 with a CAS, only while
 * bit 31 is clear. X first claims bit 31 with a CAS, which stops other
 * writers and new readers, then spins until the readers already inside
 * have left and the word is exactly the writer bit. Releasing X stores 0,
 * which is safe because nobody else can change the word then. A writer
 * that has set bit 31 cannot be starved by a stream of new readers.
 *
 * No futex: a bucket lock is held only for a few slot reads or writes,
 * never across I/O or a latch wait. Waiting spins with cpu_relax() for
 * about 100 rounds, then calls sched_yield(), so if the holder was
 * descheduled the waiters give it the CPU back.
 */
typedef struct BPHashLock {
    alignas(64) _Atomic uint32_t word;   /* own cache line */
} BPHashLock;

static inline void bp_hash_wait(int spins)
{
    if (spins < 100) cpu_relax();        /* holder is probably running */
    else             sched_yield();      /* holder may be descheduled  */
}

/* S: enter only while no writer holds or wants the lock */
static inline void bp_hash_lock_s(BPHashLock *l)
{
    for (int spins = 0; ; spins++) {
        uint32_t w = atomic_load_explicit(&l->word, memory_order_relaxed);
        if (!(w & BP_HASH_LOCK_WRITER) &&
            atomic_compare_exchange_weak_explicit(&l->word, &w, w + 1,
                memory_order_acquire, memory_order_relaxed))
            return;
        bp_hash_wait(spins);
    }
}

static inline void bp_hash_unlock_s(BPHashLock *l)
{
    atomic_fetch_sub_explicit(&l->word, 1, memory_order_release);
}

/* X: claim the writer bit (no other writer, no new readers), then wait
 * for the readers already inside to leave */
static inline void bp_hash_lock_x(BPHashLock *l)
{
    for (int spins = 0; ; spins++) {
        uint32_t w = atomic_load_explicit(&l->word, memory_order_relaxed);
        if (!(w & BP_HASH_LOCK_WRITER) &&
            atomic_compare_exchange_weak_explicit(&l->word, &w, w | BP_HASH_LOCK_WRITER,
                memory_order_acquire, memory_order_relaxed))
            break;
        bp_hash_wait(spins);
    }
    for (int spins = 0;
         atomic_load_explicit(&l->word, memory_order_acquire) != BP_HASH_LOCK_WRITER;
         spins++)
        bp_hash_wait(spins);
}

static inline void bp_hash_unlock_x(BPHashLock *l)
{
    atomic_store_explicit(&l->word, 0, memory_order_release);
}

/*
 * Locking a walk. find, add and remove (backward shift) of mydb_hash_table
 * all start at the key's home slot and walk forward to the first empty
 * slot, wrapping at the end. bp_hash_walk_lock locks every bucket of that
 * run, each before any of its slots is read, always in ascending bucket
 * order, so after it returns those three calls are safe to use as they
 * are for that key. Every lock is kept until bp_hash_walk_unlock: letting
 * one go early would be wrong, because a remove could then shift the
 * entry being searched for back into a bucket the lookup already left.
 *
 * The held buckets are always one or two plain ranges:
 *   lo .. hi       from the home bucket up (usually one bucket);
 *   0 .. low_hi    only for a walk that wraps past the last slot.
 * A wrap would mean taking bucket 0 while holding the last one, against
 * the ascending order. So a walk that reaches the end lets everything go
 * and starts again: first buckets 0, 1, ... from slot 0 up to the first
 * empty slot, then from the home bucket (or the one after low_hi, if that
 * is higher) up to the last bucket. It then checks that the run from home
 * is still all covered, and if a change in between made it longer, it
 * goes round again. Wraps are rare: about once per table size of lookups.
 *
 * A lookup does not need the whole run. bp_hash_find_frame walks the
 * same way but stops at the key when it comes before the first empty
 * slot, so it only locks the buckets from home to the key, and it reads
 * the frame from the slot it stopped at instead of searching again with
 * mydb_hash_table_find_frame. That is safe: an entry only moves when a
 * remove shifts it back, and a remove that could move the key needs X on
 * the buckets from the removed key's home to the next empty slot, which
 * always include the key's bucket, held here in S. On a miss it stops at
 * the first empty slot, so it holds what bp_hash_walk_lock would. (On the
 * hash benchmark this "early stop" lookup ran 28 to 37% faster than the
 * full walk plus find_frame on read-only work, and it held 2 or more
 * buckets in 3% of lookups instead of 22%.)
 */
typedef struct {
    uint32_t lo, hi;       /* buckets lo .. hi held */
    int32_t  low_hi;       /* -1, or buckets 0 .. low_hi also held (wrapped) */
    bool     x;            /* held in X (add / remove) or S (find) */
} BPHashWalk;

/* Number of bucket locks for a table: one per 16 slots. */
static inline uint32_t bp_hash_num_buckets(const MydbHashTable *h)
{
    return (h->mask + 1) >> BP_HASH_BUCKET_SHIFT;
}

/* Lock every bucket the walk for (id, number) passes, in S or X. */
void bp_hash_walk_lock(const MydbHashTable *h, BPHashLock *locks,
                       int32_t id, uint32_t number, bool x, BPHashWalk *w);

/* Find the frame of (id, number), or MYDB_HASH_TABLE_NONE, locking in S
 * the buckets from home to the key (or, on a miss, to the first empty
 * slot). Returns with them still held, so the caller can pin the frame
 * before anyone can remove the page; release with bp_hash_walk_unlock. */
int bp_hash_find_frame(const MydbHashTable *h, BPHashLock *locks,
                       int32_t id, uint32_t number, BPHashWalk *w);

/* Unlock what bp_hash_walk_lock or bp_hash_find_frame took. */
void bp_hash_walk_unlock(BPHashLock *locks, BPHashWalk *w);

/* Scanners that read page identities (flush, drop, checkpoint): every
 * bucket in S, in ascending order, then all released. */
void bp_hash_lock_all_s(const MydbHashTable *h, BPHashLock *locks);
void bp_hash_unlock_all_s(const MydbHashTable *h, BPHashLock *locks);

#endif /* BP_HASH_LOCK_H */
