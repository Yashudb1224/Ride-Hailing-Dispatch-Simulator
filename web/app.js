// Frontend for the dispatch simulator: decodes binary delta frames from the
// C server and draws thousands of agents (cars and rider pins) on a canvas
// over a Leaflet map.
'use strict';

const STATE_COLOR = ['#1f9a55', '#d48806', '#2563eb', '#0e9aa4']; // idle, pickup, trip, repositioning
const RIDER_COLOR = { 1: '#d93a2b', 2: '#e9771a' };                  // waiting, driver on the way
const FRAME_MS = 100;
const $ = (id) => document.getElementById(id);
const NICE = { 'nearest': 'Nearest driver', 'batch-hungarian': 'Batched, Hungarian', 'batch-greedy': 'Batched, greedy' };
const nice = (a) => NICE[a] || a;

let ws = null, info = null, compare = false;
const worlds = [makeWorld(), makeWorld()];
const layers = { surge: true, demand: false, hot: true };

function makeWorld() {
  return {
    cap: 0, lat: null, lon: null, plat: null, plon: null, st: null, alive: null, ang: null,
    riders: new Map(), frameAt: 0, zones: null, metrics: null, map: null, canvas: null, hotLayer: null,
  };
}

function ensure(w, n) {
  if (n <= w.cap) return;
  let cap = Math.max(1024, w.cap);
  while (cap < n) cap *= 2;
  const grow = (a, T) => { const b = new T(cap); if (a) b.set(a); return b; };
  w.lat = grow(w.lat, Float32Array); w.lon = grow(w.lon, Float32Array);
  w.plat = grow(w.plat, Float32Array); w.plon = grow(w.plon, Float32Array);
  w.st = grow(w.st, Uint8Array); w.alive = grow(w.alive, Uint8Array); w.ang = grow(w.ang, Float32Array);
  w.cap = cap;
}

// ---------- maps ----------
function makeMap(id, w) {
  const map = L.map(id, { zoomControl: true, preferCanvas: true, attributionControl: true, zoomSnap: 0.25 });
  L.tileLayer('https://tile.openstreetmap.org/{z}/{x}/{y}.png', {
    maxZoom: 19, className: 'map-tiles',
    attribution: '&copy; <a href="https://www.openstreetmap.org/copyright">OpenStreetMap</a> contributors',
  }).addTo(map);
  const canvas = document.createElement('canvas');
  canvas.className = 'dots';
  map.getContainer().appendChild(canvas);
  w.map = map; w.canvas = canvas;
  w.hotLayer = L.layerGroup().addTo(map);
  return map;
}

const mapA = makeMap('mapA', worlds[0]);
const mapB = makeMap('mapB', worlds[1]);
let syncing = false;
function sync(src, dst) {
  src.on('move', () => {
    if (syncing || !compare) return;
    syncing = true; dst.setView(src.getCenter(), src.getZoom(), { animate: false }); syncing = false;
  });
}
sync(mapA, mapB); sync(mapB, mapA);

function sizeCanvas(w) {
  const r = w.map.getContainer().getBoundingClientRect(), dpr = window.devicePixelRatio || 1;
  if (w.canvas.width !== Math.round(r.width * dpr) || w.canvas.height !== Math.round(r.height * dpr)) {
    w.canvas.width = Math.round(r.width * dpr); w.canvas.height = Math.round(r.height * dpr);
    w.canvas.style.width = r.width + 'px'; w.canvas.style.height = r.height + 'px';
  }
  return dpr;
}

function heatColor(t, alpha) { // 0..1 -> amber..red
  const r = Math.round(235 - 20 * t), g = Math.round(150 - 110 * t), b = Math.round(40 - 10 * t);
  return `rgba(${r},${g},${b},${alpha})`;
}

function draw(w) {
  if (!w.map || w.map.getContainer().offsetParent === null) return;
  const dpr = sizeCanvas(w), ctx = w.canvas.getContext('2d'), map = w.map;
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, w.canvas.width, w.canvas.height);
  const z = map.getZoom();

  // zones: surge multiplier or demand heat
  if (info && w.zones && (layers.surge || layers.demand)) {
    const zi = info.zone;
    for (let r = 0; r < zi.rows; r++) for (let c = 0; c < zi.cols; c++) {
      const k = r * zi.cols + c;
      let t = 0;
      if (layers.surge) t = Math.min(1, (w.zones.surge[k] - 1) / 1.5);
      else t = Math.min(1, w.zones.demand[k] / 6);
      if (t <= 0.02) continue;
      const a = map.latLngToContainerPoint([zi.lat0 + r * zi.dlat, zi.lon0 + c * zi.dlon]);
      const b = map.latLngToContainerPoint([zi.lat0 + (r + 1) * zi.dlat, zi.lon0 + (c + 1) * zi.dlon]);
      ctx.fillStyle = heatColor(t, 0.10 + 0.25 * t);
      ctx.fillRect(a.x, b.y, b.x - a.x, a.y - b.y);
      if (layers.surge && z >= 13 && w.zones.surge[k] >= 1.2) {
        ctx.fillStyle = 'rgba(120,30,10,0.9)';
        ctx.font = '500 13px "Instrument Sans", system-ui, sans-serif';
        ctx.fillText(w.zones.surge[k].toFixed(1) + 'x', a.x + 3, b.y + 12);
      }
    }
  }

  const t = Math.min(1, (performance.now() - w.frameAt) / FRAME_MS);
  const size = map.getSize();
  const cs = z >= 16 ? 22 : z >= 15 ? 18 : z >= 14 ? 14 : z >= 13 ? 11 : 8;   // car length, px
  const ps = z >= 16 ? 22 : z >= 15 ? 18 : z >= 14 ? 15 : z >= 13 ? 12 : 9;   // rider pin height, px

  // drivers: small cars pointing the way they drive, interpolated between frames
  for (let i = 0; i < w.cap; i++) {
    if (!w.alive[i]) continue;
    const la = w.plat[i] + (w.lat[i] - w.plat[i]) * t, lo = w.plon[i] + (w.lon[i] - w.plon[i]) * t;
    const p = map.latLngToContainerPoint([la, lo]);
    if (p.x < -cs || p.y < -cs || p.x > size.x + cs || p.y > size.y + cs) continue;
    const img = carSprite(w.st[i], cs, dpr), a = w.ang[i], c = Math.cos(a), s = Math.sin(a);
    ctx.setTransform(dpr * c, dpr * s, -dpr * s, dpr * c, dpr * p.x, dpr * p.y);
    ctx.drawImage(img, -img.cssW / 2, -img.cssH / 2, img.cssW, img.cssH);
  }
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

  // riders: person pins, drawn on top so waiting riders are never hidden
  for (const [, r] of w.riders) {
    const p = map.latLngToContainerPoint([r.lat, r.lon]);
    if (p.x < -ps || p.y < -ps || p.x > size.x + ps || p.y > size.y + ps) continue;
    const img = pinSprite(r.kind, ps, dpr);
    ctx.drawImage(img, p.x - img.cssW / 2, p.y - img.cssH, img.cssW, img.cssH);   // pin tip on the spot
  }
}

// ---------- icons (pre-rendered once per colour and size, then stamped) ----------
const sprites = new Map();

function makeCanvas(wCss, hCss, dpr) {
  const c = document.createElement('canvas');
  c.width = Math.ceil(wCss * dpr); c.height = Math.ceil(hCss * dpr);
  c.cssW = wCss; c.cssH = hCss;
  const g = c.getContext('2d');
  g.scale(dpr, dpr);
  return [c, g];
}

function roundRect(g, x, y, w, h, r) {
  g.beginPath();
  g.moveTo(x + r, y); g.lineTo(x + w - r, y); g.quadraticCurveTo(x + w, y, x + w, y + r);
  g.lineTo(x + w, y + h - r); g.quadraticCurveTo(x + w, y + h, x + w - r, y + h);
  g.lineTo(x + r, y + h); g.quadraticCurveTo(x, y + h, x, y + h - r);
  g.lineTo(x, y + r); g.quadraticCurveTo(x, y, x + r, y);
  g.closePath();
}

// top-down car, nose pointing up (north before rotation)
function carSprite(state, len, dpr) {
  const key = `c${state}-${len}-${dpr}`;
  let c = sprites.get(key);
  if (c) return c;
  const wid = Math.round(len * 0.56), pad = 2;
  let g;
  [c, g] = makeCanvas(wid + pad * 2, len + pad * 2, dpr);
  const x = pad, y = pad, r = Math.max(1.5, wid * 0.32);
  roundRect(g, x, y, wid, len, r);
  g.fillStyle = STATE_COLOR[state] || '#666';
  g.fill();
  g.lineWidth = len >= 14 ? 1.4 : 1;
  g.strokeStyle = '#ffffff';
  g.stroke();
  if (len >= 10) {
    g.fillStyle = 'rgba(255,255,255,0.85)';
    roundRect(g, x + wid * 0.16, y + len * 0.2, wid * 0.68, len * 0.17, 1.2);   // windscreen
    g.fill();
    g.fillStyle = 'rgba(255,255,255,0.55)';
    roundRect(g, x + wid * 0.2, y + len * 0.72, wid * 0.6, len * 0.11, 1);     // rear window
    g.fill();
  }
  sprites.set(key, c);
  return c;
}

// map pin with a person inside: red = waiting, orange = a driver is coming
function pinSprite(kind, h, dpr) {
  const key = `p${kind}-${h}-${dpr}`;
  let c = sprites.get(key);
  if (c) return c;
  const wid = Math.round(h * 0.78), pad = 1.5;
  let g;
  [c, g] = makeCanvas(wid + pad * 2, h + pad * 2, dpr);
  const cx = pad + wid / 2, R = wid / 2, cy = pad + R, tip = pad + h;
  g.beginPath();
  g.moveTo(cx, tip);
  g.bezierCurveTo(cx - R * 0.35, tip - R * 0.7, cx - R, cy + R * 0.55, cx - R, cy);
  g.arc(cx, cy, R, Math.PI, 0);
  g.bezierCurveTo(cx + R, cy + R * 0.55, cx + R * 0.35, tip - R * 0.7, cx, tip);
  g.closePath();
  g.fillStyle = RIDER_COLOR[kind] || RIDER_COLOR[1];
  g.fill();
  g.lineWidth = h >= 14 ? 1.4 : 1;
  g.strokeStyle = '#ffffff';
  g.stroke();
  // person: head and shoulders
  g.fillStyle = '#ffffff';
  g.beginPath(); g.arc(cx, cy - R * 0.28, R * 0.26, 0, Math.PI * 2); g.fill();
  g.beginPath(); g.arc(cx, cy + R * 0.48, R * 0.46, Math.PI, 0); g.closePath(); g.fill();
  sprites.set(key, c);
  return c;
}

function loop() {
  draw(worlds[0]);
  if (compare) draw(worlds[1]);
  requestAnimationFrame(loop);
}
requestAnimationFrame(loop);

// ---------- binary frames ----------
function onFrame(buf) {
  const v = new DataView(buf);
  const wi = v.getUint8(1), full = v.getUint8(2) & 1;
  const nd = v.getUint32(8, true), ne = v.getUint32(12, true);
  const w = worlds[wi];
  let o = 24;
  if (full) { if (w.alive) w.alive.fill(0); w.riders.clear(); }
  // start a new interpolation segment from wherever dots are drawn now
  const t = Math.min(1, (performance.now() - w.frameAt) / FRAME_MS);
  for (let i = 0; i < w.cap; i++) {
    if (!w.alive[i]) continue;
    w.plat[i] = w.plat[i] + (w.lat[i] - w.plat[i]) * t;
    w.plon[i] = w.plon[i] + (w.lon[i] - w.plon[i]) * t;
  }
  for (let k = 0; k < nd; k++, o += 13) {
    const id = v.getUint32(o, true), la = v.getFloat32(o + 4, true), lo = v.getFloat32(o + 8, true), s = v.getUint8(o + 12);
    ensure(w, id + 1);
    if (s === 4) { w.alive[id] = 0; continue; } // offline
    const jump = !w.alive[id] || full || Math.abs(w.lat[id] - la) > 0.01 || Math.abs(w.lon[id] - lo) > 0.01;
    if (jump) { w.plat[id] = la; w.plon[id] = lo; }
    else {   // heading from the last position: 0 = north, clockwise on screen
      const dla = la - w.lat[id], dlo = (lo - w.lon[id]) * Math.cos(la * Math.PI / 180);
      if (dla * dla + dlo * dlo > 1e-11) w.ang[id] = Math.atan2(dlo, dla);
    }
    w.lat[id] = la; w.lon[id] = lo; w.st[id] = s; w.alive[id] = 1;
  }
  for (let k = 0; k < ne; k++, o += 13) {
    const kind = v.getUint8(o), id = v.getUint32(o + 1, true), la = v.getFloat32(o + 5, true), lo = v.getFloat32(o + 9, true);
    if (kind === 0) w.riders.delete(id); else w.riders.set(id, { lat: la, lon: lo, kind });
  }
  w.frameAt = performance.now();
}

// ---------- charts ----------
const charts = {};
function makeChart(id, fmt) {
  const ctx = $(id).getContext('2d');
  return new Chart(ctx, {
    type: 'line',
    data: { labels: [], datasets: [
      { label: 'A', data: [], borderColor: '#1f1e1c', borderWidth: 1.5, pointRadius: 0, tension: 0.25 },
      { label: 'B', data: [], borderColor: '#2456d3', borderWidth: 1.5, pointRadius: 0, tension: 0.25, hidden: true },
    ] },
    options: {
      animation: false, responsive: true, maintainAspectRatio: false,
      plugins: { legend: { display: false }, tooltip: { callbacks: { label: (c) => `${c.dataset.label}: ${fmt(c.parsed.y)}` } } },
      scales: {
        x: { ticks: { color: '#8a8d93', maxTicksLimit: 5, font: { size: 12, family: 'Instrument Sans' } }, grid: { display: false }, border: { color: 'rgba(31,30,28,.12)' } },
        y: { ticks: { color: '#8a8d93', maxTicksLimit: 4, font: { size: 12, family: 'Instrument Sans' } }, grid: { color: '#f0efec' }, border: { display: false }, beginAtZero: true },
      },
    },
  });
}
charts.wait = makeChart('c-wait', (y) => y.toFixed(1) + ' min');
charts.util = makeChart('c-util', (y) => y.toFixed(0) + '%');
charts.earn = makeChart('c-earn', (y) => '₹' + y.toFixed(0));
charts.queue = makeChart('c-queue', (y) => y.toFixed(0));

const hist = { labels: [], a: { wait: [], util: [], earn: [], queue: [] }, b: { wait: [], util: [], earn: [], queue: [] } };
let lastChartMinute = -1;
const MAXPTS = 240;

function pushChartPoint() {
  const ma = worlds[0].metrics, mb = worlds[1].metrics;
  if (!ma) return;
  const minute = Math.floor(ma.hour * 60);
  if (minute === lastChartMinute) return;
  lastChartMinute = minute;
  hist.labels.push(clock(ma.hour));
  const add = (h, m) => {
    h.wait.push(m ? m.avg_wait / 60 : null); h.util.push(m ? m.util * 100 : null);
    h.earn.push(m ? m.earn_hr : null); h.queue.push(m ? m.waiting : null);
  };
  add(hist.a, ma); add(hist.b, compare ? mb : null);
  if (hist.labels.length > MAXPTS) {
    hist.labels.shift();
    for (const h of [hist.a, hist.b]) for (const k in h) h[k].shift();
  }
  for (const k of ['wait', 'util', 'earn', 'queue']) {
    const c = charts[k];
    c.data.labels = hist.labels;
    c.data.datasets[0].data = hist.a[k];
    c.data.datasets[0].label = nice(ma.algo);
    c.data.datasets[1].data = hist.b[k];
    c.data.datasets[1].hidden = !compare;
    if (mb) c.data.datasets[1].label = nice(mb.algo);
    c.update('none');
  }
}

function resetCharts() {
  hist.labels.length = 0;
  for (const h of [hist.a, hist.b]) for (const k in h) h[k].length = 0;
  lastChartMinute = -1;
}

// ---------- stats ----------
function clock(h) {
  const m = Math.floor((h % 24) * 60);
  return String(Math.floor(m / 60)).padStart(2, '0') + ':' + String(m % 60).padStart(2, '0');
}
const fmtMin = (s) => (s / 60).toFixed(1) + ' min';

function statCol(m, title) {
  const items = [
    ['Average wait', fmtMin(m.avg_wait)], ['Slowest 10% wait', fmtMin(m.p90_wait)],
    ['Riders waiting', m.waiting], ['Drivers busy', (m.util * 100).toFixed(0) + '%'],
    ['Idle drivers', (m.idle + m.repos).toLocaleString()], ['Going to pickup', m.pickup.toLocaleString()],
    ['On a trip', m.trip.toLocaleString()], ['Trips per hour', Math.round(m.done_hr).toLocaleString()],
    ['Earnings per driver-hour', '₹' + m.earn_hr.toFixed(0)], ['Average fare', '₹' + m.fare.toFixed(0)],
    ['Average surge', m.surge.toFixed(2) + 'x'], ['Cancelled', (m.cancel * 100).toFixed(1) + '%'],
    ['Refused the price', (m.decline * 100).toFixed(1) + '%'], ['Route cache hits', (m.cache * 100).toFixed(0) + '%'],
    ['Dispatch time per tick', m.dispatch_ms.toFixed(2) + ' ms'],
  ];
  return `<div class="statcol"><h3>${title}</h3>` +
    items.map(([k, v]) => `<div class="stat"><b>${v}</b><span>${k}</span></div>`).join('') + '</div>';
}

function renderStats() {
  const ma = worlds[0].metrics, mb = worlds[1].metrics;
  if (!ma) return;
  $('clock').textContent = clock(ma.hour);
  $('traffic').textContent = ma.paused ? 'Paused' : `${ma.speed}x speed, traffic ${ma.congestion.toFixed(1)}x`;
  $('stats').innerHTML = statCol(ma, nice(ma.algo)) + (compare && mb ? statCol(mb, nice(mb.algo)) : '');
  $('tagA').textContent = nice(ma.algo);
  if (mb) $('tagB').textContent = nice(mb.algo);
}

// ---------- controls ----------
let pending = {}, timer = null;
function send(obj) { if (ws && ws.readyState === 1) ws.send(JSON.stringify(obj)); }
function sendParams(obj) {
  Object.assign(pending, obj);
  clearTimeout(timer);
  timer = setTimeout(() => { send(Object.assign({ cmd: 'params' }, pending)); pending = {}; }, 150);
}

const outputs = {
  drivers: (v) => Number(v).toLocaleString(), demand: (v) => Number(v).toLocaleString(),
  surge: (v) => Number(v).toFixed(1), speed: (v) => v + 'x', batch: (v) => v + ' s',
};
for (const id of Object.keys(outputs)) {
  $(id).addEventListener('input', (e) => {
    $('o-' + id).textContent = outputs[id](e.target.value);
    sendParams({ [id]: Number(e.target.value) });
  });
}
for (const id of ['algo', 'index']) $(id).addEventListener('change', (e) => sendParams({ [id]: e.target.value }));
$('rebalance').addEventListener('change', (e) => sendParams({ rebalance: e.target.checked ? 1 : 0 }));
for (const id of ['base_fare', 'per_km', 'per_min']) $(id).addEventListener('change', (e) => sendParams({ [id]: Number(e.target.value) }));
$('pause').addEventListener('click', () => send({ cmd: worlds[0].metrics && worlds[0].metrics.paused ? 'resume' : 'pause' }));
$('reset').addEventListener('click', () => { resetCharts(); send({ cmd: 'reset' }); });
$('compare').addEventListener('click', () => {
  resetCharts();
  send({ cmd: 'compare', on: compare ? 0 : 1, algoB: $('algoB').value });
});
$('l-surge').addEventListener('change', (e) => { layers.surge = e.target.checked; if (layers.surge) { layers.demand = false; $('l-demand').checked = false; } });
$('l-demand').addEventListener('change', (e) => { layers.demand = e.target.checked; if (layers.demand) { layers.surge = false; $('l-surge').checked = false; } });
$('l-hot').addEventListener('change', (e) => { layers.hot = e.target.checked; drawHotspots(); });

function drawHotspots() {
  for (const w of worlds) {
    w.hotLayer.clearLayers();
    if (!layers.hot || !info) continue;
    for (const h of info.hotspots) {
      L.tooltip({ permanent: true, direction: 'center', className: 'hot-label' })
        .setLatLng([h.lat, h.lon]).setContent(h.name.replace(/_/g, ' ')).addTo(w.hotLayer);
    }
  }
}

let firstInfo = true;
function onInfo(m) {
  info = m;
  const p = m.params;
  for (const [k, v] of Object.entries({ drivers: p.drivers, demand: p.demand, surge: p.surge, speed: m.speed, batch: p.batch })) {
    $(k).value = v; $('o-' + k).textContent = outputs[k](v);
  }
  $('algo').value = p.algo; $('index').value = p.index; $('rebalance').checked = !!p.rebalance;
  $('base_fare').value = p.base_fare; $('per_km').value = p.per_km; $('per_min').value = p.per_min;
  $('pause').textContent = m.paused ? 'Resume' : 'Pause';
  const wasCompare = compare;
  compare = !!m.compare;
  $('wrapB').classList.toggle('hidden', !compare);
  $('compare').textContent = compare ? 'Stop comparing' : 'Compare side by side';
  $('compare').classList.toggle('primary', !compare);
  if (compare) $('algoB').value = m.algoB;
  if (firstInfo) {
    firstInfo = false;
    mapA.fitBounds(m.bounds);
    mapB.fitBounds(m.bounds);
    drawHotspots();
  }
  if (wasCompare !== compare) setTimeout(() => {
    mapA.invalidateSize(); mapB.invalidateSize();
    if (compare) mapB.setView(mapA.getCenter(), mapA.getZoom(), { animate: false });
  }, 50);
  if (!compare) worlds[1].metrics = null;
}

// ---------- connection ----------
function connect() {
  ws = new WebSocket(`ws://${location.host}/ws`);
  ws.binaryType = 'arraybuffer';
  ws.onopen = () => { $('conn').textContent = 'Connected to the simulator'; $('conn').className = 'conn ok'; };
  ws.onclose = () => {
    $('conn').textContent = 'Disconnected, retrying'; $('conn').className = 'conn bad';
    setTimeout(connect, 1500);
  };
  ws.onmessage = (e) => {
    if (typeof e.data !== 'string') { onFrame(e.data); return; }
    const m = JSON.parse(e.data);
    if (m.type === 'info') onInfo(m);
    else if (m.type === 'metrics') {
      worlds[m.world].metrics = m;
      if (m.world === 0 || !compare) { renderStats(); pushChartPoint(); }
      else renderStats();
      $('pause').textContent = m.paused ? 'Resume' : 'Pause';
    } else if (m.type === 'zones') worlds[m.world].zones = m;
  };
}
connect();
window.addEventListener('resize', () => { mapA.invalidateSize(); mapB.invalidateSize(); });
