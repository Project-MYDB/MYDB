#ifndef MYDB_LRU_LIST_H
#define MYDB_LRU_LIST_H

#include "common.h"

/*
 * mydb_lru_list.h — doubly linked list of item numbers, used as an LRU list
 *
 * The items are numbers 0 .. capacity-1 (for the buffer pool, frame
 * numbers), so the links live in two arrays indexed by item: no node is
 * allocated per item, and moving an item is a few writes (T-017).
 * The two arrays are allocated once by mydb_lru_list_init, with the
 * capacity the owning module passes from its own constant (the buffer
 * pool passes BUFFER_POOL_SIZE), and freed by mydb_lru_list_destroy.
 *
 *   head = most-recently-used item (MRU)
 *   tail = least-recently-used item (LRU)
 *   prev[i] = item before i (toward MRU), next[i] = item after i (toward LRU)
 *   MYDB_LRU_LIST_NONE (-1) = no item
 *
 * To walk from LRU to MRU:
 *   for (int i = list->tail; i != MYDB_LRU_LIST_NONE; i = list->prev[i]) ...
 *
 * An item must be in the list at most once. Callers check that; the list
 * does not.
 */

#define MYDB_LRU_LIST_NONE  (-1)

typedef struct {
    int *prev;      /* capacity entries */
    int *next;      /* capacity entries */
    int  head;      /* MRU item, or MYDB_LRU_LIST_NONE when empty */
    int  tail;      /* LRU item, or MYDB_LRU_LIST_NONE when empty */
    int  capacity;  /* items are 0 .. capacity-1 */
} MydbLruList;

/* Allocate the links for items 0 .. capacity-1 and make the list empty.
 * Returns MYDB_ERR if capacity <= 0 or the allocation fails (the list is
 * then left with no arrays, so mydb_lru_list_destroy is still safe).
 * Calling it on a live list without destroy first leaks the old arrays. */
int mydb_lru_list_init(MydbLruList *list, int capacity);

/* Free the links. Safe to call twice, or after a failed init. */
void mydb_lru_list_destroy(MydbLruList *list);

/* Add item at the front (MRU). The item must not be in the list. */
void mydb_lru_list_push_front(MydbLruList *list, int item);

/* Take item out of the list; its neighbours link to each other. */
void mydb_lru_list_remove(MydbLruList *list, int item);

/* Move an item that is already in the list to the front (MRU). */
void mydb_lru_list_move_to_front(MydbLruList *list, int item);

#endif /* MYDB_LRU_LIST_H */
