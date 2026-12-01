/* The simulation world: drivers, riders, demand generator, dispatcher,
 * pricing engine and metrics. One tick = one simulated second. */
#ifndef SIM_H
#define SIM_H

#include "graph.h"
#include "route.h"
#include "spatial.h"
#include "ringq.h"
#include "util.h"

enum { ALG_NEAREST = 0, ALG_BATCH_HUNGARIAN = 1, ALG_BATCH_GREEDY = 2, ALG_COUNT };
enum { D_IDLE = 0, D_TO_PICKUP = 1, D_ON_TRIP = 2, D_REPOSITION = 3, D_OFFLINE = 4 };
enum { R_FREE = 0, R_WAITING = 1, R_ASSIGNED = 2, R_RIDING = 3 };
enum { EV_RIDER_REMOVE = 0, EV_RIDER_ADD = 1, EV_RIDER_ASSIGNED = 2 };

extern const char *ALG_NAMES[ALG_COUNT];

typedef struct {
    int drivers;           /* fleet size */
    double demand;         /* ride requests per hour at a normal (1.0x) hour */
    double surge_sens;     /* 0 = surge off, 1 = normal, 2 = aggressive */
    int algo;              /* ALG_* */
    int index_kind;        /* IDX_GRID / IDX_QUADTREE */
    int rebalance;         /* idle drivers drift toward demand */
    int batch_window;      /* seconds between batched matching rounds */
    double start_hour;     /* simulated clock at tick 0 */
    /* fare = max(min_fare, base + per_km*km + per_min*min) * surge */
    double base_fare, per_km, per_min, min_fare, driver_share;
} Params;

void params_default(Params *p);

typedef struct {
    char name[40];
    float x, y;
    double w_morning, w_evening;   /* how often trips START here, am / pm */
    double sigma;                  /* spread in metres */
} Hotspot;

/* Loads hotspots ("name lat lon w_am w_pm sigma"). Returns count. */
int hotspots_load(const char *path, const Graph *g, Hotspot **out);

typedef struct {
    int state;
    int node;               /* node at the start of the current edge / parked */
    int *path, plen, pcap;  /* route as edge ids */
    int pidx;               /* index of the edge being driven */
    float prog;             /* metres along path[pidx] */
    float x, y;
    int rider;
    int zone;               /* zone where counted as available, -1 if not */
    int idle_since;
    int retiring;
    double earnings;
    int trips;
    unsigned char dirty;
} Driver;

typedef struct {
    int state;
    int origin, dest;
    int t_req, t_assign, t_pick;
    int patience;           /* seconds the rider will wait unassigned */
    float trip_s, trip_m;   /* quoted trip (free-flow seconds, metres) */
    float fare, surge;
    int driver;
    int zone;
} Rider;

typedef struct {
    int open;               /* waiting, unassigned requests that start here */
    int avail;              /* idle or repositioning drivers here */
    int req_minute;         /* requests counted this minute */
    float demand_ema;       /* requests per minute, smoothed */
    float surge;
} Zone;

typedef struct {
    int requests, pickups, completed, cancelled, declined;
    double wait_sum, eta_sum, trip_sum, fare_sum, driver_pay;
    double busy_ds, online_ds, surge_sum;
    int surge_n;
} Bucket;

typedef struct { unsigned char kind; int id; float x, y; } RiderEvent;

#define NBUCKET 15          /* rolling window: last 15 simulated minutes */
#define WAIT_HIST 240       /* 10 s bins up to 40 minutes */

typedef struct {
    double hour;
    int online, idle, to_pickup, on_trip, repos, waiting;
    double avg_wait, p50_wait, p90_wait, avg_eta, avg_trip, utilization;
    double earn_per_hr, completed_per_hr, cancel_rate, decline_rate, avg_surge, avg_fare;
    long long tot_requests, tot_completed, tot_cancelled, tot_declined, tot_pickups;
    double tot_avg_wait, tot_utilization, tot_earn_per_hr;
    double cache_hit, dispatch_ms, congestion;
} Metrics;

typedef struct World {
    const Graph *g;
    const Hotspot *hs; int nhs;
    Params p;
    unsigned long long seed;
    int tick;
    Rng rng_demand, rng_fleet, rng_behave;

    Driver *d; int nd, dcap;
    int count[5];           /* drivers per state */
    Rider *r; int nr, rcap;
    int *rfree, nrfree, rfreecap;
    RingQ queue;

    SpatialIndex idx;
    Search search;
    RouteCache cache;

    Zone *zones; int zcols, zrows; float zsize;
    double *pre_o, *pre_d;  /* prefix sums of hotspot weights (origin / dest) */

    Bucket bk[NBUCKET]; int bk_minute;
    Bucket total;
    int hist[WAIT_HIST];
    double dispatch_time; long long dispatch_rounds;

    int record_events;
    RiderEvent *ev; int nev, evcap;

    /* scratch */
    int *tmp_path, tmp_cap;
    int *colmap; unsigned *colstamp; unsigned colcur; int colcap;
} World;

World *world_new(const Graph *g, const Hotspot *hs, int nhs, const Params *p, unsigned long long seed);
void world_free(World *w);
void world_step(World *w);
void world_apply_params(World *w, const Params *p);
void world_metrics(World *w, Metrics *m);
double world_hour(const World *w);
double world_congestion(const World *w);
int world_zone_of(const World *w, float x, float y);

#endif
