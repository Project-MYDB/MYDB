#include <assert.h>
#include <stdlib.h>

#include "mydb_hash_table.h"

/*
 * Home slot: put id in the high 32 bits and number in the low 32 bits,
 * multiply by 2^64 / golden ratio, keep the top h->bits bits
 * ("Fibonacci hashing"). The multiply mixes every input bit into the top
 * bits, so pages 1, 2, 3 of one table land far apart, and page 5 of
 * table 1 and page 5 of table 2 do not share a slot.
 */
uint32_t mydb_hash_table_home_slot(const MydbHashTable *h, int32_t id, uint32_t number)
{
    uint64_t key = ((uint64_t)(uint32_t)id << 32) | number;
    return (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> (64 - h->bits));
}

int mydb_hash_table_init(MydbHashTable *h, uint32_t bits)
{
    h->slots = NULL;
    h->bits  = 0;
    h->mask  = 0;
    if (bits == 0 || bits > MYDB_HASH_TABLE_MAX_BITS) return MYDB_ERR;

    /* The slot is alignas(16); aligned_alloc keeps that (the size is a
     * multiple of 16, as aligned_alloc requires). */
    size_t n = (size_t)1 << bits;
    h->slots = aligned_alloc(alignof(MydbHashTableSlot), n * sizeof(MydbHashTableSlot));
    if (!h->slots) return MYDB_ERR;
    h->bits = bits;
    h->mask = (uint32_t)(n - 1);

    for (size_t i = 0; i < n; i++) {
        h->slots[i].number    = 0;
        h->slots[i].id        = MYDB_HASH_TABLE_EMPTY_ID;
        h->slots[i].value.ptr = NULL;   /* clears all 8 value bytes */
    }
    return MYDB_OK;
}

void mydb_hash_table_destroy(MydbHashTable *h)
{
    free(h->slots);
    h->slots = NULL;
    h->bits  = 0;
    h->mask  = 0;
}

/* Slot index holding (id, number), or MYDB_HASH_TABLE_NONE. The owner
 * keeps the table at most half full (see the header), so the walk always
 * meets an empty slot and stops. */
static int find_slot(const MydbHashTable *h, int32_t id, uint32_t number)
{
    uint32_t i = mydb_hash_table_home_slot(h, id, number);
    for (;;) {
        const MydbHashTableSlot *s = &h->slots[i];
        if (s->id == MYDB_HASH_TABLE_EMPTY_ID) return MYDB_HASH_TABLE_NONE;
        if (s->number == number && s->id == id) return (int)i;
        i = (i + 1) & h->mask;
    }
}

int mydb_hash_table_find_frame(const MydbHashTable *h, int32_t id, uint32_t number)
{
    int i = find_slot(h, id, number);
    return (i == MYDB_HASH_TABLE_NONE) ? MYDB_HASH_TABLE_NONE : h->slots[i].value.frame;
}

/* The first empty slot from (id, number)'s home slot on: where a new
 * key goes. The table is at most half full, so there is one. */
static uint32_t free_slot(const MydbHashTable *h, int32_t id, uint32_t number)
{
    uint32_t i = mydb_hash_table_home_slot(h, id, number);
    while (h->slots[i].id != MYDB_HASH_TABLE_EMPTY_ID)
        i = (i + 1) & h->mask;
    return i;
}

void mydb_hash_table_add_frame(MydbHashTable *h, int32_t id, uint32_t number, int32_t frame)
{
    assert(id != MYDB_HASH_TABLE_EMPTY_ID);
    uint32_t i = free_slot(h, id, number);

    h->slots[i].number      = number;
    h->slots[i].id          = id;
    h->slots[i].value.frame = frame;
}

void *mydb_hash_table_find_ptr(const MydbHashTable *h, int32_t id, uint32_t number)
{
    int i = find_slot(h, id, number);
    return (i == MYDB_HASH_TABLE_NONE) ? NULL : h->slots[i].value.ptr;
}

void mydb_hash_table_add_ptr(MydbHashTable *h, int32_t id, uint32_t number, void *ptr)
{
    assert(id != MYDB_HASH_TABLE_EMPTY_ID);
    assert(ptr != NULL);
    uint32_t i = free_slot(h, id, number);

    h->slots[i].number    = number;
    h->slots[i].id        = id;
    h->slots[i].value.ptr = ptr;
}

void mydb_hash_table_remove(MydbHashTable *h, int32_t id, uint32_t number)
{
    if (id == MYDB_HASH_TABLE_EMPTY_ID) return;   /* never stored */
    int found = find_slot(h, id, number);
    if (found == MYDB_HASH_TABLE_NONE) return;

    /*
     * Backward shift. `hole` is the empty slot. Walk the entries after
     * it up to the next empty slot. An entry at j may move into the hole
     * only if its home slot is not between the hole and j: then a lookup
     * for it, starting at home, still passes the hole on its way to j,
     * so it finds the entry in the hole. Each move makes a new hole at j.
     */
    uint32_t hole = (uint32_t)found;
    uint32_t j    = hole;
    for (;;) {
        j = (j + 1) & h->mask;
        MydbHashTableSlot *s = &h->slots[j];
        if (s->id == MYDB_HASH_TABLE_EMPTY_ID) break;

        uint32_t home = mydb_hash_table_home_slot(h, s->id, s->number);
        /* distance walked from home to j, and from the hole to j */
        uint32_t home_to_j = (j - home) & h->mask;
        uint32_t hole_to_j = (j - hole) & h->mask;
        if (home_to_j >= hole_to_j) {
            h->slots[hole] = *s;
            hole = j;
        }
    }
    h->slots[hole].id        = MYDB_HASH_TABLE_EMPTY_ID;
    h->slots[hole].number    = 0;
    h->slots[hole].value.ptr = NULL;
}
