#ifndef BP_FRAME_H
#define BP_FRAME_H

#include <assert.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bp_latch.h"

/*
 * bp_frame.h — one buffer pool frame's key: its state word, which page it
 * holds, its oldest unflushed LSN and its page latch
 * (BP_LATCH_IMPLEMENTATION.pdf, sections 11 and 12).
 *
 * C only. The key uses _Atomic, which C++ does not accept, and the
 * execution engine (C++) reaches buffer_pool.h through pm_api.h ->
 * partition_ctx.h -> storage.h. So buffer_pool.h only names the type and
 * BufferPool holds a pointer to the keys; the fields are defined here,
 * for buffer_pool.c and the tests.
 */

/*
 * The state word: the pin count and the frame's flags in one 64-bit
 * atomic. A pin is a fetch_add, an unpin a fetch_sub, flags are set with
 * fetch_or and cleared with fetch_and, so one load answers "can this
 * frame be evicted" and one CAS can check that and take the pin together.
 *
 * VALID       : the frame is given to a page and is in the page hash.
 * BYTES_VALID : that page's bytes are really in the frame. Between the
 *               two, the frame is promised to the page but not filled.
 * IO_PROGRESS : a read or a write of the frame is going on. Without
 *               BYTES_VALID it is a read, with it a write.
 * DIRTY       : the bytes changed since the page was last written.
 *
 * Bit 35 is kept for CHECKPOINT_REQUIRED and bit 43 for FPI_PENDING;
 * they are defined with the checkpoint and WAL steps that use them.
 * Bits 36..41 and 44..63 are unused. The pin count gets 32 bits, far
 * more than needed, so a fetch_add can never carry into the flags.
 */
#define BP_FRAME_PIN_MASK      0x00000000FFFFFFFFull   /* bits 0..31 */
#define BP_FRAME_PIN_ONE       1ull
#define BP_FRAME_VALID         (1ull << 32)
#define BP_FRAME_BYTES_VALID   (1ull << 33)
#define BP_FRAME_IO_PROGRESS   (1ull << 34)
#define BP_FRAME_DIRTY         (1ull << 42)

static_assert(ATOMIC_LLONG_LOCK_FREE == 2,
              "frame state word must be a lock-free 64-bit atomic");

/*
 * One frame's key, padded to one 64-byte cache line, so two sessions
 * working on two different frames never share a line, and pinning a page
 * then latching it touches one line, not two.
 *
 * oldest_modification is atomic because the checkpoint will read it while
 * scanning frames without latching them. 0 means clean; the WAL sets it
 * when a clean page gets its first change, and it is cleared to 0 after
 * the page is written.
 *
 * The latch protects only the page bytes (pages[i]). It is set up once by
 * bp_init and never reset while the pool lives: clearing a frame clears
 * its state and identity, not its latch.
 */
typedef struct BPFrameKey {
    alignas(64) _Atomic uint64_t state;   /* pin count + flags (above) */
    uint32_t         page_no;             /* which page is loaded here */
    int32_t          table_id;            /* which table it belongs to */
    _Atomic uint64_t oldest_modification; /* 0 = clean */
    BPLatch          latch;               /* 8 bytes, see bp_latch.h */
    uint8_t          pad[32];             /* rest of the cache line */
} BPFrameKey;

static_assert(sizeof(BPFrameKey) == 64, "BPFrameKey must stay one 64-byte cache line");
static_assert(offsetof(BPFrameKey, latch) == 24, "latch sits at offset 24 of the key");

/* Pins on the frame right now. */
static inline uint32_t bp_frame_get_pin_count(BPFrameKey *k)
{
    return (uint32_t)(atomic_load_explicit(&k->state, memory_order_acquire) & BP_FRAME_PIN_MASK);
}

/* True if every bit of `flags` is set in the frame's state. */
static inline bool bp_frame_has(BPFrameKey *k, uint64_t flags)
{
    return (atomic_load_explicit(&k->state, memory_order_acquire) & flags) == flags;
}

#endif /* BP_FRAME_H */
