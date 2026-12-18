#ifndef BP_HASH_LOCK_H
#define BP_HASH_LOCK_H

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
 * One bucket lock, on its own cache line: two 32-bit words, built like
 * the frame latch (bp_latch.h, after MariaDB's ssux_lock_impl), with S
 * and X only. Chosen by the lock study
 * (Studies/BufferPool/benchmarks/hash_lock_bench/lock_study, variant L5).
 *
 *   word    bits 0..30 count S holders, bit 31 (BP_HASH_LOCK_WRITER)
 *           marks a writer that holds the lock or waits for it. Only the
 *           holder of `writer` sets bit 31.
 *   writer  a futex mutex: 0 free, 1 held, 2 held and maybe sleepers.
 *           X holds it, so at most one thread is X or waiting for X.
 *
 * S adds 1 to word with one fetch_add. If bit 31 was clear it is in; if
 * not, it takes the 1 back out and waits (bp_hash_lock_s_wait). A
 * fetch_add never has to retry, so readers of a hot bucket do not fail
 * against each other the way a CAS loop does. X takes `writer`, adds
 * bit 31, which stops new readers, then waits until the readers already
 * inside have left and word is exactly bit 31. A writer that has set
 * bit 31 cannot be starved by a stream of new readers. Releasing X
 * subtracts bit 31 rather than storing 0, because a reader backing out
 * may have its 1 in the word at that moment.
 *
 * Waiting spins a little, then sleeps on a futex (bp_hash_lock.c). A
 * bucket is held only for a few slot reads, never across I/O or a latch
 * wait, so the wait is usually over within the spin; the futex is for a
 * holder that was descheduled, where spinning or sched_yield() would
 * only take CPU away from it.
 */
typedef struct BPHashLock {
    alignas(64) _Atomic uint32_t word;   /* S holders + BP_HASH_LOCK_WRITER */
    _Atomic uint32_t writer;             /* futex mutex held by X           */
} BPHashLock;

void bp_hash_lock_init(BPHashLock *l);

/* The waiting parts, in bp_hash_lock.c. seen: the word as the failed
 * fetch_add found it. */
void bp_hash_lock_s_wait(BPHashLock *l, uint32_t seen);
void bp_hash_lock_x_wait(BPHashLock *l);
void bp_hash_writer_wait(BPHashLock *l);
void bp_hash_wake(_Atomic uint32_t *addr);

/* An S holder leaving, or a reader backing out: the last one out before
 * a waiting writer wakes it. */
static inline void bp_hash_unlock_s(BPHashLock *l)
{
    if (atomic_fetch_sub_explicit(&l->word, 1, memory_order_release) ==
        BP_HASH_LOCK_WRITER + 1)
        bp_hash_wake(&l->word);
}

/* S: enter only while no writer holds or wants the lock */
static inline void bp_hash_lock_s(BPHashLock *l)
{
    uint32_t w = atomic_fetch_add_explicit(&l->word, 1, memory_order_acquire);
    if (!(w & BP_HASH_LOCK_WRITER)) return;
    bp_hash_unlock_s(l);                 /* back out */
    bp_hash_lock_s_wait(l, w);
}

/* X: take `writer` (no other writer), set bit 31 (no new readers), then
 * wait for the readers already inside to leave */
static inline void bp_hash_lock_x(BPHashLock *l)
{
    uint32_t free_word = 0;
    if (!atomic_compare_exchange_strong_explicit(&l->writer, &free_word, 1,
            memory_order_acquire, memory_order_relaxed))
        bp_hash_writer_wait(l);
    if (atomic_fetch_add_explicit(&l->word, BP_HASH_LOCK_WRITER, memory_order_acquire))
        bp_hash_lock_x_wait(l);
}

/* clear bit 31 first, then free `writer`: a reader woken from `writer`
 * must find bit 31 already clear */
static inline void bp_hash_unlock_x(BPHashLock *l)
{
    atomic_fetch_sub_explicit(&l->word, BP_HASH_LOCK_WRITER, memory_order_release);
    if (atomic_exchange_explicit(&l->writer, 0, memory_order_release) == 2)
        bp_hash_wake(&l->writer);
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
