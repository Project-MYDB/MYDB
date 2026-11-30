#include "lru_list.h"

void lru_list_init(LruList *list)
{
    /* prev[] / next[] are only read for items in the list, so they need
     * no clearing; an empty list is just no head and no tail. */
    list->head = LRU_LIST_NONE;
    list->tail = LRU_LIST_NONE;
}

void lru_list_push_front(LruList *list, int item)
{
    list->prev[item] = LRU_LIST_NONE;
    list->next[item] = list->head;

    if (list->head != LRU_LIST_NONE) list->prev[list->head] = item;
    else                             list->tail = item;   /* list was empty */
    list->head = item;
}

void lru_list_remove(LruList *list, int item)
{
    int prev = list->prev[item];
    int next = list->next[item];

    /* The neighbour before (or the head) now points past item */
    if (prev != LRU_LIST_NONE) list->next[prev] = next;
    else                       list->head = next;

    /* The neighbour after (or the tail) now points back past item */
    if (next != LRU_LIST_NONE) list->prev[next] = prev;
    else                       list->tail = prev;
}

void lru_list_move_to_front(LruList *list, int item)
{
    if (list->head == item) return;   /* already MRU */
    lru_list_remove(list, item);
    lru_list_push_front(list, item);
}
