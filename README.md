# Ride-Hailing Dispatch Simulator

A miniature Uber/Ola backend written in C. Thousands of simulated drivers and
riders move around the **real road network of central Bengaluru** (from
OpenStreetMap), a dispatcher matches every request to a driver, prices react to
supply and demand, and a browser map shows it all live.

Data Structures course project: Vishnu S Makam (1RZ25CS204), Yash R Udbalker (1RZ25CS209).

## Run it

Needs `gcc` and `make` (on Windows, MinGW's `mingw32-make`). No libraries.

```sh
make                      # or: mingw32-make
./dispatch_sim            # then open http://localhost:8080
```

The road file `data/city.graph` is included (78,927 intersections, 166,633
one-way road segments after cleaning). To rebuild it or use another area:

```sh
python tools/fetch_osm.py                         # central Bengaluru
python tools/fetch_osm.py 12.90 77.55 13.01 77.67 # any south west north east box
```

If Python's HTTPS certificates fail, download with curl and convert:

```sh
curl -o data/osm_raw.json --data-urlencode 'data=[out:json];way["highway"~"^(motorway|motorway_link|trunk|trunk_link|primary|primary_link|secondary|secondary_link|tertiary|tertiary_link|unclassified|residential|living_street)$"](12.905,77.55,13.01,77.67);out body;>;out skel qt;' https://overpass-api.de/api/interpreter
python tools/fetch_osm.py --from-json data/osm_raw.json
```

Other modes:

```sh
./dispatch_sim --bench --hours 3 --start 7.5   # all algorithms, same riders, headless
./dispatch_sim --scale 20000                   # how fast a big fleet simulates
./dispatch_sim --grid                          # synthetic grid city instead of OSM
```

Options: `--drivers N --demand REQ_PER_HOUR --seed N --start HOUR --index grid|quadtree
--algo nearest|batch-hungarian|batch-greedy --surge X --batch SECONDS --no-rebalance --port N`.

## What happens each tick (1 tick = 1 simulated second)

1. **Demand generator** creates riders (Poisson arrivals, rush-hour profile, hotspots).
2. Each rider gets a **fare quote**; some refuse a surged price.
3. Riders who waited too long **cancel**.
4. The **dispatcher** matches waiting riders to drivers.
5. Drivers **move along road edges** at speeds slowed by time-of-day traffic.
6. Idle drivers **drift toward demand and surge** (zone rebalancing).
7. **Surge** multipliers update per 1 km zone; metrics are recorded.

## Data structures and where they are

| Part | Structure | File |
|---|---|---|
| City model | Directed graph in **CSR** (adjacency list packed into flat arrays), forward and reverse | `src/graph.c` |
| Cleaning the map | **Kosaraju's SCC** with explicit stacks, keeps the largest strongly connected part so every point can reach every other | `src/graph.c` |
| Snap a point to a road | **Uniform grid** of nodes, ring search | `src/graph.c` |
| Driver lookup | **Uniform grid** with intrusive **doubly linked lists** per cell, or a **quadtree** (switchable live) | `src/spatial.c` |
| Routing | **A\*** with a **binary min-heap**; stamp arrays avoid clearing O(V) memory per search | `src/route.c`, `src/heap.c` |
| Pricing many drivers at once | **Reverse Dijkstra** from the rider, stops when every candidate driver is reached | `src/route.c` |
| Route cache | **Hash map + LRU doubly linked list** (8,192 routes) | `src/route.c` |
| Request intake | **FIFO ring buffer** | `src/ringq.h` |
| Batched matching | **Cost matrix + Hungarian method** O(n²m), or **greedy** over sorted pairs | `src/hungarian.c` |
| Surge pricing | **Array of zone counters**, updated in O(1) on every state change | `src/sim.c` |
| Demand hotspots | **Prefix sums + binary search** for weighted random choice | `src/sim.c` |
| Reproducibility | **Seeded PCG32** generator, separate streams for demand, fleet and behaviour | `src/util.h` |
| Live stats | **Ring of per-minute buckets** (rolling 15 min) and a wait-time **histogram** for p50/p90 | `src/sim.c` |
| Streaming | **Dirty flags** per driver, so each frame sends only drivers that moved | `src/main.c` |
| Server | HTTP + **WebSocket** (SHA-1, base64, framing) on plain sockets | `src/ws.c` |

## Dispatch algorithms

- **nearest**: every request, as soon as it arrives, takes the idle driver with the
  shortest *road* time among the 8 closest drivers.
- **batch-hungarian**: requests collect for a few seconds (default 5). Then a
  riders × drivers matrix of pickup times is solved so the total wait is as low
  as possible.
- **batch-greedy**: the same batch, solved by repeatedly taking the cheapest
  remaining rider-driver pair. It's faster and close to optimal.

Comparison mode in the browser runs two algorithms side by side on **identical
riders** (same seed, same arrival times, origins, destinations and patience).

## Fares

`fare = max(₹60, ₹40 + ₹12/km + ₹1.5/min) × surge`. The driver keeps 80%.
All of these can be changed live in the panel.

## Results

Measured on a laptop with `./dispatch_sim --bench --hours 3 --start 7.5`. That is the
morning rush, 07:30 to 10:30, with 1,500 drivers and the same 14,087 ride requests
(seed 42) given to every algorithm:

| Algorithm | Completed | Avg wait | Median wait | p90 wait | Cancelled | Refused price | Drivers busy | ₹ per driver-hour |
|---|---|---|---|---|---|---|---|---|
| nearest | 7,649 | 9.7 min | 9.8 min | 19.8 min | 2.9% | 31.8% | 87.0% | 283 |
| batch-hungarian | 9,033 | 4.8 min | 3.9 min | 10.4 min | 5.3% | 19.9% | 86.8% | 306 |
| batch-greedy | 9,075 | 4.7 min | 3.8 min | 10.3 min | 5.2% | 20.0% | 86.6% | 307 |

**Batched matching cut the average wait by about 50% and completed 18% more trips
than nearest-driver, with the same fleet and the same riders.** Shorter pickups free
drivers sooner, which keeps surge lower, so fewer riders refuse the price.

Greedy batching is within 1% of the Hungarian optimum here. That is because in a
5-second batch most riders have their own nearby drivers, so there are few conflicts
to resolve.

Speed of the C core (nearest-driver dispatch, uniform grid, on the full Bengaluru
map with 78,927 intersections):

| Fleet | Simulated per real second |
|---|---|
| 1,500 drivers (whole 3 h run) | 76x real time (quadtree: 193x) |
| 5,000 drivers | 59x real time |
| 20,000 drivers | 16x real time |

Grid and quadtree give nearly identical dispatch results, because both return the
same nearest drivers apart from ties.

## Not built yet

These were stretch goals in the plan: ride pooling, electric vehicles with
charging, and contraction hierarchies. Demand prediction is simple: each zone
keeps a moving average of requests, and idle drivers use it to choose where to
drift.

## Map data

Road data © OpenStreetMap contributors, available under the
[Open Database License](https://www.openstreetmap.org/copyright).
