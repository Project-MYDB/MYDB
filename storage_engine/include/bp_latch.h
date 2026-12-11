/* bp_latch.h: page latch with S, SX and X modes, 8 bytes
 *
 * One latch per buffer pool frame, protecting the page bytes. S is for
 * reading, X for changing, SX lets readers stay while keeping out every
 * other SX / X, and can be upgraded to X without deadlock (after
 * MariaDB's ssux_lock_impl). Design: Studies/BP_LATCH_IMPLEMENTATION.pdf,
 * Part 1.
 *    _________________________
 *    | Mode | S   | SX  | X  |
 *    | S    | yes | yes | no |
 *    | SX   | yes | no  | no |
 *    | X    | no  | no  | no |
 *
 *
 * Rules for callers: never latch the same page twice; only SX may be
 * upgraded to X (no S to X); when choosing an eviction victim use only
 * bp_latch_try_lock; never re-init a latch other threads may be using.
 * Linux only (futex). Nothing to destroy: the latch owns nothing. */
#ifndef BP_LATCH_H
#define BP_LATCH_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    BP_LATCH_S,    /* shared: many readers                          */
    BP_LATCH_SX,   /* shared-exclusive: readers ok, no other SX / X */
    BP_LATCH_X     /* exclusive: nobody else                        */
} BPLatchMode;

typedef struct {
    _Atomic uint32_t writer;    /* futex mutex for SX / X: 0 free, 1 held, 2 held + waiters */
    _Atomic uint32_t readers;   /* S count, plus the WRITER bit (31)                        */
} BPLatch;

void bp_latch_init(BPLatch *l);

void bp_latch_lock(BPLatch *l, BPLatchMode mode);      /* waits       */
bool bp_latch_try_lock(BPLatch *l, BPLatchMode mode);  /* never waits */
void bp_latch_unlock(BPLatch *l, BPLatchMode mode);

void bp_latch_sx_to_x(BPLatch *l);   /* upgrade: caller holds SX  */
void bp_latch_x_to_sx(BPLatch *l);   /* downgrade: caller holds X */

#endif /* BP_LATCH_H */
