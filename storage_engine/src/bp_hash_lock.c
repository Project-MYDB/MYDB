#include <assert.h>

#include "bp_hash_lock.h"

/*
 * bp_hash_lock.c — locking the buckets a page hash walk passes (see
 * bp_hash_lock.h). The lock itself is inline in the header.
 */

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
