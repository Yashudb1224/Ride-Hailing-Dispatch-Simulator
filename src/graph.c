#include "graph.h"
#include "util.h"

typedef struct { int u, v; float len, tt; } EdgeIn;

static int cmp_edge_u(const void *a, const void *b) {
    const EdgeIn *x = a, *y = b;
    if (x->u != y->u) return x->u - y->u;
    return x->v - y->v;
}

void graph_to_latlon(const Graph *g, float x, float y, double *lat, double *lon) {
    *lat = g->lat0 + y / g->ky;
    *lon = g->lon0 + x / g->kx;
}
void graph_from_latlon(const Graph *g, double lat, double lon, float *x, float *y) {
    *x = (float)((lon - g->lon0) * g->kx);
    *y = (float)((lat - g->lat0) * g->ky);
}

/* Builds forward + reverse CSR from an edge list (counting sort by node). */
static void build_csr(Graph *g, EdgeIn *e, int m) {
    int n = g->n;
    qsort(e, m, sizeof(EdgeIn), cmp_edge_u);
    g->m = m;
    g->off = xcalloc(n + 1, sizeof(int));
    g->to = xmalloc(sizeof(int) * m);
    g->len = xmalloc(sizeof(float) * m);
    g->tt = xmalloc(sizeof(float) * m);
    for (int i = 0; i < m; i++) g->off[e[i].u + 1]++;
    for (int i = 0; i < n; i++) g->off[i + 1] += g->off[i];
    g->vmax = 1.0f;
    for (int i = 0; i < m; i++) {
        g->to[i] = e[i].v; g->len[i] = e[i].len; g->tt[i] = e[i].tt;
        float sp = e[i].len / (e[i].tt > 0.01f ? e[i].tt : 0.01f);
        if (sp > g->vmax) g->vmax = sp;
    }
    /* reverse CSR */
    g->roff = xcalloc(n + 1, sizeof(int));
    g->rfrom = xmalloc(sizeof(int) * m);
    g->redge = xmalloc(sizeof(int) * m);
    for (int i = 0; i < m; i++) g->roff[g->to[i] + 1]++;
    for (int i = 0; i < n; i++) g->roff[i + 1] += g->roff[i];
    int *fill = xmalloc(sizeof(int) * n);
    memcpy(fill, g->roff, sizeof(int) * n);
    for (int u = 0; u < n; u++)
        for (int k = g->off[u]; k < g->off[u + 1]; k++) {
            int v = g->to[k], pos = fill[v]++;
            g->rfrom[pos] = u; g->redge[pos] = k;
        }
    free(fill);
}

static void build_node_grid(Graph *g) {
    g->minx = g->miny = 1e30f; g->maxx = g->maxy = -1e30f;
    for (int i = 0; i < g->n; i++) {
        if (g->x[i] < g->minx) g->minx = g->x[i];
        if (g->y[i] < g->miny) g->miny = g->y[i];
        if (g->x[i] > g->maxx) g->maxx = g->x[i];
        if (g->y[i] > g->maxy) g->maxy = g->y[i];
    }
    g->ncell = 200.0f;
    g->ncols = (int)((g->maxx - g->minx) / g->ncell) + 1;
    g->nrows = (int)((g->maxy - g->miny) / g->ncell) + 1;
    int cells = g->ncols * g->nrows;
    g->ncell_start = xcalloc(cells + 1, sizeof(int));
    g->ncell_nodes = xmalloc(sizeof(int) * g->n);
    int *cell = xmalloc(sizeof(int) * g->n);
    for (int i = 0; i < g->n; i++) {
        int cx = (int)((g->x[i] - g->minx) / g->ncell), cy = (int)((g->y[i] - g->miny) / g->ncell);
        cell[i] = cy * g->ncols + cx;
        g->ncell_start[cell[i] + 1]++;
    }
    for (int c = 0; c < cells; c++) g->ncell_start[c + 1] += g->ncell_start[c];
    int *fill = xmalloc(sizeof(int) * cells);
    memcpy(fill, g->ncell_start, sizeof(int) * cells);
    for (int i = 0; i < g->n; i++) g->ncell_nodes[fill[cell[i]]++] = i;
    free(fill); free(cell);
}

int graph_nearest_node(const Graph *g, float x, float y) {
    int cx = (int)((x - g->minx) / g->ncell), cy = (int)((y - g->miny) / g->ncell);
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx >= g->ncols) cx = g->ncols - 1;
    if (cy >= g->nrows) cy = g->nrows - 1;
    int best = -1; float bd = 1e30f;
    int maxr = g->ncols > g->nrows ? g->ncols : g->nrows;
    for (int r = 0; r <= maxr; r++) {
        for (int yy = cy - r; yy <= cy + r; yy++) {
            if (yy < 0 || yy >= g->nrows) continue;
            for (int xx = cx - r; xx <= cx + r; xx++) {
                if (xx < 0 || xx >= g->ncols) continue;
                if (r > 0 && yy != cy - r && yy != cy + r && xx != cx - r && xx != cx + r) continue;
                int c = yy * g->ncols + xx;
                for (int k = g->ncell_start[c]; k < g->ncell_start[c + 1]; k++) {
                    int i = g->ncell_nodes[k];
                    float dx = g->x[i] - x, dy = g->y[i] - y, d = dx * dx + dy * dy;
                    if (d < bd) { bd = d; best = i; }
                }
            }
        }
        /* everything outside ring r is at least r*cell away */
        if (best >= 0 && sqrtf(bd) <= r * g->ncell) break;
    }
    return best;
}

/* Kosaraju's algorithm with explicit stacks (no recursion: 80k nodes would
 * overflow the C stack). Returns component id per node, sets *largest. */
static int *scc(int n, const int *off, const int *to, const int *roff, const int *rfrom, int *largest) {
    int *order = xmalloc(sizeof(int) * n), no = 0;
    char *seen = xcalloc(n, 1);
    int *stk = xmalloc(sizeof(int) * n), *it = xmalloc(sizeof(int) * n);
    for (int s = 0; s < n; s++) {
        if (seen[s]) continue;
        int sp = 0; stk[sp] = s; it[sp] = off[s]; sp++; seen[s] = 1;
        while (sp) {
            int u = stk[sp - 1];
            if (it[sp - 1] < off[u + 1]) {
                int v = to[it[sp - 1]++];
                if (!seen[v]) { seen[v] = 1; stk[sp] = v; it[sp] = off[v]; sp++; }
            } else { order[no++] = u; sp--; }
        }
    }
    int *comp = xmalloc(sizeof(int) * n);
    for (int i = 0; i < n; i++) comp[i] = -1;
    int nc = 0, bestc = -1, bestsz = 0;
    for (int oi = n - 1; oi >= 0; oi--) {
        int s = order[oi];
        if (comp[s] >= 0) continue;
        int sp = 0, sz = 0; stk[sp++] = s; comp[s] = nc;
        while (sp) {
            int u = stk[--sp]; sz++;
            for (int k = roff[u]; k < roff[u + 1]; k++) {
                int v = rfrom[k];
                if (comp[v] < 0) { comp[v] = nc; stk[sp++] = v; }
            }
        }
        if (sz > bestsz) { bestsz = sz; bestc = nc; }
        nc++;
    }
    free(order); free(seen); free(stk); free(it);
    *largest = bestc;
    return comp;
}

static Graph *finish(Graph *g, double *lat, double *lon, EdgeIn *e, int m) {
    /* projection centred on the data */
    double la = 0, lo = 0;
    for (int i = 0; i < g->n; i++) { la += lat[i]; lo += lon[i]; }
    g->lat0 = la / g->n; g->lon0 = lo / g->n;
    g->ky = 110574.0;
    g->kx = 111320.0 * cos(g->lat0 * 3.14159265358979 / 180.0);

    /* first pass CSR on everything, then keep the largest SCC */
    build_csr(g, e, m);
    int largest;
    int *comp = scc(g->n, g->off, g->to, g->roff, g->rfrom, &largest);
    int *remap = xmalloc(sizeof(int) * g->n), nn = 0;
    for (int i = 0; i < g->n; i++) remap[i] = comp[i] == largest ? nn++ : -1;
    int mm = 0;
    for (int i = 0; i < m; i++) {
        int u = remap[e[i].u], v = remap[e[i].v];
        if (u >= 0 && v >= 0) { e[mm].u = u; e[mm].v = v; e[mm].len = e[i].len; e[mm].tt = e[i].tt; mm++; }
    }
    g->x = xmalloc(sizeof(float) * nn); g->y = xmalloc(sizeof(float) * nn);
    for (int i = 0; i < g->n; i++)
        if (remap[i] >= 0) graph_from_latlon(g, lat[i], lon[i], &g->x[remap[i]], &g->y[remap[i]]);
    int oldn = g->n;
    free(g->off); free(g->to); free(g->len); free(g->tt); free(g->roff); free(g->rfrom); free(g->redge);
    g->n = nn;
    build_csr(g, e, mm);
    build_node_grid(g);
    fprintf(stderr, "graph: %d nodes, %d edges loaded; largest strongly connected part keeps %d nodes, %d edges\n",
            oldn, m, nn, mm);
    free(comp); free(remap);
    return g;
}

Graph *graph_load(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    Graph *g = xcalloc(1, sizeof(Graph));
    int n, m;
    if (fscanf(f, "%d %d", &n, &m) != 2) { fclose(f); free(g); return NULL; }
    double *lat = xmalloc(sizeof(double) * n), *lon = xmalloc(sizeof(double) * n);
    for (int i = 0; i < n; i++)
        if (fscanf(f, "%lf %lf", &lat[i], &lon[i]) != 2) { fclose(f); return NULL; }
    EdgeIn *e = xmalloc(sizeof(EdgeIn) * m);
    for (int i = 0; i < m; i++) {
        float spd;
        if (fscanf(f, "%d %d %f %f", &e[i].u, &e[i].v, &e[i].len, &spd) != 4) { fclose(f); return NULL; }
        if (e[i].len < 0.5f) e[i].len = 0.5f;
        e[i].tt = e[i].len / (spd / 3.6f);
    }
    fclose(f);
    g->n = n;
    finish(g, lat, lon, e, m);
    free(lat); free(lon); free(e);
    return g;
}

Graph *graph_grid(int w, int h, float spacing) {
    Graph *g = xcalloc(1, sizeof(Graph));
    int n = w * h;
    double *lat = xmalloc(sizeof(double) * n), *lon = xmalloc(sizeof(double) * n);
    for (int yy = 0; yy < h; yy++)
        for (int xx = 0; xx < w; xx++) {
            lat[yy * w + xx] = 12.95 + yy * spacing / 110574.0;
            lon[yy * w + xx] = 77.59 + xx * spacing / 108500.0;
        }
    EdgeIn *e = xmalloc(sizeof(EdgeIn) * n * 4);
    int m = 0;
    for (int yy = 0; yy < h; yy++)
        for (int xx = 0; xx < w; xx++) {
            int u = yy * w + xx;
            float spd = (xx % 5 == 0 || yy % 5 == 0) ? 30.0f : 18.0f; /* arterials every 5 blocks */
            if (xx + 1 < w) { e[m++] = (EdgeIn){u, u + 1, spacing, spacing / (spd / 3.6f)}; e[m++] = (EdgeIn){u + 1, u, spacing, spacing / (spd / 3.6f)}; }
            if (yy + 1 < h) { e[m++] = (EdgeIn){u, u + w, spacing, spacing / (spd / 3.6f)}; e[m++] = (EdgeIn){u + w, u, spacing, spacing / (spd / 3.6f)}; }
        }
    g->n = n;
    finish(g, lat, lon, e, m);
    free(lat); free(lon); free(e);
    return g;
}

void graph_free(Graph *g) {
    if (!g) return;
    free(g->x); free(g->y); free(g->off); free(g->to); free(g->len); free(g->tt);
    free(g->roff); free(g->rfrom); free(g->redge); free(g->ncell_start); free(g->ncell_nodes);
    free(g);
}
