#ifndef MYDB_HASH_TABLE_H
#define MYDB_HASH_TABLE_H

#include <assert.h>    /* static_assert */
#include <stdalign.h>  /* alignas */

#include "common.h"

/*
 * mydb_hash_table.h — hash table from an (id, number) pair to a value
 *
 * The key is two numbers: for the buffer pool it is (table_id, page_no)
 * and the value is a frame. The value is a union so other owners can
 * store a pointer instead: the storage engine's open-table cache maps
 * (table_id, 0) to the table's DiskManager (find_ptr / add_ptr). One
 * table uses one kind of value only.
 *
 * id 0 marks an empty slot, so a key's id must be 1 or more (add asserts
 * it). Table ids and schema ids start at 1 (partition.c, cat_create).
 * The value is then free: any frame number, or any pointer but NULL
 * (find_ptr returns NULL for "not found").
 *
 * Open addressing with linear probing: an entry lives in the slot array
 * itself. If its slot is taken, it goes in the next free slot after
 * it (wrapping at the end). A lookup starts at the home slot and walks
 * forward until it finds the key or an empty slot; an empty slot means
 * "the key is not here".
 *
 * Size: 2^bits slots, chosen by the owner and passed to
 * mydb_hash_table_init from its own constant; init allocates the slots,
 * mydb_hash_table_destroy frees them. The owner must keep at least half
 * the slots empty (at least twice as many slots as it ever has entries),
 * so a lookup stops after 1.5 slots on average for a hit and 2.5 for a
 * miss, and every walk meets an empty slot. The buffer pool uses
 * 2^14 = 16384 slots for its 4096 frames: 16384 x 16 B = 256 KB, with a
 * static_assert in buffer_pool.h. A power of two, so the slot is picked
 * with a shift, not a division.
 *
 * Remove uses backward shift: the entries after the removed one are
 * moved back into the hole where needed, so no lookup ever stops early
 * at a hole that used to hold an entry (no "deleted" markers).
 *
 * The caller (e.g. the buffer pool) makes sure a key is added at most
 * once and only removed when present.
 */

#define MYDB_HASH_TABLE_NONE      (-1)   /* not found (find_frame) */
#define MYDB_HASH_TABLE_EMPTY_ID  0      /* id of an empty slot; keys use ids >= 1 */
#define MYDB_HASH_TABLE_MAX_BITS  30

/* One slot. id == MYDB_HASH_TABLE_EMPTY_ID means the slot is empty. */
typedef struct {
    alignas(16) uint32_t number;   /* page_no for the buffer pool */
    int32_t  id;                   /* table_id for the buffer pool; 0 = empty slot */
    union {
        int32_t  frame;            /* buffer pool frame */
        void    *ptr;              /* open-table cache: the DiskManager */
    } value;                       /* 8 bytes: the slot stays 16 bytes */
} MydbHashTableSlot;

static_assert(sizeof(MydbHashTableSlot) == 16, "MydbHashTableSlot must stay 16 bytes");

typedef struct {
    MydbHashTableSlot *slots;   /* 2^bits slots */
    uint32_t           bits;
    uint32_t           mask;    /* 2^bits - 1 */
} MydbHashTable;

/* Allocate 2^bits slots and make every slot empty. Returns MYDB_ERR if
 * bits is 0 or above MYDB_HASH_TABLE_MAX_BITS, or the allocation fails
 * (the table is then left with no slots, so destroy is still safe).
 * Calling it on a live table without destroy first leaks the old slots. */
int mydb_hash_table_init(MydbHashTable *h, uint32_t bits);

/* Free the slots. Safe to call twice, or after a failed init. */
void mydb_hash_table_destroy(MydbHashTable *h);

/* Return the frame stored for (id, number), or MYDB_HASH_TABLE_NONE. */
int mydb_hash_table_find_frame(const MydbHashTable *h, int32_t id, uint32_t number);

/* Record that (id, number) is in frame. id must be 1 or more, and the
 * key must not be in the table already. */
void mydb_hash_table_add_frame(MydbHashTable *h, int32_t id, uint32_t number, int32_t frame);

/* Return the pointer stored for (id, number), or NULL if it is not in
 * the table. */
void *mydb_hash_table_find_ptr(const MydbHashTable *h, int32_t id, uint32_t number);

/* Record that (id, number) maps to ptr. id must be 1 or more, ptr not
 * NULL, and the key must not be in the table already. */
void mydb_hash_table_add_ptr(MydbHashTable *h, int32_t id, uint32_t number, void *ptr);

/* Forget (id, number). Does nothing if it is not in the table. */
void mydb_hash_table_remove(MydbHashTable *h, int32_t id, uint32_t number);

/* The slot where a lookup for (id, number) starts. Exposed so tests can
 * build keys that collide. */
uint32_t mydb_hash_table_home_slot(const MydbHashTable *h, int32_t id, uint32_t number);

#endif /* MYDB_HASH_TABLE_H */
