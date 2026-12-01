/* Routing: A* for point-to-point paths, a bounded reverse Dijkstra that
 * prices many drivers against one rider in a single search, and an LRU
 * route cache (hash map + doubly linked list). */
#ifndef ROUTE_H
#define ROUTE_H

#include "graph.h"
#include "heap.h"

/* Per-search scratch space. "stamp" arrays avoid clearing O(V) memory
 * before every search: an entry is valid only if stamp[v] == cur. */
typedef struct {
    const Graph *g;
    float *dist;
    int *via;          /* edge used to reach v (A*: incoming, reverse: outgoing) */
    unsigned *stamp, *closed;
    unsigned cur;
    Heap heap;
    long long settled; /* total nodes settled, for stats */
} Search;

void search_init(Search *s, const Graph *g);
void search_free(Search *s);

/* A* from src to dst on free-flow times. Writes the path as edge ids into
 * *path (grown as needed). Returns travel time in seconds, or -1. */
float astar(Search *s, int src, int dst, int **path, int *plen, int *pcap, float *meters);

/* Reverse Dijkstra from `target`, stopping when every node in targets[]
 * is settled or the cutoff (seconds) is reached. eta[i] receives the
 * free-flow time from targets[i] to `target` (or -1 if beyond cutoff). */
void eta_to(Search *s, int target, const int *targets, int nt, float cutoff, float *eta);

/* ---- LRU route cache ---- */
typedef struct {
    unsigned long long key;
    int *path; int plen;
    float secs, meters;
    int hnext;           /* next entry in the same hash bucket */
    int prev, next;      /* LRU list: head = most recent */
} CacheEntry;

typedef struct {
    CacheEntry *e;
    int *bucket; int nbuckets;
    int cap, used, head, tail, freelist;
    long long hits, misses;
} RouteCache;

void cache_init(RouteCache *c, int capacity);
void cache_free(RouteCache *c);
/* Returns cached route or computes it with A* and stores it. */
const CacheEntry *cache_route(RouteCache *c, Search *s, int src, int dst);

#endif
