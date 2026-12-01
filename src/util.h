/* Small shared helpers: seeded PRNG (PCG32), timing, allocation. */
#ifndef UTIL_H
#define UTIL_H

#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

static inline void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) { fprintf(stderr, "out of memory (%zu bytes)\n", n); exit(1); }
    return p;
}
static inline void *xcalloc(size_t n, size_t sz) {
    void *p = calloc(n ? n : 1, sz ? sz : 1);
    if (!p) { fprintf(stderr, "out of memory\n"); exit(1); }
    return p;
}
static inline void *xrealloc(void *p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) { fprintf(stderr, "out of memory (%zu bytes)\n", n); exit(1); }
    return p;
}

/* Grow a dynamic array so that it holds at least `need` elements. */
#define GROW(ptr, cap, need) do { \
    if ((need) > (cap)) { \
        size_t _nc = (cap) ? (size_t)(cap) * 2 : 16; \
        while (_nc < (size_t)(need)) _nc *= 2; \
        (ptr) = xrealloc((ptr), _nc * sizeof(*(ptr))); \
        (cap) = (int)_nc; \
    } } while (0)

/* PCG32: tiny, fast, deterministic. Each stream is seeded separately so
 * that demand is identical no matter what the dispatcher does. */
typedef struct { uint64_t state, inc; } Rng;

static inline uint32_t rng_u32(Rng *r) {
    uint64_t old = r->state;
    r->state = old * 6364136223846793005ULL + r->inc;
    uint32_t xs = (uint32_t)(((old >> 18u) ^ old) >> 27u);
    uint32_t rot = (uint32_t)(old >> 59u);
    return (xs >> rot) | (xs << ((-rot) & 31));
}
static inline void rng_seed(Rng *r, uint64_t seed, uint64_t stream) {
    r->state = 0; r->inc = (stream << 1u) | 1u;
    rng_u32(r); r->state += seed; rng_u32(r);
}
static inline double rng_unif(Rng *r) { return rng_u32(r) * (1.0 / 4294967296.0); }
static inline int rng_int(Rng *r, int n) { return (int)(rng_unif(r) * n); }
static inline double rng_normal(Rng *r) {
    double u1 = rng_unif(r), u2 = rng_unif(r);
    if (u1 < 1e-12) u1 = 1e-12;
    return sqrt(-2.0 * log(u1)) * cos(6.283185307179586 * u2);
}
/* Poisson sample (Knuth), fine for the small per-tick rates we use. */
static inline int rng_poisson(Rng *r, double lambda) {
    if (lambda <= 0) return 0;
    if (lambda > 30) { int k = (int)(lambda + sqrt(lambda) * rng_normal(r) + 0.5); return k < 0 ? 0 : k; }
    double L = exp(-lambda), p = 1.0; int k = 0;
    do { k++; p *= rng_unif(r); } while (p > L);
    return k - 1;
}

double now_seconds(void); /* monotonic wall clock, defined in util.c */

#endif
