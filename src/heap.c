#include "heap.h"
#include "util.h"

void heap_init(Heap *h) { h->a = NULL; h->n = h->cap = 0; }
void heap_free(Heap *h) { free(h->a); h->a = NULL; h->n = h->cap = 0; }

void heap_push(Heap *h, float key, int val) {
    GROW(h->a, h->cap, h->n + 1);
    int i = h->n++;
    while (i > 0) {                       /* sift up */
        int p = (i - 1) >> 1;
        if (h->a[p].key <= key) break;
        h->a[i] = h->a[p];
        i = p;
    }
    h->a[i].key = key; h->a[i].val = val;
}

HeapItem heap_pop(Heap *h) {
    HeapItem top = h->a[0];
    HeapItem last = h->a[--h->n];
    int i = 0, n = h->n;
    for (;;) {                            /* sift down */
        int c = 2 * i + 1;
        if (c >= n) break;
        if (c + 1 < n && h->a[c + 1].key < h->a[c].key) c++;
        if (last.key <= h->a[c].key) break;
        h->a[i] = h->a[c];
        i = c;
    }
    if (n) h->a[i] = last;
    return top;
}
