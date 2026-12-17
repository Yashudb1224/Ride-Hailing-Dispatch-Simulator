#include "sim.h"
#include "hungarian.h"

const char *ALG_NAMES[ALG_COUNT] = { "nearest", "batch-hungarian" };

#define KNN_NEAREST 8
#define KNN_BATCH 10
#define SEARCH_RADIUS 4000.0f      /* metres, straight line */
#define ETA_CUTOFF 1500.0f         /* free-flow seconds */
#define MAX_BATCH 400
#define HUNG_CHUNK 150

void params_default(Params *p) {
    p->drivers = 1500;
    p->demand = 4000;
    p->surge_sens = 1.0;
    p->algo = ALG_BATCH_HUNGARIAN;
    p->index_kind = IDX_GRID;
    p->rebalance = 1;
    p->batch_window = 5;
    p->start_hour = 7.0;
    p->base_fare = 40; p->per_km = 12; p->per_min = 1.5; p->min_fare = 60; p->driver_share = 0.8;
}

/* ---------------- time-of-day profiles ---------------- */

static double bump(double h, double mu, double s) { double z = (h - mu) / s; return exp(-z * z); }

/* how many requests per hour, relative to "normal" */
static double demand_profile(double h) {
    h = fmod(h, 24.0);
    return 0.25 + 1.2 * bump(h, 9.0, 1.4) + 1.4 * bump(h, 18.5, 1.6) + 0.5 * bump(h, 13.0, 2.5) + 0.35 * bump(h, 22.0, 1.5);
}
/* travel time multiplier from traffic */
static double congestion(double h) {
    h = fmod(h, 24.0);
    return 0.85 + 0.15 * bump(h, 13.0, 3.0) + 0.6 * bump(h, 9.5, 1.3) + 0.7 * bump(h, 18.75, 1.5);
}

double world_hour(const World *w) { return w->p.start_hour + w->tick / 3600.0; }
double world_congestion(const World *w) { return congestion(world_hour(w)); }

/* ---------------- hotspots ---------------- */

int hotspots_load(const char *path, const Graph *g, Hotspot **out) {
    FILE *f = fopen(path, "r");
    int n = 0, cap = 0;
    Hotspot *hs = NULL;
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
            Hotspot h; double lat, lon;
            if (sscanf(line, "%39s %lf %lf %lf %lf %lf", h.name, &lat, &lon, &h.w_morning, &h.w_evening, &h.sigma) == 6) {
                graph_from_latlon(g, lat, lon, &h.x, &h.y);
                if (h.x < g->minx || h.x > g->maxx || h.y < g->miny || h.y > g->maxy) continue;
                GROW(hs, cap, n + 1);
                hs[n++] = h;
            }
        }
        fclose(f);
    }
    if (n == 0) { /* synthetic city: a downtown in the middle and two hubs */
        float cx = (g->minx + g->maxx) / 2, cy = (g->miny + g->maxy) / 2, wx = g->maxx - g->minx;
        hs = xmalloc(sizeof(Hotspot) * 3);
        hs[0] = (Hotspot){"downtown", cx, cy, 1.0, 3.0, wx * 0.08};
        hs[1] = (Hotspot){"station", g->minx + wx * 0.2f, cy, 2.0, 1.0, wx * 0.05};
        hs[2] = (Hotspot){"suburb", g->maxx - wx * 0.2f, g->miny + (g->maxy - g->miny) * 0.2f, 3.0, 1.0, wx * 0.1};
        n = 3;
    }
    *out = hs;
    return n;
}

static void rebuild_prefix(World *w) {
    double h = fmod(world_hour(w), 24.0);
    double a = (h - 12.0) / 4.0;      /* morning -> evening blend */
    if (a < 0) a = 0;
    if (a > 1) a = 1;
    double so = 0, sd = 0;
    for (int i = 0; i < w->nhs; i++) {
        double wo = (1 - a) * w->hs[i].w_morning + a * w->hs[i].w_evening;
        double wd = (1 - a) * w->hs[i].w_evening + a * w->hs[i].w_morning; /* trips end where others start later */
        so += wo; sd += wd;
        w->pre_o[i] = so; w->pre_d[i] = sd;
    }
}

/* prefix sums + binary search: pick index i with probability w_i / sum */
static int pick_weighted(const double *pre, int n, double u) {
    double t = u * pre[n - 1];
    int lo = 0, hi = n - 1;
    while (lo < hi) { int mid = (lo + hi) >> 1; if (pre[mid] > t) hi = mid; else lo = mid + 1; }
    return lo;
}

/* ---------------- zones ---------------- */

int world_zone_of(const World *w, float x, float y) {
    int cx = (int)((x - w->g->minx) / w->zsize), cy = (int)((y - w->g->miny) / w->zsize);
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx >= w->zcols) cx = w->zcols - 1;
    if (cy >= w->zrows) cy = w->zrows - 1;
    return cy * w->zcols + cx;
}

static int available(int s) { return s == D_IDLE || s == D_REPOSITION; }

static void set_state(World *w, Driver *d, int s) {
    w->count[d->state]--;
    d->state = s;
    w->count[s]++;
    d->dirty = 1;
}

/* keep zone "available drivers" counters exact, O(1) per change */
static void update_avail(World *w, Driver *d) {
    int z = available(d->state) ? world_zone_of(w, d->x, d->y) : -1;
    if (z == d->zone) return;
    if (d->zone >= 0) w->zones[d->zone].avail--;
    if (z >= 0) w->zones[z].avail++;
    d->zone = z;
}

/* ---------------- events for the frontend ---------------- */

static void emit(World *w, int kind, int rid) {
    if (!w->record_events) return;
    GROW(w->ev, w->evcap, w->nev + 1);
    Rider *r = &w->r[rid];
    w->ev[w->nev++] = (RiderEvent){ (unsigned char)kind, rid, w->g->x[r->origin], w->g->y[r->origin] };
}

/* ---------------- metrics ---------------- */

static Bucket *bucket(World *w) { return &w->bk[w->bk_minute % NBUCKET]; }

static void record_wait(World *w, double wait) {
    int b = (int)(wait / 10.0);
    if (b >= WAIT_HIST) b = WAIT_HIST - 1;
    if (b < 0) b = 0;
    w->hist[b]++;
}

/* ---------------- driver movement ---------------- */

static void driver_place(World *w, Driver *d) {
    const Graph *g = w->g;
    if (d->pidx < d->plen) {
        int e = d->path[d->pidx], a = d->node, b = g->to[e];
        float t = d->prog / g->len[e];
        d->x = g->x[a] + (g->x[b] - g->x[a]) * t;
        d->y = g->y[a] + (g->y[b] - g->y[a]) * t;
    } else {
        d->x = g->x[d->node]; d->y = g->y[d->node];
    }
}

/* node a driver can be routed from, plus seconds to reach it */
static int anchor(const World *w, const Driver *d, float *extra) {
    const Graph *g = w->g;
    if (d->pidx < d->plen && d->prog > 0) {
        int e = d->path[d->pidx];
        *extra = (g->len[e] - d->prog) / g->len[e] * g->tt[e];
        return g->to[e];
    }
    *extra = 0;
    return d->node;
}

/* point the driver at `target`, finishing the current edge first */
static void route_driver(World *w, Driver *d, int target) {
    const Graph *g = w->g;
    int keep = (d->pidx < d->plen && d->prog > 0);
    int start = keep ? g->to[d->path[d->pidx]] : d->node;
    int keep_edge = keep ? d->path[d->pidx] : -1;
    int n = 0;
    astar(&w->search, start, target, &w->tmp_path, &n, &w->tmp_cap, NULL);
    GROW(d->path, d->pcap, n + 1);
    int k = 0;
    if (keep) d->path[k++] = keep_edge; else d->prog = 0;
    memcpy(d->path + k, w->tmp_path, sizeof(int) * n);
    d->plen = k + n; d->pidx = 0;
}

static void copy_route(Driver *d, const CacheEntry *ce) {
    GROW(d->path, d->pcap, ce->plen + 1);
    memcpy(d->path, ce->path, sizeof(int) * ce->plen);
    d->plen = ce->plen; d->pidx = 0; d->prog = 0;
}

static void free_rider(World *w, int rid) {
    w->r[rid].state = R_FREE;
    GROW(w->rfree, w->rfreecap, w->nrfree + 1);
    w->rfree[w->nrfree++] = rid;
}

static void make_available(World *w, Driver *d, int id) {
    if (d->retiring) {
        d->retiring = 0;
        set_state(w, d, D_OFFLINE);
        d->plen = d->pidx = 0;
        update_avail(w, d);
        return;
    }
    set_state(w, d, D_IDLE);
    d->idle_since = w->tick;
    idx_insert(&w->idx, id, d->x, d->y);
    update_avail(w, d);
}

static void arrive(World *w, int id) {
    Driver *d = &w->d[id];
    d->plen = d->pidx = 0; d->prog = 0;
    if (d->state == D_TO_PICKUP) {
        Rider *r = &w->r[d->rider];
        r->state = R_RIDING;
        r->t_pick = w->tick;
        double wait = r->t_pick - r->t_req;
        Bucket *b = bucket(w);
        b->pickups++; b->wait_sum += wait;
        w->total.pickups++; w->total.wait_sum += wait;
        record_wait(w, wait);
        emit(w, EV_RIDER_REMOVE, d->rider);
        set_state(w, d, D_ON_TRIP);
        copy_route(d, cache_route(&w->cache, &w->search, r->origin, r->dest));
    } else if (d->state == D_ON_TRIP) {
        Rider *r = &w->r[d->rider];
        double pay = r->fare * w->p.driver_share;
        d->earnings += pay; d->trips++;
        Bucket *b = bucket(w);
        b->completed++; b->trip_sum += w->tick - r->t_pick; b->fare_sum += r->fare; b->driver_pay += pay;
        w->total.completed++; w->total.trip_sum += w->tick - r->t_pick; w->total.fare_sum += r->fare; w->total.driver_pay += pay;
        free_rider(w, d->rider);
        d->rider = -1;
        make_available(w, d, id);
    } else if (d->state == D_REPOSITION) {
        set_state(w, d, D_IDLE);
        d->idle_since = w->tick;
    }
}

static void move_drivers(World *w) {
    const Graph *g = w->g;
    float cong = (float)world_congestion(w);
    for (int id = 0; id < w->nd; id++) {
        Driver *d = &w->d[id];
        if (d->state == D_OFFLINE || d->pidx >= d->plen) {
            if ((d->state == D_TO_PICKUP || d->state == D_ON_TRIP) && d->pidx >= d->plen) arrive(w, id);
            continue;
        }
        float budget = 1.0f;
        int moved_node = 0;
        while (budget > 0 && d->pidx < d->plen) {
            int e = d->path[d->pidx];
            float speed = g->len[e] / (g->tt[e] * cong);
            float need = (g->len[e] - d->prog) / speed;
            if (need <= budget) {
                budget -= need; d->prog = 0; d->node = g->to[e]; d->pidx++; moved_node = 1;
            } else {
                d->prog += speed * budget; budget = 0;
            }
        }
        driver_place(w, d);
        d->dirty = 1;
        if (available(d->state) && moved_node) {   /* keep the index roughly current */
            idx_move(&w->idx, id, d->x, d->y);
            update_avail(w, d);
        }
        if (d->pidx >= d->plen) arrive(w, id);
    }
}

/* ---------------- demand generator ---------------- */

static int random_point_node(World *w, Rng *rng, const double *pre) {
    const Graph *g = w->g;
    double u = rng_unif(rng);
    double a = rng_unif(rng), b = rng_normal(rng), c = rng_normal(rng);
    if (u < 0.8 && w->nhs > 0) {
        const Hotspot *h = &w->hs[pick_weighted(pre, w->nhs, a)];
        float x = h->x + (float)(b * h->sigma), y = h->y + (float)(c * h->sigma);
        return graph_nearest_node(g, x, y);
    }
    return (int)(a * g->n) % g->n;
}

static void cancel_rider(World *w, int rid, int declined) {
    Rider *r = &w->r[rid];
    Bucket *b = bucket(w);
    if (declined) { b->declined++; w->total.declined++; }
    else {
        b->cancelled++; w->total.cancelled++;
        w->zones[r->zone].open--;
        emit(w, EV_RIDER_REMOVE, rid);
    }
    free_rider(w, rid);
}

static void generate_demand(World *w) {
    const Graph *g = w->g;
    double h = world_hour(w);
    double lambda = w->p.demand * demand_profile(h) / 3600.0;
    int k = rng_poisson(&w->rng_demand, lambda);
    float cong = (float)congestion(h);
    for (int i = 0; i < k; i++) {
        /* Every random draw below comes from rng_demand in a fixed order,
         * so two worlds with the same seed see exactly the same riders. */
        int o = random_point_node(w, &w->rng_demand, w->pre_o), dnode = o;
        for (int t = 0; t < 6; t++) {
            dnode = random_point_node(w, &w->rng_demand, w->pre_d);
            float dx = g->x[dnode] - g->x[o], dy = g->y[dnode] - g->y[o];
            if (dx * dx + dy * dy > 1200.0f * 1200.0f) break;
        }
        int patience = 180 + (int)(rng_unif(&w->rng_demand) * 420);
        double u_decline = rng_unif(&w->rng_demand);
        if (dnode == o) continue;

        int rid;
        if (w->nrfree) rid = w->rfree[--w->nrfree];
        else { GROW(w->r, w->rcap, w->nr + 1); rid = w->nr++; }
        Rider *r = &w->r[rid];
        memset(r, 0, sizeof(*r));
        r->origin = o; r->dest = dnode; r->t_req = w->tick; r->patience = patience; r->driver = -1;
        r->zone = world_zone_of(w, g->x[o], g->y[o]);
        Zone *z = &w->zones[r->zone];
        z->req_minute++;

        /* pricing engine: quote the trip (route comes from the LRU cache) */
        const CacheEntry *ce = cache_route(&w->cache, &w->search, o, dnode);
        r->trip_s = ce->secs; r->trip_m = ce->meters;
        double km = ce->meters / 1000.0, min = ce->secs * cong / 60.0;
        double fare = w->p.base_fare + w->p.per_km * km + w->p.per_min * min;
        if (fare < w->p.min_fare) fare = w->p.min_fare;
        r->surge = z->surge;
        r->fare = (float)(fare * z->surge);

        Bucket *b = bucket(w);
        b->requests++; w->total.requests++;
        /* riders may refuse a surged price */
        double p_decline = 0.02 + (z->surge > 1.0 ? (z->surge - 1.0) * 0.45 : 0.0);
        if (p_decline > 0.85) p_decline = 0.85;
        if (u_decline < p_decline) { r->state = R_WAITING; cancel_rider(w, rid, 1); continue; }

        r->state = R_WAITING;
        z->open++;
        rq_push(&w->queue, rid);
        emit(w, EV_RIDER_ADD, rid);
    }
}

/* ---------------- dispatcher ---------------- */

static void assign(World *w, int did, int rid, float eta) {
    Driver *d = &w->d[did];
    Rider *r = &w->r[rid];
    idx_remove(&w->idx, did);
    set_state(w, d, D_TO_PICKUP);
    update_avail(w, d);
    d->rider = rid;
    r->state = R_ASSIGNED; r->driver = did; r->t_assign = w->tick;
    w->zones[r->zone].open--;
    Bucket *b = bucket(w);
    b->eta_sum += eta; w->total.eta_sum += eta;
    route_driver(w, d, r->origin);
    emit(w, EV_RIDER_ASSIGNED, rid);
}

/* candidate drivers near a rider, with road ETAs (seconds, congested) */
static int candidates(World *w, int rid, int k, int *ids, float *eta) {
    const Graph *g = w->g;
    Rider *r = &w->r[rid];
    float dist[64], extra[64];
    int anchors[64];
    int n = idx_knn(&w->idx, g->x[r->origin], g->y[r->origin], k, SEARCH_RADIUS, ids, dist);
    if (!n) return 0;
    for (int i = 0; i < n; i++) anchors[i] = anchor(w, &w->d[ids[i]], &extra[i]);
    eta_to(&w->search, r->origin, anchors, n, ETA_CUTOFF, eta);
    float cong = (float)world_congestion(w);
    for (int i = 0; i < n; i++) eta[i] = eta[i] < 0 ? -1.0f : (eta[i] + extra[i]) * cong;
    return n;
}

/* drop riders who ran out of patience, keep FIFO order of the rest */
static void sweep_queue(World *w) {
    int n = w->queue.n;
    for (int i = 0; i < n; i++) {
        int rid = rq_pop(&w->queue);
        Rider *r = &w->r[rid];
        if (r->state != R_WAITING) continue;
        if (w->tick - r->t_req > r->patience) { cancel_rider(w, rid, 0); continue; }
        rq_push(&w->queue, rid);
    }
}

static void dispatch_nearest(World *w) {
    int n = w->queue.n, ids[KNN_NEAREST];
    float eta[KNN_NEAREST];
    for (int i = 0; i < n; i++) {
        int rid = rq_pop(&w->queue);
        if (w->idx.count == 0) { rq_push(&w->queue, rid); continue; }
        int c = candidates(w, rid, KNN_NEAREST, ids, eta), best = -1;
        for (int j = 0; j < c; j++) if (eta[j] >= 0 && (best < 0 || eta[j] < eta[best])) best = j;
        if (best >= 0) assign(w, ids[best], rid, eta[best]);
        else rq_push(&w->queue, rid);
    }
}

/* Solve one chunk of riders with the Hungarian method. Riders are
 * matched only to their KNN_BATCH nearest free drivers; any other pair
 * gets INF_COST. asg[i] receives the driver id, or -1. */
static void solve_chunk(World *w, const int *rid, int n, int *asg) {
    int *cid = xmalloc(sizeof(int) * n * KNN_BATCH);
    float *ceta = xmalloc(sizeof(float) * n * KNN_BATCH);
    int *cn = xmalloc(sizeof(int) * n);
    int *cols = xmalloc(sizeof(int) * n * KNN_BATCH), m = 0;

    /* driver id -> column, using a stamp array instead of clearing a map */
    if (w->colcap < w->nd) {
        w->colmap = xrealloc(w->colmap, sizeof(int) * w->nd);
        w->colstamp = xrealloc(w->colstamp, sizeof(unsigned) * w->nd);
        memset(w->colstamp + w->colcap, 0, sizeof(unsigned) * (w->nd - w->colcap));
        w->colcap = w->nd;
    }
    w->colcur++;
    for (int i = 0; i < n; i++) {
        asg[i] = -1;
        cn[i] = candidates(w, rid[i], KNN_BATCH, cid + i * KNN_BATCH, ceta + i * KNN_BATCH);
        for (int j = 0; j < cn[i]; j++) {
            int dd = cid[i * KNN_BATCH + j];
            if (w->colstamp[dd] != w->colcur) { w->colstamp[dd] = w->colcur; w->colmap[dd] = m; cols[m++] = dd; }
        }
    }
    if (m > 0) {
        double *cost = xmalloc(sizeof(double) * (size_t)n * m);
        int *col = xmalloc(sizeof(int) * n);
        for (size_t k = 0; k < (size_t)n * m; k++) cost[k] = INF_COST;
        for (int i = 0; i < n; i++)
            for (int j = 0; j < cn[i]; j++) {
                float e = ceta[i * KNN_BATCH + j];
                if (e >= 0) cost[(size_t)i * m + w->colmap[cid[i * KNN_BATCH + j]]] = e;
            }
        hungarian(cost, n, m, col);
        for (int i = 0; i < n; i++)
            if (col[i] >= 0) {
                asg[i] = cols[col[i]];
                assign(w, asg[i], rid[i], (float)cost[(size_t)i * m + col[i]]);
            }
        free(cost); free(col);
    }
    free(cid); free(ceta); free(cn); free(cols);
}

static void dispatch_batch(World *w) {
    int n = w->queue.n;
    if (n == 0 || w->idx.count == 0) return;
    if (n > MAX_BATCH) n = MAX_BATCH;
    int *rid = xmalloc(sizeof(int) * n);
    int *asg = xmalloc(sizeof(int) * n);
    for (int i = 0; i < n; i++) rid[i] = rq_pop(&w->queue);
    /* Hungarian is O(n^2 m), so a large backlog is solved in chunks of
     * HUNG_CHUNK riders; later chunks see the drivers still free. */
    for (int s = 0; s < n; s += HUNG_CHUNK) {
        int k = n - s < HUNG_CHUNK ? n - s : HUNG_CHUNK;
        if (w->idx.count == 0) { for (int i = s; i < n; i++) asg[i] = -1; break; }
        solve_chunk(w, rid + s, k, asg + s);
    }
    /* unmatched riders go back in the queue, oldest first */
    int rest = w->queue.n;
    for (int i = 0; i < n; i++) if (asg[i] < 0) rq_push(&w->queue, rid[i]);
    for (int i = 0; i < rest; i++) rq_push(&w->queue, rq_pop(&w->queue));
    free(rid); free(asg);
}

/* ---------------- surge pricing + driver behaviour ---------------- */

static void update_surge(World *w) {
    int nz = w->zcols * w->zrows;
    for (int i = 0; i < nz; i++) {
        Zone *z = &w->zones[i];
        double ratio = (z->open + 0.25 * z->demand_ema) / (z->avail + 1.0);
        double target = 1.0 + w->p.surge_sens * fmax(0.0, ratio - 0.8) * 0.6;
        if (target > 3.0) target = 3.0;
        z->surge = (float)(z->surge + 0.3 * (target - z->surge));
        z->surge = roundf(z->surge * 10.0f) / 10.0f;
        if (z->surge < 1.0f) z->surge = 1.0f;
    }
}

static void update_demand_ema(World *w) {
    int nz = w->zcols * w->zrows;
    for (int i = 0; i < nz; i++) {
        Zone *z = &w->zones[i];
        z->demand_ema = 0.7f * z->demand_ema + 0.3f * z->req_minute;
        z->req_minute = 0;
    }
}

static double zone_pull(const Zone *z) { return (z->demand_ema + 2.0 * z->open) / (z->avail + 1.0) * z->surge; }

/* zone rebalancing: idle drivers drift toward zones with demand and surge */
static void rebalance(World *w) {
    const Graph *g = w->g;
    for (int id = 0; id < w->nd; id++) {
        Driver *d = &w->d[id];
        if (d->state != D_IDLE || w->tick - d->idle_since < 90) continue;
        if (rng_unif(&w->rng_behave) > 0.25) continue;
        int z = world_zone_of(w, d->x, d->y), zx = z % w->zcols, zy = z / w->zcols, best = z;
        double cur = zone_pull(&w->zones[z]), bv = cur;
        for (int dy = -2; dy <= 2; dy++)
            for (int dx = -2; dx <= 2; dx++) {
                int x = zx + dx, y = zy + dy;
                if (x < 0 || y < 0 || x >= w->zcols || y >= w->zrows) continue;
                double v = zone_pull(&w->zones[y * w->zcols + x]);
                if (v > bv) { bv = v; best = y * w->zcols + x; }
            }
        if (best == z || bv < cur * 1.5 + 0.2) continue;
        float tx = g->minx + ((best % w->zcols) + (float)rng_unif(&w->rng_behave)) * w->zsize;
        float ty = g->miny + ((best / w->zcols) + (float)rng_unif(&w->rng_behave)) * w->zsize;
        int target = graph_nearest_node(g, tx, ty);
        if (target == d->node) continue;
        route_driver(w, d, target);
        set_state(w, d, D_REPOSITION);
    }
}

/* ---------------- fleet ---------------- */

static void add_driver(World *w) {
    int id = -1;
    if (w->count[D_OFFLINE] > 0)
        for (int i = 0; i < w->nd; i++) if (w->d[i].state == D_OFFLINE && !w->d[i].retiring) { id = i; break; }
    if (id < 0) {
        GROW(w->d, w->dcap, w->nd + 1);
        id = w->nd++;
        memset(&w->d[id], 0, sizeof(Driver));
        w->d[id].state = D_OFFLINE; w->count[D_OFFLINE]++;
        w->d[id].zone = -1;
    }
    Driver *d = &w->d[id];
    d->node = rng_int(&w->rng_fleet, w->g->n);
    d->plen = d->pidx = 0; d->prog = 0; d->rider = -1; d->retiring = 0;
    driver_place(w, d);
    make_available(w, d, id);
}

static void set_fleet(World *w, int target) {
    int online = w->nd - w->count[D_OFFLINE];
    for (int i = 0; i < w->nd; i++) if (w->d[i].retiring) online--;
    for (int i = 0; i < w->nd && online < target; i++)       /* cancel retirements first */
        if (w->d[i].retiring) { w->d[i].retiring = 0; online++; }
    while (online < target) { add_driver(w); online++; }
    for (int i = w->nd - 1; i >= 0 && online > target; i--) {
        Driver *d = &w->d[i];
        if (d->state == D_OFFLINE || d->retiring) continue;
        if (available(d->state)) {
            idx_remove(&w->idx, i);
            d->plen = d->pidx = 0;
            set_state(w, d, D_OFFLINE);
            update_avail(w, d);
        } else d->retiring = 1;
        online--;
    }
}

static void rebuild_index(World *w, int kind) {
    idx_free(&w->idx);
    idx_init(&w->idx, kind, w->g->minx, w->g->miny, w->g->maxx, w->g->maxy, w->nd + 16);
    for (int i = 0; i < w->nd; i++)
        if (available(w->d[i].state)) idx_insert(&w->idx, i, w->d[i].x, w->d[i].y);
}

/* ---------------- public ---------------- */

World *world_new(const Graph *g, const Hotspot *hs, int nhs, const Params *p, unsigned long long seed) {
    World *w = xcalloc(1, sizeof(World));
    w->g = g; w->hs = hs; w->nhs = nhs; w->p = *p; w->seed = seed;
    rng_seed(&w->rng_demand, seed, 1);
    rng_seed(&w->rng_fleet, seed, 2);
    rng_seed(&w->rng_behave, seed, 3);
    rq_init(&w->queue);
    idx_init(&w->idx, p->index_kind, g->minx, g->miny, g->maxx, g->maxy, p->drivers + 16);
    search_init(&w->search, g);
    cache_init(&w->cache, 8192);
    w->zsize = 1000.0f;
    w->zcols = (int)((g->maxx - g->minx) / w->zsize) + 1;
    w->zrows = (int)((g->maxy - g->miny) / w->zsize) + 1;
    w->zones = xcalloc(w->zcols * w->zrows, sizeof(Zone));
    for (int i = 0; i < w->zcols * w->zrows; i++) w->zones[i].surge = 1.0f;
    w->pre_o = xmalloc(sizeof(double) * (nhs ? nhs : 1));
    w->pre_d = xmalloc(sizeof(double) * (nhs ? nhs : 1));
    rebuild_prefix(w);
    set_fleet(w, p->drivers);
    return w;
}

void world_free(World *w) {
    if (!w) return;
    for (int i = 0; i < w->nd; i++) free(w->d[i].path);
    free(w->d); free(w->r); free(w->rfree);
    rq_free(&w->queue); idx_free(&w->idx); search_free(&w->search); cache_free(&w->cache);
    free(w->zones); free(w->pre_o); free(w->pre_d); free(w->ev); free(w->tmp_path);
    free(w->colmap); free(w->colstamp);
    free(w);
}

void world_apply_params(World *w, const Params *p) {
    int kind_changed = p->index_kind != w->p.index_kind;
    w->p.demand = p->demand; w->p.surge_sens = p->surge_sens; w->p.algo = p->algo;
    w->p.rebalance = p->rebalance; w->p.batch_window = p->batch_window < 1 ? 1 : p->batch_window;
    w->p.index_kind = p->index_kind;
    w->p.base_fare = p->base_fare; w->p.per_km = p->per_km; w->p.per_min = p->per_min;
    w->p.min_fare = p->min_fare; w->p.driver_share = p->driver_share;
    if (kind_changed) rebuild_index(w, p->index_kind);
    if (p->drivers != w->p.drivers) { w->p.drivers = p->drivers; set_fleet(w, p->drivers); }
}

void world_step(World *w) {
    if (w->tick % 60 == 0) {
        rebuild_prefix(w);
        if (w->tick > 0) update_demand_ema(w);
        int minute = w->tick / 60;
        if (minute != w->bk_minute || w->tick == 0) {
            w->bk_minute = minute;
            memset(bucket(w), 0, sizeof(Bucket));
        }
    }
    generate_demand(w);
    sweep_queue(w);

    double t0 = now_seconds();
    if (w->p.algo == ALG_NEAREST) dispatch_nearest(w);
    else if (w->tick % w->p.batch_window == 0) dispatch_batch(w);
    w->dispatch_time += now_seconds() - t0;
    w->dispatch_rounds++;

    move_drivers(w);
    if (w->p.rebalance && w->tick % 30 == 15) rebalance(w);
    if (w->tick % 30 == 0) update_surge(w);

    /* utilisation and surge samples for the rolling window */
    Bucket *b = bucket(w);
    int online = w->nd - w->count[D_OFFLINE];
    int busy = w->count[D_TO_PICKUP] + w->count[D_ON_TRIP];
    b->busy_ds += busy; b->online_ds += online;
    w->total.busy_ds += busy; w->total.online_ds += online;
    w->tick++;
}

void world_metrics(World *w, Metrics *m) {
    memset(m, 0, sizeof(*m));
    Bucket s = {0};
    for (int i = 0; i < NBUCKET; i++) {
        Bucket *b = &w->bk[i];
        s.requests += b->requests; s.pickups += b->pickups; s.completed += b->completed;
        s.cancelled += b->cancelled; s.declined += b->declined;
        s.wait_sum += b->wait_sum; s.eta_sum += b->eta_sum; s.trip_sum += b->trip_sum;
        s.fare_sum += b->fare_sum; s.driver_pay += b->driver_pay;
        s.busy_ds += b->busy_ds; s.online_ds += b->online_ds;
    }
    m->hour = world_hour(w);
    m->online = w->nd - w->count[D_OFFLINE];
    m->idle = w->count[D_IDLE]; m->to_pickup = w->count[D_TO_PICKUP];
    m->on_trip = w->count[D_ON_TRIP]; m->repos = w->count[D_REPOSITION];
    m->waiting = w->queue.n;
    m->avg_wait = s.pickups ? s.wait_sum / s.pickups : 0;
    m->avg_eta = s.pickups ? s.eta_sum / s.pickups : 0;
    m->avg_trip = s.completed ? s.trip_sum / s.completed : 0;
    m->avg_fare = s.completed ? s.fare_sum / s.completed : 0;
    m->utilization = s.online_ds ? s.busy_ds / s.online_ds : 0;
    m->earn_per_hr = s.online_ds ? s.driver_pay / (s.online_ds / 3600.0) : 0;
    double window_h = fmin(w->tick, NBUCKET * 60) / 3600.0;
    m->completed_per_hr = window_h > 0 ? s.completed / window_h : 0;
    m->cancel_rate = s.requests ? (double)s.cancelled / s.requests : 0;
    m->decline_rate = s.requests ? (double)s.declined / s.requests : 0;

    int nz = w->zcols * w->zrows; double ss = 0; int sn = 0;
    for (int i = 0; i < nz; i++) if (w->zones[i].open > 0 || w->zones[i].demand_ema > 0.2f) { ss += w->zones[i].surge; sn++; }
    m->avg_surge = sn ? ss / sn : 1.0;

    m->tot_requests = w->total.requests; m->tot_completed = w->total.completed;
    m->tot_cancelled = w->total.cancelled; m->tot_declined = w->total.declined;
    m->tot_pickups = w->total.pickups;
    m->tot_avg_wait = w->total.pickups ? w->total.wait_sum / w->total.pickups : 0;
    m->tot_utilization = w->total.online_ds ? w->total.busy_ds / w->total.online_ds : 0;
    m->tot_earn_per_hr = w->total.online_ds ? w->total.driver_pay / (w->total.online_ds / 3600.0) : 0;
    long long cnt = 0, tot = 0;
    for (int i = 0; i < WAIT_HIST; i++) tot += w->hist[i];
    for (int i = 0; i < WAIT_HIST; i++) {
        cnt += w->hist[i];
        if (!m->p50_wait && cnt * 2 >= tot && tot) m->p50_wait = (i + 0.5) * 10;
        if (cnt * 10 >= tot * 9 && tot) { m->p90_wait = (i + 0.5) * 10; break; }
    }
    long long hm = w->cache.hits + w->cache.misses;
    m->cache_hit = hm ? (double)w->cache.hits / hm : 0;
    m->dispatch_ms = w->dispatch_rounds ? w->dispatch_time / w->dispatch_rounds * 1000.0 : 0;
    m->congestion = world_congestion(w);
}
