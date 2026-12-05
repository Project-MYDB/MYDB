#include <assert.h>
#include <stdlib.h>

#include "mydb_lru_list.h"

int mydb_lru_list_init(MydbLruList *list, int capacity)
{
    list->prev     = NULL;
    list->next     = NULL;
    list->head     = MYDB_LRU_LIST_NONE;
    list->tail     = MYDB_LRU_LIST_NONE;
    list->capacity = 0;
    if (capacity <= 0) return MYDB_ERR;

    /* prev[] / next[] are only read for items in the list, so they need
     * no clearing; an empty list is just no head and no tail. */
    list->prev = malloc((size_t)capacity * sizeof(int));
    list->next = malloc((size_t)capacity * sizeof(int));
    if (!list->prev || !list->next) {
        mydb_lru_list_destroy(list);
        return MYDB_ERR;
    }
    list->capacity = capacity;
    return MYDB_OK;
}

void mydb_lru_list_destroy(MydbLruList *list)
{
    free(list->prev);
    free(list->next);
    list->prev     = NULL;
    list->next     = NULL;
    list->head     = MYDB_LRU_LIST_NONE;
    list->tail     = MYDB_LRU_LIST_NONE;
    list->capacity = 0;
}

void mydb_lru_list_push_front(MydbLruList *list, int item)
{
    assert(item >= 0 && item < list->capacity);
    list->prev[item] = MYDB_LRU_LIST_NONE;
    list->next[item] = list->head;

    if (list->head != MYDB_LRU_LIST_NONE) list->prev[list->head] = item;
    else                                  list->tail = item;   /* list was empty */
    list->head = item;
}

void mydb_lru_list_remove(MydbLruList *list, int item)
{
    assert(item >= 0 && item < list->capacity);
    int prev = list->prev[item];
    int next = list->next[item];

    /* The neighbour before (or the head) now points past item */
    if (prev != MYDB_LRU_LIST_NONE) list->next[prev] = next;
    else                            list->head = next;

    /* The neighbour after (or the tail) now points back past item */
    if (next != MYDB_LRU_LIST_NONE) list->prev[next] = prev;
    else                            list->tail = prev;
}

void mydb_lru_list_move_to_front(MydbLruList *list, int item)
{
    if (list->head == item) return;   /* already MRU */
    mydb_lru_list_remove(list, item);
    mydb_lru_list_push_front(list, item);
}
