#include "bp_page_hash.h"

/*
 * Home slot: put table_id in the high 32 bits and page_no in the low 32
 * bits, multiply by 2^64 / golden ratio, keep the top BP_PAGE_HASH_BITS
 * bits ("Fibonacci hashing"). The multiply mixes every input bit into
 * the top bits, so pages 1, 2, 3 of one table land far apart, and page 5
 * of table 1 and page 5 of table 2 do not share a slot.
 */
uint32_t bp_page_hash_home_slot(int32_t table_id, uint32_t page_no)
{
    uint64_t key = ((uint64_t)(uint32_t)table_id << 32) | page_no;
    return (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> (64 - BP_PAGE_HASH_BITS));
}

void bp_page_hash_init(BPPageHash *h)
{
    for (int i = 0; i < BP_PAGE_HASH_SLOTS; i++) {
        h->slots[i].page_no  = 0;
        h->slots[i].table_id = 0;
        h->slots[i].frame    = BP_PAGE_HASH_NONE;
        h->slots[i].reserved = 0;
    }
}

/* Slot index holding (table_id, page_no), or BP_PAGE_HASH_NONE. The table
 * is never full (static_assert in the header), so the walk always meets
 * an empty slot and stops. */
static int find_slot(const BPPageHash *h, int32_t table_id, uint32_t page_no)
{
    uint32_t i = bp_page_hash_home_slot(table_id, page_no);
    for (;;) {
        const BPPageHashSlot *s = &h->slots[i];
        if (s->frame == BP_PAGE_HASH_NONE) return BP_PAGE_HASH_NONE;
        if (s->page_no == page_no && s->table_id == table_id) return (int)i;
        i = (i + 1) & BP_PAGE_HASH_MASK;
    }
}

int bp_page_hash_find(const BPPageHash *h, int32_t table_id, uint32_t page_no)
{
    int i = find_slot(h, table_id, page_no);
    return (i == BP_PAGE_HASH_NONE) ? BP_PAGE_HASH_NONE : h->slots[i].frame;
}

void bp_page_hash_add(BPPageHash *h, int32_t table_id, uint32_t page_no, int frame)
{
    uint32_t i = bp_page_hash_home_slot(table_id, page_no);
    while (h->slots[i].frame != BP_PAGE_HASH_NONE)
        i = (i + 1) & BP_PAGE_HASH_MASK;

    h->slots[i].page_no  = page_no;
    h->slots[i].table_id = table_id;
    h->slots[i].frame    = frame;
}

void bp_page_hash_remove(BPPageHash *h, int32_t table_id, uint32_t page_no)
{
    int found = find_slot(h, table_id, page_no);
    if (found == BP_PAGE_HASH_NONE) return;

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
        j = (j + 1) & BP_PAGE_HASH_MASK;
        BPPageHashSlot *s = &h->slots[j];
        if (s->frame == BP_PAGE_HASH_NONE) break;

        uint32_t home = bp_page_hash_home_slot(s->table_id, s->page_no);
        /* distance walked from home to j, and from the hole to j */
        uint32_t home_to_j = (j - home) & BP_PAGE_HASH_MASK;
        uint32_t hole_to_j = (j - hole) & BP_PAGE_HASH_MASK;
        if (home_to_j >= hole_to_j) {
            h->slots[hole] = *s;
            hole = j;
        }
    }
    h->slots[hole].frame = BP_PAGE_HASH_NONE;
}
