#include "spatial.h"
#include "util.h"

#define QT_LEAF_CAP 8
#define QT_MAX_DEPTH 16
#define KMAX 64

/* keep the k best (smallest distance) candidates in a sorted array */
static void best_insert(int *ids, float *ds, int *n, int k, int id, float d) {
    if (*n == k && d >= ds[k - 1]) return;
    int i = *n < k ? (*n)++ : k - 1;
    while (i > 0 && ds[i - 1] > d) { ds[i] = ds[i - 1]; ids[i] = ids[i - 1]; i--; }
    ds[i] = d; ids[i] = id;
}

/* ---------------- uniform grid ---------------- */

static int grid_cell(SpatialIndex *s, float x, float y) {
    int cx = (int)((x - s->minx) / s->cell), cy = (int)((y - s->miny) / s->cell);
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx >= s->cols) cx = s->cols - 1;
    if (cy >= s->rows) cy = s->rows - 1;
    return cy * s->cols + cx;
}

static void grid_link(SpatialIndex *s, int id, int c) {
    s->cell_of[id] = c;
    s->prev[id] = -1; s->next[id] = s->head[c];
    if (s->head[c] >= 0) s->prev[s->head[c]] = id;
    s->head[c] = id;
}
static void grid_unlink(SpatialIndex *s, int id) {
    int c = s->cell_of[id];
    if (s->prev[id] >= 0) s->next[s->prev[id]] = s->next[id]; else s->head[c] = s->next[id];
    if (s->next[id] >= 0) s->prev[s->next[id]] = s->prev[id];
}

static int grid_knn(SpatialIndex *s, float x, float y, int k, float maxr, int *out, float *outd) {
    int n = 0;
    int cx = (int)((x - s->minx) / s->cell), cy = (int)((y - s->miny) / s->cell);
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx >= s->cols) cx = s->cols - 1;
    if (cy >= s->rows) cy = s->rows - 1;
    int rmax = (int)(maxr / s->cell) + 1;
    for (int r = 0; r <= rmax; r++) {
        for (int yy = cy - r; yy <= cy + r; yy++) {
            if (yy < 0 || yy >= s->rows) continue;
            int edge_row = (yy == cy - r || yy == cy + r);
            for (int xx = cx - r; xx <= cx + r; xx += (edge_row || r == 0) ? 1 : 2 * r) {
                if (xx < 0 || xx >= s->cols) continue;
                for (int id = s->head[yy * s->cols + xx]; id >= 0; id = s->next[id]) {
                    float dx = s->px[id] - x, dy = s->py[id] - y, d = sqrtf(dx * dx + dy * dy);
                    s->visited++;
                    if (d <= maxr) best_insert(out, outd, &n, k, id, d);
                }
            }
        }
        /* cells beyond ring r are at least r*cell away */
        if (n == k && outd[k - 1] <= r * s->cell) break;
    }
    return n;
}

/* ---------------- quadtree ---------------- */

static int qt_new(SpatialIndex *s, float minx, float miny, float maxx, float maxy, int depth) {
    GROW(s->q, s->qcap, s->nq + 1);
    QNode *q = &s->q[s->nq];
    memset(q, 0, sizeof(*q));
    for (int i = 0; i < 4; i++) q->child[i] = -1;
    q->minx = minx; q->miny = miny; q->maxx = maxx; q->maxy = maxy; q->depth = depth;
    return s->nq++;
}

static int qt_quadrant(QNode *q, float x, float y) {
    float mx = (q->minx + q->maxx) * 0.5f, my = (q->miny + q->maxy) * 0.5f;
    return (x >= mx) + 2 * (y >= my);
}

static void qt_leaf_add(SpatialIndex *s, int ni, int id) {
    QNode *q = &s->q[ni];
    GROW(q->items, q->cap, q->n + 1);
    q->items[q->n++] = id;
    s->leaf_of[id] = ni;
}

static void qt_insert(SpatialIndex *s, int id) {
    float x = s->px[id], y = s->py[id];
    int ni = 0;
    while (s->q[ni].child[0] >= 0) ni = s->q[ni].child[qt_quadrant(&s->q[ni], x, y)];
    qt_leaf_add(s, ni, id);
    QNode *q = &s->q[ni];
    if (q->n > QT_LEAF_CAP && q->depth < QT_MAX_DEPTH) {
        /* split: make four children and push the items down */
        float mx = (q->minx + q->maxx) * 0.5f, my = (q->miny + q->maxy) * 0.5f;
        float x0 = q->minx, y0 = q->miny, x1 = q->maxx, y1 = q->maxy; int d = q->depth + 1;
        int c0 = qt_new(s, x0, y0, mx, my, d);
        int c1 = qt_new(s, mx, y0, x1, my, d);
        int c2 = qt_new(s, x0, my, mx, y1, d);
        int c3 = qt_new(s, mx, my, x1, y1, d);
        q = &s->q[ni]; /* realloc may have moved the pool */
        q->child[0] = c0; q->child[1] = c1; q->child[2] = c2; q->child[3] = c3;
        int *items = q->items, n = q->n;
        q->items = NULL; q->n = q->cap = 0;
        for (int i = 0; i < n; i++) {
            int it = items[i];
            int c = s->q[ni].child[qt_quadrant(&s->q[ni], s->px[it], s->py[it])];
            qt_leaf_add(s, c, it);
        }
        free(items);
    }
}

static void qt_remove(SpatialIndex *s, int id) {
    QNode *q = &s->q[s->leaf_of[id]];
    for (int i = 0; i < q->n; i++)
        if (q->items[i] == id) { q->items[i] = q->items[--q->n]; break; }
}

static float box_dist(QNode *q, float x, float y) {
    float dx = x < q->minx ? q->minx - x : (x > q->maxx ? x - q->maxx : 0);
    float dy = y < q->miny ? q->miny - y : (y > q->maxy ? y - q->maxy : 0);
    return sqrtf(dx * dx + dy * dy);
}

static int qt_knn(SpatialIndex *s, float x, float y, int k, float maxr, int *out, float *outd) {
    int n = 0;
    heap_clear(&s->qheap);
    heap_push(&s->qheap, box_dist(&s->q[0], x, y), 0);
    while (s->qheap.n) {
        HeapItem it = heap_pop(&s->qheap);
        if (it.key > maxr) break;
        if (n == k && it.key >= outd[k - 1]) break;    /* nothing closer remains */
        QNode *q = &s->q[it.val];
        if (q->child[0] < 0) {
            for (int i = 0; i < q->n; i++) {
                int id = q->items[i];
                float dx = s->px[id] - x, dy = s->py[id] - y, d = sqrtf(dx * dx + dy * dy);
                s->visited++;
                if (d <= maxr) best_insert(out, outd, &n, k, id, d);
            }
        } else {
            for (int c = 0; c < 4; c++) {
                int ci = q->child[c];
                heap_push(&s->qheap, box_dist(&s->q[ci], x, y), ci);
            }
        }
    }
    return n;
}

/* ---------------- public API ---------------- */

void idx_reserve(SpatialIndex *s, int capacity) {
    if (capacity <= s->capacity) return;
    int old = s->capacity, nc = old ? old : 1024;
    while (nc < capacity) nc *= 2;
    s->px = xrealloc(s->px, sizeof(float) * nc);
    s->py = xrealloc(s->py, sizeof(float) * nc);
    s->present = xrealloc(s->present, nc);
    s->next = xrealloc(s->next, sizeof(int) * nc);
    s->prev = xrealloc(s->prev, sizeof(int) * nc);
    s->cell_of = xrealloc(s->cell_of, sizeof(int) * nc);
    s->leaf_of = xrealloc(s->leaf_of, sizeof(int) * nc);
    memset(s->present + old, 0, nc - old);
    s->capacity = nc;
}

void idx_init(SpatialIndex *s, int kind, float minx, float miny, float maxx, float maxy, int capacity) {
    memset(s, 0, sizeof(*s));
    s->kind = kind;
    s->minx = minx - 1; s->miny = miny - 1; s->maxx = maxx + 1; s->maxy = maxy + 1;
    idx_reserve(s, capacity);
    s->cell = 400.0f;
    s->cols = (int)((s->maxx - s->minx) / s->cell) + 1;
    s->rows = (int)((s->maxy - s->miny) / s->cell) + 1;
    s->head = xmalloc(sizeof(int) * s->cols * s->rows);
    for (int i = 0; i < s->cols * s->rows; i++) s->head[i] = -1;
    /* quadtree root is a square covering the area */
    float side = fmaxf(s->maxx - s->minx, s->maxy - s->miny);
    qt_new(s, s->minx, s->miny, s->minx + side, s->miny + side, 0);
    heap_init(&s->qheap);
}

void idx_free(SpatialIndex *s) {
    for (int i = 0; i < s->nq; i++) free(s->q[i].items);
    free(s->q); free(s->px); free(s->py); free(s->present); free(s->head);
    free(s->next); free(s->prev); free(s->cell_of); free(s->leaf_of);
    heap_free(&s->qheap);
}

void idx_insert(SpatialIndex *s, int id, float x, float y) {
    idx_reserve(s, id + 1);
    if (s->present[id]) { idx_move(s, id, x, y); return; }
    s->px[id] = x; s->py[id] = y; s->present[id] = 1; s->count++;
    if (s->kind == IDX_GRID) grid_link(s, id, grid_cell(s, x, y));
    else qt_insert(s, id);
}

void idx_remove(SpatialIndex *s, int id) {
    if (id >= s->capacity || !s->present[id]) return;
    if (s->kind == IDX_GRID) grid_unlink(s, id); else qt_remove(s, id);
    s->present[id] = 0; s->count--;
}

void idx_move(SpatialIndex *s, int id, float x, float y) {
    if (id >= s->capacity || !s->present[id]) { idx_insert(s, id, x, y); return; }
    if (s->kind == IDX_GRID) {
        int c = grid_cell(s, x, y);
        s->px[id] = x; s->py[id] = y;
        if (c != s->cell_of[id]) { grid_unlink(s, id); grid_link(s, id, c); }
    } else {
        QNode *q = &s->q[s->leaf_of[id]];
        if (q->child[0] < 0 && x >= q->minx && x < q->maxx && y >= q->miny && y < q->maxy) {
            s->px[id] = x; s->py[id] = y;   /* still inside the same leaf */
        } else {
            qt_remove(s, id); s->px[id] = x; s->py[id] = y; qt_insert(s, id);
        }
    }
}

int idx_knn(SpatialIndex *s, float x, float y, int k, float maxr, int *out, float *outd) {
    if (k > KMAX) k = KMAX;
    if (k <= 0 || s->count == 0) return 0;
    return s->kind == IDX_GRID ? grid_knn(s, x, y, k, maxr, out, outd) : qt_knn(s, x, y, k, maxr, out, outd);
}
