/* FIFO queue as a growable ring buffer: incoming ride requests wait here
 * so the oldest request is served first. Push and pop are O(1). */
#ifndef RINGQ_H
#define RINGQ_H

#include "util.h"

typedef struct { int *a; int cap, head, n; } RingQ;

static inline void rq_init(RingQ *q) { q->cap = 64; q->a = xmalloc(sizeof(int) * q->cap); q->head = q->n = 0; }
static inline void rq_free(RingQ *q) { free(q->a); q->a = NULL; q->cap = q->n = q->head = 0; }
static inline void rq_clear(RingQ *q) { q->head = q->n = 0; }

static inline void rq_push(RingQ *q, int v) {
    if (q->n == q->cap) {                 /* double and unwrap */
        int *b = xmalloc(sizeof(int) * q->cap * 2);
        for (int i = 0; i < q->n; i++) b[i] = q->a[(q->head + i) % q->cap];
        free(q->a); q->a = b; q->head = 0; q->cap *= 2;
    }
    q->a[(q->head + q->n) % q->cap] = v;
    q->n++;
}

static inline int rq_pop(RingQ *q) {
    int v = q->a[q->head];
    q->head = (q->head + 1) % q->cap;
    q->n--;
    return v;
}

static inline int rq_at(const RingQ *q, int i) { return q->a[(q->head + i) % q->cap]; }

#endif
