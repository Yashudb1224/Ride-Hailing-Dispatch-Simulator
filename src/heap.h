/* Binary min-heap of (key, value) pairs: the priority queue behind
 * Dijkstra, A*, and best-first quadtree search.
 * Uses "lazy deletion": a node may be pushed again with a smaller key and
 * the stale copy is skipped when popped. Push and pop are O(log n). */
#ifndef HEAP_H
#define HEAP_H

typedef struct { float key; int val; } HeapItem;
typedef struct { HeapItem *a; int n, cap; } Heap;

void heap_init(Heap *h);
void heap_free(Heap *h);
static inline void heap_clear(Heap *h) { h->n = 0; }
void heap_push(Heap *h, float key, int val);
HeapItem heap_pop(Heap *h);   /* caller checks h->n > 0 first */

#endif
