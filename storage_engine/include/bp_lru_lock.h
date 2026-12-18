/* bp_lru_lock.h: the spin lock around the buffer pool's LRU list
 *
 * Design: BP_LATCH_IMPLEMENTATION.pdf, section 13. Moving a frame in the
 * list is a handful of integer writes (mydb_lru_list.h), with no
 * allocation and no I/O, so a spin lock fits. It spins on a plain read
 * and tries the exchange only when the lock looks free, so waiting
 * threads share the cache line instead of fighting over it. About 100
 * spins with cpu_relax(), then sched_yield(), so if the holder was
 * descheduled the waiters give it the CPU back.
 *
 * Lock order (section 17): never held together with a bucket lock; while
 * holding it a page latch may be taken only with bp_latch_try_lock.
 *
 * C only, like bp_frame.h: the lock is _Atomic, so buffer_pool.h only
 * names the type and holds a pointer to it. */
#ifndef BP_LRU_LOCK_H
#define BP_LRU_LOCK_H

#include <sched.h>
#include <stdalign.h>
#include <stdatomic.h>

#include "cpu_relax.h"

typedef struct BPLruLock {
    alignas(64) _Atomic int word;        /* 0 free, 1 held; own cache line */
} BPLruLock;

static inline void bp_lru_lock(BPLruLock *l)
{
    for (int spins = 0; ; spins++) {
        if (!atomic_load_explicit(&l->word, memory_order_relaxed) &&
            !atomic_exchange_explicit(&l->word, 1, memory_order_acquire))
            return;
        if (spins < 100) cpu_relax();    /* holder is probably running */
        else             sched_yield();  /* holder may be descheduled  */
    }
}

static inline void bp_lru_unlock(BPLruLock *l)
{
    atomic_store_explicit(&l->word, 0, memory_order_release);
}

#endif /* BP_LRU_LOCK_H */
