/* Ride-hailing dispatch simulator: entry point.
 *
 *   dispatch_sim                 serve the live map on http://localhost:8080
 *   dispatch_sim --bench         compare dispatch algorithms on identical demand
 *   dispatch_sim --scale 20000   measure how fast a big fleet simulates
 *
 * Options: --graph FILE  --grid  --port N  --seed N  --drivers N  --demand N
 *          --hours H  --start H  --index grid|quadtree  --algo NAME  --surge X
 *          --batch S  --no-rebalance  --web DIR  --dir PROJECT_DIR
 */
#include "sim.h"
#include "ws.h"
#ifdef _WIN32
#include <direct.h>
#define chdir _chdir
#else
#include <unistd.h>
#endif

typedef struct {
    Graph *g;
    Hotspot *hs; int nhs;
    Params pa;          /* world A */
    int algoB;          /* world B algorithm in compare mode */
    World *w[2];
    int compare, paused;
    double speed;
    unsigned long long seed;
    Server srv;
    int need_full;
} App;

/* ---------------- tiny JSON helpers for control messages ---------------- */

static int json_num(const char *s, const char *key, double *out) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(s, pat);
    if (!p) return 0;
    p = strchr(p + strlen(pat), ':');
    if (!p) return 0;
    char *end;
    double v = strtod(p + 1, &end);
    if (end == p + 1) return 0;
    *out = v;
    return 1;
}

static int json_str(const char *s, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(s, pat);
    if (!p) return 0;
    p = strchr(p + strlen(pat), ':');
    if (!p) return 0;
    p = strchr(p, '"');
    if (!p) return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < cap) out[i++] = *p++;
    out[i] = 0;
    return 1;
}

static int algo_from(const char *s) {
    for (int i = 0; i < ALG_COUNT; i++) if (!strcmp(s, ALG_NAMES[i])) return i;
    return -1;
}

/* ---------------- streaming ---------------- */

typedef struct { unsigned char *a; size_t n, cap; } Buf;
static void buf_put(Buf *b, const void *p, size_t n) {
    if (b->n + n > b->cap) { while (b->n + n > b->cap) b->cap = b->cap ? b->cap * 2 : 65536; b->a = xrealloc(b->a, b->cap); }
    memcpy(b->a + b->n, p, n); b->n += n;
}
static void put_u8(Buf *b, unsigned v) { unsigned char c = (unsigned char)v; buf_put(b, &c, 1); }
static void put_u32(Buf *b, uint32_t v) { buf_put(b, &v, 4); }   /* little-endian hosts */
static void put_f32(Buf *b, float v) { buf_put(b, &v, 4); }

/* Binary frame:
 *   header: u8 type=1, u8 world, u8 flags (1 = full snapshot), u8 0,
 *           u32 tick, u32 driver_count, u32 event_count, f32 hour, u32 0
 *   drivers: u32 id, f32 lat, f32 lon, u8 state          (13 bytes each)
 *   events:  u8 kind, u32 rider id, f32 lat, f32 lon      (13 bytes each)
 * A delta frame carries only drivers whose position or state changed
 * since the last frame (dirty flags) plus rider add/assign/remove events. */
static void build_frame(App *app, int wi, int full, Buf *b) {
    World *w = app->w[wi];
    const Graph *g = app->g;
    b->n = 0;
    put_u8(b, 1); put_u8(b, (unsigned)wi); put_u8(b, full ? 1u : 0u); put_u8(b, 0);
    put_u32(b, (uint32_t)w->tick);
    size_t count_pos = b->n; put_u32(b, 0);
    size_t ev_pos = b->n; put_u32(b, 0);
    put_f32(b, (float)world_hour(w)); put_u32(b, 0);
    uint32_t nd = 0, ne = 0;
    for (int i = 0; i < w->nd; i++) {
        Driver *d = &w->d[i];
        if (full ? d->state == D_OFFLINE : !d->dirty) continue;
        if (!full) d->dirty = 0;
        double lat, lon;
        graph_to_latlon(g, d->x, d->y, &lat, &lon);
        put_u32(b, (uint32_t)i); put_f32(b, (float)lat); put_f32(b, (float)lon); put_u8(b, (unsigned)d->state);
        nd++;
    }
    if (full) {
        for (int i = 0; i < w->nr; i++) {
            Rider *r = &w->r[i];
            if (r->state != R_WAITING && r->state != R_ASSIGNED) continue;
            double lat, lon;
            graph_to_latlon(g, g->x[r->origin], g->y[r->origin], &lat, &lon);
            put_u8(b, r->state == R_WAITING ? EV_RIDER_ADD : EV_RIDER_ASSIGNED);
            put_u32(b, (uint32_t)i); put_f32(b, (float)lat); put_f32(b, (float)lon);
            ne++;
        }
    } else {
        for (int i = 0; i < w->nev; i++) {
            double lat, lon;
            graph_to_latlon(g, w->ev[i].x, w->ev[i].y, &lat, &lon);
            put_u8(b, w->ev[i].kind); put_u32(b, (uint32_t)w->ev[i].id); put_f32(b, (float)lat); put_f32(b, (float)lon);
            ne++;
        }
        w->nev = 0;
    }
    memcpy(b->a + count_pos, &nd, 4);
    memcpy(b->a + ev_pos, &ne, 4);
}

static void send_text(Client *c, Server *s, const char *txt) {
    if (c) ws_send(c, 1, txt, strlen(txt));
    else ws_broadcast(s, 1, txt, strlen(txt));
}

static void send_info(App *app, Client *c) {
    const Graph *g = app->g;
    World *w = app->w[0];
    double s, wst, n, e, zlat, zlon;
    graph_to_latlon(g, g->minx, g->miny, &s, &wst);
    graph_to_latlon(g, g->maxx, g->maxy, &n, &e);
    graph_to_latlon(g, g->minx, g->miny, &zlat, &zlon);
    char *buf = xmalloc(16384);
    int k = snprintf(buf, 16384,
        "{\"type\":\"info\",\"bounds\":[[%.6f,%.6f],[%.6f,%.6f]],\"nodes\":%d,\"edges\":%d,"
        "\"zone\":{\"cols\":%d,\"rows\":%d,\"lat0\":%.7f,\"lon0\":%.7f,\"dlat\":%.7f,\"dlon\":%.7f},"
        "\"params\":{\"drivers\":%d,\"demand\":%.0f,\"surge\":%.2f,\"algo\":\"%s\",\"index\":\"%s\",\"rebalance\":%d,\"batch\":%d,"
        "\"base_fare\":%.1f,\"per_km\":%.1f,\"per_min\":%.2f,\"min_fare\":%.1f},"
        "\"compare\":%d,\"algoB\":\"%s\",\"paused\":%d,\"speed\":%.1f,\"seed\":%llu,\"hotspots\":[",
        s, wst, n, e, g->n, g->m, w->zcols, w->zrows, zlat, zlon, w->zsize / g->ky, w->zsize / g->kx,
        app->pa.drivers, app->pa.demand, app->pa.surge_sens, ALG_NAMES[app->pa.algo],
        app->pa.index_kind == IDX_GRID ? "grid" : "quadtree", app->pa.rebalance, app->pa.batch_window,
        app->pa.base_fare, app->pa.per_km, app->pa.per_min, app->pa.min_fare,
        app->compare, ALG_NAMES[app->algoB], app->paused, app->speed, app->seed);
    for (int i = 0; i < app->nhs && k < 15000; i++) {
        double la, lo;
        graph_to_latlon(g, app->hs[i].x, app->hs[i].y, &la, &lo);
        k += snprintf(buf + k, 16384 - k, "%s{\"name\":\"%s\",\"lat\":%.6f,\"lon\":%.6f}", i ? "," : "", app->hs[i].name, la, lo);
    }
    snprintf(buf + k, 16384 - k, "]}");
    send_text(c, &app->srv, buf);
    free(buf);
}

static void send_metrics(App *app) {
    char buf[2048];
    for (int wi = 0; wi < (app->compare ? 2 : 1); wi++) {
        Metrics m;
        world_metrics(app->w[wi], &m);
        snprintf(buf, sizeof buf,
            "{\"type\":\"metrics\",\"world\":%d,\"algo\":\"%s\",\"hour\":%.4f,\"tick\":%d,\"online\":%d,\"idle\":%d,\"pickup\":%d,\"trip\":%d,"
            "\"repos\":%d,\"waiting\":%d,\"avg_wait\":%.1f,\"p50_wait\":%.0f,\"p90_wait\":%.0f,\"avg_eta\":%.1f,\"avg_trip\":%.1f,"
            "\"util\":%.4f,\"earn_hr\":%.1f,\"done_hr\":%.0f,\"cancel\":%.4f,\"decline\":%.4f,\"surge\":%.3f,\"fare\":%.1f,"
            "\"tot_req\":%lld,\"tot_done\":%lld,\"tot_cancel\":%lld,\"tot_decline\":%lld,\"tot_wait\":%.1f,\"tot_util\":%.4f,\"tot_earn\":%.1f,"
            "\"cache\":%.4f,\"dispatch_ms\":%.3f,\"congestion\":%.3f,\"speed\":%.1f,\"paused\":%d}",
            wi, ALG_NAMES[app->w[wi]->p.algo], m.hour, app->w[wi]->tick, m.online, m.idle, m.to_pickup, m.on_trip,
            m.repos, m.waiting, m.avg_wait, m.p50_wait, m.p90_wait, m.avg_eta, m.avg_trip,
            m.utilization, m.earn_per_hr, m.completed_per_hr, m.cancel_rate, m.decline_rate, m.avg_surge, m.avg_fare,
            m.tot_requests, m.tot_completed, m.tot_cancelled, m.tot_declined, m.tot_avg_wait, m.tot_utilization, m.tot_earn_per_hr,
            m.cache_hit, m.dispatch_ms, m.congestion, app->speed, app->paused);
        send_text(NULL, &app->srv, buf);
    }
}

static void send_zones(App *app) {
    for (int wi = 0; wi < (app->compare ? 2 : 1); wi++) {
        World *w = app->w[wi];
        int nz = w->zcols * w->zrows;
        char *buf = xmalloc((size_t)nz * 24 + 128);
        int k = sprintf(buf, "{\"type\":\"zones\",\"world\":%d,\"surge\":[", wi);
        for (int i = 0; i < nz; i++) k += sprintf(buf + k, "%s%.1f", i ? "," : "", w->zones[i].surge);
        k += sprintf(buf + k, "],\"demand\":[");
        for (int i = 0; i < nz; i++) k += sprintf(buf + k, "%s%.1f", i ? "," : "", w->zones[i].demand_ema);
        sprintf(buf + k, "]}");
        send_text(NULL, &app->srv, buf);
        free(buf);
    }
}

/* ---------------- world management ---------------- */

static void reset_worlds(App *app) {
    world_free(app->w[0]); world_free(app->w[1]);
    app->w[0] = world_new(app->g, app->hs, app->nhs, &app->pa, app->seed);
    app->w[0]->record_events = 1;
    app->w[1] = NULL;
    if (app->compare) {
        Params pb = app->pa; pb.algo = app->algoB;
        app->w[1] = world_new(app->g, app->hs, app->nhs, &pb, app->seed);   /* same seed = same riders */
        app->w[1]->record_events = 1;
    }
    app->need_full = 1;
}

static void on_text(void *ud, Client *c, const char *msg, size_t len) {
    App *app = ud;
    (void)c; (void)len;
    char cmd[32] = {0}, s[32];
    double v;
    json_str(msg, "cmd", cmd, sizeof cmd);
    if (!strcmp(cmd, "params")) {
        Params p = app->pa;
        if (json_num(msg, "drivers", &v)) p.drivers = (int)fmax(1, fmin(60000, v));
        if (json_num(msg, "demand", &v)) p.demand = fmax(0, fmin(200000, v));
        if (json_num(msg, "surge", &v)) p.surge_sens = fmax(0, fmin(3, v));
        if (json_num(msg, "rebalance", &v)) p.rebalance = v != 0;
        if (json_num(msg, "batch", &v)) p.batch_window = (int)fmax(1, fmin(60, v));
        if (json_num(msg, "base_fare", &v)) p.base_fare = fmax(0, v);
        if (json_num(msg, "per_km", &v)) p.per_km = fmax(0, v);
        if (json_num(msg, "per_min", &v)) p.per_min = fmax(0, v);
        if (json_num(msg, "min_fare", &v)) p.min_fare = fmax(0, v);
        if (json_str(msg, "algo", s, sizeof s) && algo_from(s) >= 0) p.algo = algo_from(s);
        if (json_str(msg, "index", s, sizeof s)) p.index_kind = !strcmp(s, "quadtree") ? IDX_QUADTREE : IDX_GRID;
        if (json_str(msg, "algoB", s, sizeof s) && algo_from(s) >= 0) app->algoB = algo_from(s);
        if (json_num(msg, "speed", &v)) app->speed = fmax(0.25, fmin(500, v));
        app->pa = p;
        world_apply_params(app->w[0], &p);
        if (app->w[1]) { Params pb = p; pb.algo = app->algoB; world_apply_params(app->w[1], &pb); }
    } else if (!strcmp(cmd, "reset")) {
        if (json_num(msg, "seed", &v)) app->seed = (unsigned long long)v;
        if (json_num(msg, "hour", &v)) app->pa.start_hour = fmax(0, fmin(23.9, v));
        reset_worlds(app);
    } else if (!strcmp(cmd, "pause")) app->paused = 1;
    else if (!strcmp(cmd, "resume")) app->paused = 0;
    else if (!strcmp(cmd, "compare")) {
        if (json_num(msg, "on", &v)) app->compare = v != 0;
        if (json_str(msg, "algoB", s, sizeof s) && algo_from(s) >= 0) app->algoB = algo_from(s);
        reset_worlds(app);               /* restart both from tick 0, same seed */
    }
    send_info(app, NULL);
}

static int serve(App *app, int port, const char *web) {
    int r = server_start(&app->srv, port, web, on_text, app);
    if (r) { fprintf(stderr, "could not listen on port %d (error %d)\n", port, r); return 1; }
    printf("Open http://localhost:%d in your browser  (Ctrl+C to stop)\n", port);
    fflush(stdout);
    reset_worlds(app);
    Buf frame = {0};
    double last = now_seconds(), budget = 0, next_frame = 0, next_metrics = 0, next_zones = 0;
    for (;;) {
        double t = now_seconds();
        double wait = fmin(next_frame, next_metrics) - t;
        if (!app->paused && budget >= 1) wait = 0;
        server_poll(&app->srv, wait > 0.05 ? 0.05 : (wait < 0 ? 0 : wait));

        /* new clients get the map info and a full snapshot */
        for (int i = 0; i < app->srv.nc; i++) {
            Client *c = app->srv.c[i];
            if (c->is_ws && c->fresh) {
                c->fresh = 0;
                send_info(app, c);
                for (int wi = 0; wi < (app->compare ? 2 : 1); wi++) {
                    build_frame(app, wi, 1, &frame);
                    ws_send(c, 2, frame.a, frame.n);
                }
            }
        }
        if (app->need_full) {
            app->need_full = 0;
            send_info(app, NULL);
            for (int wi = 0; wi < (app->compare ? 2 : 1); wi++) {
                build_frame(app, wi, 1, &frame);
                ws_broadcast(&app->srv, 2, frame.a, frame.n);
                for (int i = 0; i < app->w[wi]->nd; i++) app->w[wi]->d[i].dirty = 0;
                app->w[wi]->nev = 0;
            }
        }

        t = now_seconds();
        double dt = t - last; last = t;
        if (!app->paused) {
            budget += dt * app->speed;
            if (budget > app->speed * 0.5 + 1) budget = app->speed * 0.5 + 1;   /* don't spiral if behind */
            double deadline = t + 0.06;
            while (budget >= 1 && now_seconds() < deadline) {
                world_step(app->w[0]);
                if (app->compare) world_step(app->w[1]);
                budget -= 1;
            }
        }
        t = now_seconds();
        if (t >= next_frame) {
            next_frame = t + 0.1;
            if (server_backlog(&app->srv) < (8u << 20))
                for (int wi = 0; wi < (app->compare ? 2 : 1); wi++) {
                    build_frame(app, wi, 0, &frame);
                    ws_broadcast(&app->srv, 2, frame.a, frame.n);
                }
        }
        if (t >= next_metrics) { next_metrics = t + 0.25; send_metrics(app); }
        if (t >= next_zones) { next_zones = t + 1.0; send_zones(app); }
    }
    return 0;
}

/* ---------------- headless benchmark ---------------- */

static void bench(App *app, double hours) {
    printf("\nSame riders (seed %llu), %d drivers, %.0f requests/h baseline, %.1f h from %02d:00, %s index\n",
           app->seed, app->pa.drivers, app->pa.demand, hours, (int)app->pa.start_hour,
           app->pa.index_kind == IDX_GRID ? "grid" : "quadtree");
    printf("%-16s %8s %8s %8s %8s %8s %8s %8s %8s %9s %8s %9s\n", "algorithm", "requests", "done", "cancel%", "decline%",
           "avg wait", "p50", "p90", "util%", "INR/hr", "cache%", "ms/tick");
    double base_wait = 0;
    for (int a = 0; a < ALG_COUNT; a++) {
        Params p = app->pa; p.algo = a;
        World *w = world_new(app->g, app->hs, app->nhs, &p, app->seed);
        int ticks = (int)(hours * 3600);
        double t0 = now_seconds();
        for (int t = 0; t < ticks; t++) world_step(w);
        double el = now_seconds() - t0;
        Metrics m;
        world_metrics(w, &m);
        double req = (double)(m.tot_requests ? m.tot_requests : 1);
        printf("%-16s %8lld %8lld %7.1f%% %7.1f%% %7.0fs %7.0fs %7.0fs %7.1f%% %9.0f %7.1f%% %9.3f",
               ALG_NAMES[a], m.tot_requests, m.tot_completed, 100.0 * m.tot_cancelled / req, 100.0 * m.tot_declined / req,
               m.tot_avg_wait, m.p50_wait, m.p90_wait, 100 * m.tot_utilization, m.tot_earn_per_hr, 100 * m.cache_hit, el * 1000 / ticks);
        if (a == 0) base_wait = m.tot_avg_wait;
        else if (base_wait > 0) printf("   wait %+.1f%% vs nearest", 100.0 * (m.tot_avg_wait - base_wait) / base_wait);
        printf("   (%.0fx real time)\n", ticks / el);
        fflush(stdout);
        world_free(w);
    }
}

static void scale(App *app, int drivers, double minutes) {
    Params p = app->pa;
    p.drivers = drivers;
    p.demand = drivers * 2.6;      /* keep demand proportional to the fleet */
    World *w = world_new(app->g, app->hs, app->nhs, &p, app->seed);
    for (int t = 0; t < 600; t++) world_step(w);           /* warm up 10 sim minutes */
    int ticks = (int)(minutes * 60);
    double t0 = now_seconds();
    for (int t = 0; t < ticks; t++) world_step(w);
    double el = now_seconds() - t0;
    Metrics m;
    world_metrics(w, &m);
    printf("scale: %d drivers + %d waiting riders, %s, %s index: %.1f simulated min in %.2f s = %.1fx real time (%.2f ms/tick)\n",
           m.online, m.waiting, ALG_NAMES[p.algo], p.index_kind == IDX_GRID ? "grid" : "quadtree",
           minutes, el, ticks / el, el * 1000 / ticks);
    world_free(w);
}

int main(int argc, char **argv) {
    App app;
    memset(&app, 0, sizeof app);
    params_default(&app.pa);
    app.algoB = ALG_NEAREST;
    app.speed = 10;
    app.seed = 42;
    const char *graph_path = "data/city.graph", *web = "web";
    int port = 8080, use_grid = 0, do_bench = 0, scale_n = 0;
    double hours = 3;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *nx = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--graph") && nx) { graph_path = nx; i++; }
        else if (!strcmp(a, "--grid")) use_grid = 1;
        else if (!strcmp(a, "--port") && nx) { port = atoi(nx); i++; }
        else if (!strcmp(a, "--seed") && nx) { app.seed = strtoull(nx, NULL, 10); i++; }
        else if (!strcmp(a, "--drivers") && nx) { app.pa.drivers = atoi(nx); i++; }
        else if (!strcmp(a, "--demand") && nx) { app.pa.demand = atof(nx); i++; }
        else if (!strcmp(a, "--hours") && nx) { hours = atof(nx); i++; }
        else if (!strcmp(a, "--start") && nx) { app.pa.start_hour = atof(nx); i++; }
        else if (!strcmp(a, "--surge") && nx) { app.pa.surge_sens = atof(nx); i++; }
        else if (!strcmp(a, "--batch") && nx) { app.pa.batch_window = atoi(nx); i++; }
        else if (!strcmp(a, "--no-rebalance")) app.pa.rebalance = 0;
        else if (!strcmp(a, "--index") && nx) { app.pa.index_kind = !strcmp(nx, "quadtree") ? IDX_QUADTREE : IDX_GRID; i++; }
        else if (!strcmp(a, "--algo") && nx) { int k = algo_from(nx); if (k >= 0) app.pa.algo = k; i++; }
        else if (!strcmp(a, "--web") && nx) { web = nx; i++; }
        else if (!strcmp(a, "--dir") && nx) { if (chdir(nx)) { fprintf(stderr, "cannot cd to %s\n", nx); return 2; } i++; }
        else if (!strcmp(a, "--bench")) do_bench = 1;
        else if (!strcmp(a, "--scale") && nx) { scale_n = atoi(nx); i++; }
        else { fprintf(stderr, "unknown option %s\n", a); return 2; }
    }
    double t0 = now_seconds();
    app.g = use_grid ? NULL : graph_load(graph_path);
    if (!app.g) {
        if (!use_grid) fprintf(stderr, "no road file at %s, using a synthetic 60x60 grid city\n", graph_path);
        app.g = graph_grid(60, 60, 150.0f);
    }
    app.nhs = hotspots_load("data/hotspots.txt", app.g, &app.hs);
    fprintf(stderr, "loaded city in %.2f s, %d hotspots\n", now_seconds() - t0, app.nhs);

    if (scale_n > 0) { scale(&app, scale_n, hours * 60 > 30 ? 30 : hours * 60); return 0; }
    if (do_bench) { bench(&app, hours); return 0; }
    return serve(&app, port, web);
}
