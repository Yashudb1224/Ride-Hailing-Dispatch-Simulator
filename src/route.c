#include "route.h"
#include "util.h"

void search_init(Search *s, const Graph *g) {
    s->g = g;
    s->dist = xmalloc(sizeof(float) * g->n);
    s->via = xmalloc(sizeof(int) * g->n);
    s->stamp = xcalloc(g->n, sizeof(unsigned));
    s->closed = xcalloc(g->n, sizeof(unsigned));
    s->cur = 0;
    s->settled = 0;
    heap_init(&s->heap);
}

void search_free(Search *s) {
    free(s->dist); free(s->via); free(s->stamp); free(s->closed);
    heap_free(&s->heap);
}

static void next_stamp(Search *s) {
    if (++s->cur == 0) { /* wrapped after 4 billion searches: reset once */
        memset(s->stamp, 0, sizeof(unsigned) * s->g->n);
        memset(s->closed, 0, sizeof(unsigned) * s->g->n);
        s->cur = 1;
    }
}

float astar(Search *s, int src, int dst, int **path, int *plen, int *pcap, float *meters) {
    const Graph *g = s->g;
    *plen = 0;
    if (meters) *meters = 0;
    if (src == dst) return 0;
    next_stamp(s);
    unsigned cur = s->cur;
    float inv_v = 1.0f / g->vmax, tx = g->x[dst], ty = g->y[dst];
    heap_clear(&s->heap);
    s->dist[src] = 0; s->stamp[src] = cur; s->via[src] = -1;
    heap_push(&s->heap, 0, src);
    int found = 0;
    while (s->heap.n) {
        HeapItem it = heap_pop(&s->heap);
        int u = it.val;
        if (s->closed[u] == cur) continue;          /* stale copy */
        s->closed[u] = cur; s->settled++;
        if (u == dst) { found = 1; break; }
        float du = s->dist[u];
        for (int k = g->off[u]; k < g->off[u + 1]; k++) {
            int v = g->to[k];
            if (s->closed[v] == cur) continue;
            float nd = du + g->tt[k];
            if (s->stamp[v] != cur || nd < s->dist[v]) {
                s->stamp[v] = cur; s->dist[v] = nd; s->via[v] = k;
                float dx = g->x[v] - tx, dy = g->y[v] - ty;
                heap_push(&s->heap, nd + sqrtf(dx * dx + dy * dy) * inv_v, v);
            }
        }
    }
    if (!found) return -1;
    /* walk back along incoming edges, then reverse */
    int cnt = 0;
    for (int v = dst; v != src; ) {
        int e = s->via[v];
        GROW(*path, *pcap, cnt + 1);
        (*path)[cnt++] = e;
        /* find the tail node of edge e: binary search in off[] */
        int lo = 0, hi = g->n - 1;
        while (lo < hi) { int mid = (lo + hi + 1) >> 1; if (g->off[mid] <= e) lo = mid; else hi = mid - 1; }
        v = lo;
    }
    for (int i = 0; i < cnt / 2; i++) { int t = (*path)[i]; (*path)[i] = (*path)[cnt - 1 - i]; (*path)[cnt - 1 - i] = t; }
    *plen = cnt;
    if (meters) { float m = 0; for (int i = 0; i < cnt; i++) m += g->len[(*path)[i]]; *meters = m; }
    return s->dist[dst];
}

void eta_to(Search *s, int target, const int *targets, int nt, float cutoff, float *eta) {
    const Graph *g = s->g;
    next_stamp(s);
    unsigned cur = s->cur;
    int remaining = nt;
    heap_clear(&s->heap);
    s->dist[target] = 0; s->stamp[target] = cur;
    heap_push(&s->heap, 0, target);
    while (s->heap.n && remaining > 0) {
        HeapItem it = heap_pop(&s->heap);
        int v = it.val;
        if (s->closed[v] == cur) continue;
        if (it.key > cutoff) break;
        s->closed[v] = cur; s->settled++;
        for (int i = 0; i < nt; i++) if (targets[i] == v) remaining--;
        float dv = s->dist[v];
        for (int k = g->roff[v]; k < g->roff[v + 1]; k++) {   /* edges INTO v */
            int u = g->rfrom[k];
            if (s->closed[u] == cur) continue;
            float nd = dv + g->tt[g->redge[k]];
            if (s->stamp[u] != cur || nd < s->dist[u]) {
                s->stamp[u] = cur; s->dist[u] = nd;
                heap_push(&s->heap, nd, u);
            }
        }
    }
    for (int i = 0; i < nt; i++) eta[i] = s->closed[targets[i]] == cur ? s->dist[targets[i]] : -1.0f;
}

/* ---------------- LRU cache ---------------- */

static unsigned long long mix64(unsigned long long x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL; x ^= x >> 33;
    return x;
}

void cache_init(RouteCache *c, int capacity) {
    memset(c, 0, sizeof(*c));
    c->cap = capacity;
    c->e = xcalloc(capacity, sizeof(CacheEntry));
    c->nbuckets = 1;
    while (c->nbuckets < capacity * 2) c->nbuckets <<= 1;
    c->bucket = xmalloc(sizeof(int) * c->nbuckets);
    for (int i = 0; i < c->nbuckets; i++) c->bucket[i] = -1;
    c->head = c->tail = -1;
    for (int i = 0; i < capacity; i++) c->e[i].hnext = i + 1 < capacity ? i + 1 : -1;
    c->freelist = 0;
}

void cache_free(RouteCache *c) {
    for (int i = 0; i < c->cap; i++) free(c->e[i].path);
    free(c->e); free(c->bucket);
}

static void lru_unlink(RouteCache *c, int i) {
    CacheEntry *e = &c->e[i];
    if (e->prev >= 0) c->e[e->prev].next = e->next; else c->head = e->next;
    if (e->next >= 0) c->e[e->next].prev = e->prev; else c->tail = e->prev;
}
static void lru_push_front(RouteCache *c, int i) {
    CacheEntry *e = &c->e[i];
    e->prev = -1; e->next = c->head;
    if (c->head >= 0) c->e[c->head].prev = i;
    c->head = i;
    if (c->tail < 0) c->tail = i;
}

static void bucket_remove(RouteCache *c, int i) {
    int b = (int)(mix64(c->e[i].key) & (c->nbuckets - 1));
    int *pp = &c->bucket[b];
    while (*pp >= 0 && *pp != i) pp = &c->e[*pp].hnext;
    if (*pp == i) *pp = c->e[i].hnext;
}

const CacheEntry *cache_route(RouteCache *c, Search *s, int src, int dst) {
    unsigned long long key = ((unsigned long long)(unsigned)src << 32) | (unsigned)dst;
    int b = (int)(mix64(key) & (c->nbuckets - 1));
    for (int i = c->bucket[b]; i >= 0; i = c->e[i].hnext)
        if (c->e[i].key == key) {                    /* hit: move to front */
            c->hits++;
            lru_unlink(c, i); lru_push_front(c, i);
            return &c->e[i];
        }
    c->misses++;
    int i;
    if (c->freelist >= 0) { i = c->freelist; c->freelist = c->e[i].hnext; c->used++; }
    else {                                           /* evict least recently used */
        i = c->tail;
        lru_unlink(c, i);
        bucket_remove(c, i);
    }
    CacheEntry *e = &c->e[i];
    free(e->path);
    int *buf = NULL, plen = 0, cap = 0;
    e->secs = astar(s, src, dst, &buf, &plen, &cap, &e->meters);
    e->path = buf; e->plen = plen; e->key = key;
    e->hnext = c->bucket[b]; c->bucket[b] = i;
    lru_push_front(c, i);
    return e;
}
