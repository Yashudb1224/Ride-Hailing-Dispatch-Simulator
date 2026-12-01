#include "hungarian.h"
#include "util.h"

/* Core routine for n <= m (1-indexed potentials, shortest augmenting path). */
static void hung_core(const double *a, int n, int m, int *row_to_col) {
    double *u = xcalloc(n + 1, sizeof(double)), *v = xcalloc(m + 1, sizeof(double));
    double *minv = xmalloc(sizeof(double) * (m + 1));
    int *p = xcalloc(m + 1, sizeof(int)), *way = xcalloc(m + 1, sizeof(int));
    char *used = xmalloc(m + 1);
    for (int i = 1; i <= n; i++) {
        p[0] = i;
        int j0 = 0;
        for (int j = 0; j <= m; j++) { minv[j] = 1e300; used[j] = 0; }
        do {
            used[j0] = 1;
            int i0 = p[j0], j1 = 0;
            double delta = 1e300;
            for (int j = 1; j <= m; j++) {
                if (used[j]) continue;
                double cur = a[(size_t)(i0 - 1) * m + (j - 1)] - u[i0] - v[j];
                if (cur < minv[j]) { minv[j] = cur; way[j] = j0; }
                if (minv[j] < delta) { delta = minv[j]; j1 = j; }
            }
            for (int j = 0; j <= m; j++) {
                if (used[j]) { u[p[j]] += delta; v[j] -= delta; }
                else minv[j] -= delta;
            }
            j0 = j1;
        } while (p[j0] != 0);
        do { int j1 = way[j0]; p[j0] = p[j1]; j0 = j1; } while (j0);
    }
    for (int i = 0; i < n; i++) row_to_col[i] = -1;
    for (int j = 1; j <= m; j++) if (p[j]) row_to_col[p[j] - 1] = j - 1;
    free(u); free(v); free(minv); free(p); free(way); free(used);
}

void hungarian(const double *cost, int n, int m, int *assign) {
    for (int i = 0; i < n; i++) assign[i] = -1;
    if (n == 0 || m == 0) return;
    if (n <= m) {
        hung_core(cost, n, m, assign);
    } else {
        double *t = xmalloc(sizeof(double) * (size_t)n * m);
        for (int i = 0; i < n; i++)
            for (int j = 0; j < m; j++) t[(size_t)j * n + i] = cost[(size_t)i * m + j];
        int *col = xmalloc(sizeof(int) * m);
        hung_core(t, m, n, col);
        for (int j = 0; j < m; j++) if (col[j] >= 0) assign[col[j]] = j;
        free(t); free(col);
    }
    for (int i = 0; i < n; i++)
        if (assign[i] >= 0 && cost[(size_t)i * m + assign[i]] >= INF_COST) assign[i] = -1;
}

typedef struct { double c; int i, j; } Pair;
static int cmp_pair(const void *a, const void *b) {
    double x = ((const Pair *)a)->c, y = ((const Pair *)b)->c;
    return (x > y) - (x < y);
}

void greedy_assign(const double *cost, int n, int m, int *assign) {
    for (int i = 0; i < n; i++) assign[i] = -1;
    int np = 0;
    for (size_t k = 0; k < (size_t)n * m; k++) if (cost[k] < INF_COST) np++;
    Pair *ps = xmalloc(sizeof(Pair) * (np ? np : 1));
    np = 0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < m; j++)
            if (cost[(size_t)i * m + j] < INF_COST) ps[np++] = (Pair){cost[(size_t)i * m + j], i, j};
    qsort(ps, np, sizeof(Pair), cmp_pair);
    char *taken = xcalloc(m, 1);
    for (int k = 0; k < np; k++)
        if (assign[ps[k].i] < 0 && !taken[ps[k].j]) { assign[ps[k].i] = ps[k].j; taken[ps[k].j] = 1; }
    free(ps); free(taken);
}
