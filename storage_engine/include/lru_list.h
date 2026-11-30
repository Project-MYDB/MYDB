#ifndef LRU_LIST_H
#define LRU_LIST_H

#include "common.h"

/*
 * lru_list.h — doubly linked list of frame numbers, used as an LRU list
 *
 * The items are numbers 0 .. LRU_LIST_CAPACITY-1 (buffer pool frame
 * numbers), so the links live in two arrays indexed by item: no node is
 * allocated, and moving an item is a few writes (T-017).
 *
 *   head = most-recently-used item (MRU)
 *   tail = least-recently-used item (LRU)
 *   prev[i] = item before i (toward MRU), next[i] = item after i (toward LRU)
 *   LRU_LIST_NONE (-1) = no item
 *
 * To walk from LRU to MRU:
 *   for (int i = list->tail; i != LRU_LIST_NONE; i = list->prev[i]) ...
 *
 * An item must be in the list at most once. Callers check that; the list
 * does not.
 */

#define LRU_LIST_CAPACITY  BUFFER_POOL_SIZE
#define LRU_LIST_NONE      (-1)

typedef struct {
    int prev[LRU_LIST_CAPACITY];
    int next[LRU_LIST_CAPACITY];
    int head;   /* MRU item, or LRU_LIST_NONE when empty */
    int tail;   /* LRU item, or LRU_LIST_NONE when empty */
} LruList;

/* Make the list empty. */
void lru_list_init(LruList *list);

/* Add item at the front (MRU). The item must not be in the list. */
void lru_list_push_front(LruList *list, int item);

/* Take item out of the list; its neighbours link to each other. */
void lru_list_remove(LruList *list, int item);

/* Move an item that is already in the list to the front (MRU). */
void lru_list_move_to_front(LruList *list, int item);

#endif /* LRU_LIST_H */
