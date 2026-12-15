
/* bp_latch_mode.h: the three page latch modes (bp_latch.h)
 *
 * On its own so C++ can include it: buffer_pool.h takes a mode in
 * bp_fetch_page / bp_release_page, and the execution engine (C++) reaches
 * buffer_pool.h through storage.h. bp_latch.h itself is C only (_Atomic). */
#ifndef BP_LATCH_MODE_H
#define BP_LATCH_MODE_H

typedef enum {
    BP_LATCH_S,    /* shared: many readers                          */
    BP_LATCH_SX,   /* shared-exclusive: readers ok, no other SX / X */
    BP_LATCH_X     /* exclusive: nobody else                        */
} BPLatchMode;

#endif /* BP_LATCH_MODE_H */
