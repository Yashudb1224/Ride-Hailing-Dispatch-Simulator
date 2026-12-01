"""Download a drivable road network from OpenStreetMap and write it as a
compact text graph that the C simulator loads.

Usage:  python tools/fetch_osm.py [south west north east] [out_file]
        python tools/fetch_osm.py --from-json data/osm_raw.json [out_file]
(If Python's HTTPS certificates fail, download with curl -- see README -- and
use --from-json.)
Default area: central Bengaluru (Majestic, MG Road, Indiranagar, Koramangala,
Jayanagar, Malleshwaram).

Output format (data/city.graph):
    N M
    N lines:  lat lon
    M lines:  u v length_m speed_kmh        (directed edges, 0-based ids)
"""
import json
import math
import sys
import urllib.parse
import urllib.request

BBOX = (12.905, 77.55, 13.01, 77.67)  # south, west, north, east
OUT = "data/city.graph"

# Typical free-flow speeds in Bengaluru traffic, km/h.
SPEED = {
    "motorway": 55, "motorway_link": 35,
    "trunk": 40, "trunk_link": 30,
    "primary": 32, "primary_link": 25,
    "secondary": 28, "secondary_link": 22,
    "tertiary": 24, "tertiary_link": 20,
    "unclassified": 20, "residential": 18, "living_street": 10,
}


def parse_speed(tag, default):
    if not tag:
        return default
    try:
        v = float(tag.split()[0])
        if "mph" in tag:
            v *= 1.609
        # Posted limits overstate real speeds in city traffic.
        return max(8.0, min(v * 0.7, default * 1.4))
    except ValueError:
        return default


def haversine(a, b):
    r = 6371000.0
    la1, lo1, la2, lo2 = map(math.radians, (a[0], a[1], b[0], b[1]))
    h = math.sin((la2 - la1) / 2) ** 2 + math.cos(la1) * math.cos(la2) * math.sin((lo2 - lo1) / 2) ** 2
    return 2 * r * math.asin(math.sqrt(h))


def main():
    bbox = BBOX
    out = OUT
    if len(sys.argv) >= 3 and sys.argv[1] == "--from-json":
        with open(sys.argv[2], encoding="utf-8") as f:
            data = json.load(f)
        if len(sys.argv) >= 4:
            out = sys.argv[3]
        return convert(data, out)
    if len(sys.argv) >= 5:
        bbox = tuple(float(x) for x in sys.argv[1:5])
    if len(sys.argv) == 6:
        out = sys.argv[5]
    s, w, n, e = bbox
    types = "|".join(SPEED)
    query = (
        f'[out:json][timeout:180];'
        f'way["highway"~"^({types})$"]({s},{w},{n},{e});'
        f'out body;>;out skel qt;'
    )
    print("Querying Overpass API ...", flush=True)
    req = urllib.request.Request(
        "https://overpass-api.de/api/interpreter",
        data=urllib.parse.urlencode({"data": query}).encode(),
        headers={"User-Agent": "dispatch-sim-course-project/1.0"},
    )
    with urllib.request.urlopen(req, timeout=300) as r:
        data = json.load(r)
    convert(data, out)


def convert(data, out):
    coords = {}
    ways = []
    for el in data["elements"]:
        if el["type"] == "node":
            coords[el["id"]] = (el["lat"], el["lon"])
        elif el["type"] == "way":
            ways.append(el)

    ids = {}
    nodes = []
    edges = []

    def nid(osm_id):
        if osm_id not in ids:
            ids[osm_id] = len(nodes)
            nodes.append(coords[osm_id])
        return ids[osm_id]

    for wy in ways:
        tags = wy.get("tags", {})
        hw = tags.get("highway")
        spd = parse_speed(tags.get("maxspeed"), SPEED.get(hw, 18))
        oneway = tags.get("oneway", "no")
        if hw in ("motorway", "motorway_link") or tags.get("junction") == "roundabout":
            oneway = tags.get("oneway", "yes")
        refs = [r for r in wy["nodes"] if r in coords]
        for a, b in zip(refs, refs[1:]):
            u, v = nid(a), nid(b)
            if u == v:
                continue
            d = haversine(nodes[u], nodes[v])
            if oneway == "-1":
                edges.append((v, u, d, spd))
            else:
                edges.append((u, v, d, spd))
                if oneway not in ("yes", "true", "1"):
                    edges.append((v, u, d, spd))

    with open(out, "w") as f:
        f.write(f"{len(nodes)} {len(edges)}\n")
        for la, lo in nodes:
            f.write(f"{la:.7f} {lo:.7f}\n")
        for u, v, d, sp in edges:
            f.write(f"{u} {v} {d:.1f} {sp:.1f}\n")
    print(f"Wrote {out}: {len(nodes)} nodes, {len(edges)} directed edges from {len(ways)} ways")


if __name__ == "__main__":
    main()
