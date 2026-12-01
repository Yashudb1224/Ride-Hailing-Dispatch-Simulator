/* City model: the road network as a directed graph in CSR form
 * (compressed sparse row = an adjacency list packed into flat arrays). */
#ifndef GRAPH_H
#define GRAPH_H

typedef struct {
    int n, m;                 /* nodes (intersections), directed edges (roads) */
    double lat0, lon0;        /* projection origin */
    double kx, ky;            /* metres per degree of lon / lat */
    float *x, *y;             /* node position in metres */

    /* forward CSR: edges leaving u are off[u] .. off[u+1]-1 */
    int *off, *to;
    float *len;               /* metres */
    float *tt;                /* free-flow travel time, seconds */

    /* reverse CSR: edges entering v; redge[k] is the forward edge id */
    int *roff, *rfrom, *redge;

    float vmax;               /* fastest edge speed, m/s (A* heuristic) */
    float minx, miny, maxx, maxy;

    /* uniform grid of nodes, used to snap a point to the nearest node */
    float ncell;
    int ncols, nrows;
    int *ncell_start, *ncell_nodes;
} Graph;

/* Loads data/city.graph, keeps the largest strongly connected component
 * (so every node can reach every other) and builds both CSRs. */
Graph *graph_load(const char *path);
/* Builds a synthetic grid city (milestone 1) when no OSM file exists. */
Graph *graph_grid(int w, int h, float spacing);
void graph_free(Graph *g);

int graph_nearest_node(const Graph *g, float x, float y);
void graph_to_latlon(const Graph *g, float x, float y, double *lat, double *lon);
void graph_from_latlon(const Graph *g, double lat, double lon, float *x, float *y);

#endif
