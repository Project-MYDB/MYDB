/* bp_latch.c: page latch with S, SX and X modes (see bp_latch.h)
 *
 * writer  : a 4-byte futex mutex. SX and X hold it, so at most one
 *           thread is SX or X at a time.
 * readers : bits 0..30 count S holders; bit 31 (WRITER) is set by the
 *           holder of `writer` when it wants X or has it. A new S may
 *           enter only while WRITER is clear. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdalign.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "bp_latch.h"

#define WRITER (1u << 31)

static_assert(sizeof(_Atomic uint32_t) == sizeof(uint32_t),
              "futex needs a plain 32-bit word");
static_assert(alignof(_Atomic uint32_t) >= 4,
              "futex needs 4-byte alignment");
static_assert(sizeof(BPLatch) == 8, "BPLatch must stay 8 bytes");

/* ---- futex: sleep while *addr == val, wake n sleepers on addr ---- */
static void futex_wait(_Atomic uint32_t *addr, uint32_t val)
{
    syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, val, NULL, NULL, 0);
}

static void futex_wake(_Atomic uint32_t *addr, int n)
{
    syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, n, NULL, NULL, 0);
}

/* ---- the 4-byte mutex: 0 = free, 1 = held, 2 = held, maybe waiters ---- */
static bool mx_trylock(_Atomic uint32_t *m)
{
    uint32_t c = 0;
    return atomic_compare_exchange_strong_explicit(m, &c, 1,
               memory_order_acquire, memory_order_relaxed);
}

static void mx_lock(_Atomic uint32_t *m)
{
    uint32_t c = 0;
    if (atomic_compare_exchange_strong_explicit(m, &c, 1,
            memory_order_acquire, memory_order_relaxed))
        return;                                         /* was free */
    if (c != 2)
        c = atomic_exchange_explicit(m, 2, memory_order_acquire);
    while (c != 0) {                                    /* still held */
        futex_wait(m, 2);
        c = atomic_exchange_explicit(m, 2, memory_order_acquire);
    }
}

static void mx_unlock(_Atomic uint32_t *m)
{
    if (atomic_exchange_explicit(m, 0, memory_order_release) == 2)
        futex_wake(m, 1);                               /* wake one waiter */
}

/* ---- S ---- */
static bool s_try(BPLatch *l)
{
    uint32_t readers_val = atomic_load_explicit(&l->readers, memory_order_relaxed);
    while (!(readers_val & WRITER))
        if (atomic_compare_exchange_weak_explicit(&l->readers, &readers_val, readers_val + 1,
                memory_order_acquire, memory_order_relaxed))
            return true;
    return false;                      /* an X holds it or waits for it */
}

static void s_lock(BPLatch *l)
{
    if (s_try(l)) return;
    /* The thread that set WRITER holds `writer`. Sleep on it until X is
     * released; then WRITER is clear and cannot be set while we hold it. */
    mx_lock(&l->writer);
    bool ok = s_try(l);
    assert(ok); (void)ok;
    mx_unlock(&l->writer);
}

static void s_unlock(BPLatch *l)
{
    uint32_t readers_val = atomic_fetch_sub_explicit(&l->readers, 1, memory_order_release);
    if (readers_val == WRITER + 1)              /* last S holder, and an X waits */
        futex_wake(&l->readers, 1);
}

/* ---- X: wait for the S holders already inside to leave ---- */
static void wait_till_readers_gone(BPLatch *l)
{
    uint32_t readers_val;
    while ((readers_val = atomic_load_explicit(&l->readers, memory_order_acquire)) != WRITER)
        futex_wait(&l->readers, readers_val);   /* returns at once if readers_val changed */
}

static void set_writer_and_wait(BPLatch *l)
{
    uint32_t readers_val = atomic_fetch_add_explicit(&l->readers, WRITER, memory_order_acquire);
    if (readers_val != 0)
        wait_till_readers_gone(l);
}

/* ---- public ---- */
void bp_latch_init(BPLatch *l)
{
    atomic_init(&l->writer, 0);
    atomic_init(&l->readers, 0);
}

void bp_latch_lock(BPLatch *l, BPLatchMode mode)
{
    switch (mode) {
    case BP_LATCH_S:
        s_lock(l);
        break;
    case BP_LATCH_SX:
        mx_lock(&l->writer);
        break;
    case BP_LATCH_X:
        mx_lock(&l->writer);
        set_writer_and_wait(l);
        break;
    }
}

bool bp_latch_try_lock(BPLatch *l, BPLatchMode mode)
{
    switch (mode) {
    case BP_LATCH_S:
        return s_try(l);
    case BP_LATCH_SX:
        return mx_trylock(&l->writer);
    case BP_LATCH_X: {
        if (!mx_trylock(&l->writer)) return false;
        uint32_t zero = 0;
        if (atomic_compare_exchange_strong_explicit(&l->readers, &zero, WRITER,
                memory_order_acquire, memory_order_relaxed))
            return true;
        mx_unlock(&l->writer);         /* S holders inside: give up */
        return false;
    }
    }
    return false;
}

void bp_latch_unlock(BPLatch *l, BPLatchMode mode)
{
    switch (mode) {
    case BP_LATCH_S:
        s_unlock(l);
        break;
    case BP_LATCH_SX:
        mx_unlock(&l->writer);
        break;
    case BP_LATCH_X:
        /* clear WRITER first, then unlock: an S thread woken from the
         * mutex must find WRITER already clear */
        atomic_store_explicit(&l->readers, 0, memory_order_release);
        mx_unlock(&l->writer);
        break;
    }
}

void bp_latch_sx_to_x(BPLatch *l)
{
    set_writer_and_wait(l);            /* already hold `writer` */
}

void bp_latch_x_to_sx(BPLatch *l)
{
    /* clear WRITER, keep `writer`: still SX. S threads already asleep on
     * the mutex stay asleep until this SX is released. */
    atomic_store_explicit(&l->readers, 0, memory_order_release);
}
