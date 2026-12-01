/* Spatial index of idle drivers: "which free drivers are near this rider?"
 * Two interchangeable backends:
 *   - uniform grid: fixed cells, each cell an intrusive doubly linked list
 *     of driver ids -> O(1) insert/remove, ring search for k-nearest.
 *   - quadtree: squares split into four when they hold too many drivers,
 *     so busy downtown gets deep, small cells; best-first k-nearest. */
#ifndef SPATIAL_H
#define SPATIAL_H

#include "heap.h"

enum { IDX_GRID = 0, IDX_QUADTREE = 1 };

typedef struct {
    int child[4];         /* -1 when leaf */
    float minx, miny, maxx, maxy;
    int *items, n, cap;   /* driver ids (leaves only) */
    int depth;
} QNode;

typedef struct {
    int kind;
    int capacity;             /* max driver id + 1 */
    float *px, *py;           /* stored position per id */
    char *present;
    int count;
    float minx, miny, maxx, maxy;

    /* grid */
    float cell; int cols, rows;
    int *head, *next, *prev, *cell_of;

    /* quadtree */
    QNode *q; int nq, qcap;
    int *leaf_of;
    Heap qheap;

    long long visited;        /* entries examined by queries, for stats */
} SpatialIndex;

void idx_init(SpatialIndex *s, int kind, float minx, float miny, float maxx, float maxy, int capacity);
void idx_free(SpatialIndex *s);
void idx_reserve(SpatialIndex *s, int capacity);
void idx_insert(SpatialIndex *s, int id, float x, float y);
void idx_remove(SpatialIndex *s, int id);
void idx_move(SpatialIndex *s, int id, float x, float y);
/* Up to k nearest ids within maxr metres, sorted by distance. Returns count. */
int idx_knn(SpatialIndex *s, float x, float y, int k, float maxr, int *out, float *outd);

#endif
