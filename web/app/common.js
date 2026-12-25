// Shared by the rider and driver apps: sign-in tokens, API calls, the real street
// map, road routes, and moving a marker smoothly along a route.

// ---- sign-in -----------------------------------------------------------------
// Development login: POST /v1/auth/dev-token gives an access token (15 min) and a
// refresh token. The access token is kept in memory and in this tab's
// sessionStorage (so a reload keeps you signed in, and a rider tab and a driver tab
// don't share an identity). It is refreshed a minute before it expires.
const KEY = "ul-session-" + location.pathname;
export const session = JSON.parse(sessionStorage.getItem(KEY) || "null") || {};
let refreshTimer = null;
const listeners = new Set();
export function onTokenChange(fn) { listeners.add(fn); }

function save(s) {
  Object.assign(session, s);
  sessionStorage.setItem(KEY, JSON.stringify(session));
  clearTimeout(refreshTimer);
  const msLeft = session.expires_at - Date.now() - 60000;
  refreshTimer = setTimeout(refresh, Math.max(5000, msLeft));
  listeners.forEach((fn) => fn(session));
}

export async function signIn(role, id) {
  const r = await fetch("/v1/auth/dev-token", {
    method: "POST", headers: { "content-type": "application/json" },
    body: JSON.stringify({ role, id: Number(id) }),
  });
  const j = await r.json();
  if (!r.ok) throw new Error(j.message || j.error || "sign-in failed");
  save({ role, id: j.id, token: j.access_token, refresh: j.refresh_token, expires_at: Date.now() + j.expires_in_s * 1000 });
}

export async function refresh() {
  if (!session.refresh) return false;
  const r = await fetch("/v1/auth/refresh", {
    method: "POST", headers: { "content-type": "application/json" },
    body: JSON.stringify({ refresh_token: session.refresh }),
  });
  if (!r.ok) { signOut(); return false; }
  const j = await r.json();
  save({ token: j.access_token, refresh: j.refresh_token, expires_at: Date.now() + j.expires_in_s * 1000 });
  return true;
}

export function signOut() {
  if (session.token) {
    fetch("/v1/auth/logout", {
      method: "POST", headers: { "content-type": "application/json", authorization: "Bearer " + session.token },
      body: JSON.stringify({ refresh_token: session.refresh }),
    }).catch(() => {});
  }
  clearTimeout(refreshTimer);
  for (const k of Object.keys(session)) delete session[k];
  sessionStorage.removeItem(KEY);
}
if (session.token) save({});  // after a reload: re-arm the refresh timer

// ---- API ---------------------------------------------------------------------
export async function api(path, { method = "GET", body, headers = {} } = {}, retried = false) {
  const r = await fetch(path, {
    method,
    headers: { "content-type": "application/json", authorization: "Bearer " + session.token, ...headers },
    body: body === undefined ? undefined : JSON.stringify(body),
  });
  if (r.status === 401 && !retried && (await refresh())) return api(path, { method, body, headers }, true);
  let j = {};
  try { j = await r.json(); } catch { /* empty body */ }
  if (!r.ok) {
    const e = new Error(explain(j.error) || j.message || `request failed (${r.status})`);
    e.status = r.status; e.code = j.error;
    throw e;
  }
  return j;
}

function explain(code) {
  return {
    outside_service_area: "That pickup is outside the area we serve. Pick a point inside the city.",
    rider_has_active_trip: "This rider already has a ride in progress. Sign in with another rider ID.",
    quote_expired: "That price expired. Get a new price.",
    wrong_node: "That area belongs to another server.",
    token_revoked: "You were signed out. Sign in again.",
  }[code];
}

export function wsUrl(path) {
  const proto = location.protocol === "https:" ? "wss:" : "ws:";
  return `${proto}//${location.host}${path}?token=${encodeURIComponent(session.token)}`;
}

// ---- the map ---------------------------------------------------------------------
// Real street map tiles (OpenStreetMap data, CARTO style). Needs internet.
export async function makeMap() {
  const cfg = await fetch("/v1/app/config").then((r) => r.json());
  const map = L.map("map", { zoomControl: false }).setView(cfg.center, 14);
  L.control.zoom({ position: "bottomright" }).addTo(map);
  L.tileLayer("https://{s}.basemaps.cartocdn.com/rastertiles/voyager/{z}/{x}/{y}{r}.png", {
    maxZoom: 19, subdomains: "abcd",
    attribution: '&copy; <a href="https://www.openstreetmap.org/copyright">OpenStreetMap</a> contributors &copy; <a href="https://carto.com/attributions">CARTO</a>',
  }).addTo(map);
  return { map, cfg };
}

export const icons = {
  pickup: () => L.divIcon({ className: "", html: '<div class="pin"></div>', iconSize: [18, 18], iconAnchor: [9, 9] }),
  dest: () => L.divIcon({ className: "", html: '<div class="pin dest"></div>', iconSize: [18, 18], iconAnchor: [9, 9] }),
  car: (me = false) => L.divIcon({ className: "", html: `<div class="carm${me ? " me" : ""}"></div>`, iconSize: [22, 22], iconAnchor: [11, 11] }),
};

// ---- road routes -------------------------------------------------------------------
// GET /v1/route returns the fastest route as a line that follows the streets. If
// the server has no road graph, fall back to a dashed straight line (and say so).
export async function route(from, to) {
  try {
    const r = await api(`/v1/route?from=${from[0]},${from[1]}&to=${to[0]},${to[1]}`);
    return { points: r.points, seconds: r.seconds, meters: r.meters, onRoads: true };
  } catch (e) {
    const m = L.latLng(from).distanceTo(L.latLng(to));
    return { points: [from, to], seconds: (m * 1.3) / 8, meters: m * 1.3, onRoads: false };
  }
}

export class RouteLine {
  constructor(map, color = getComputedStyle(document.documentElement).getPropertyValue("--route").trim()) {
    this.casing = L.polyline([], { color: "#fff", weight: 9, opacity: 0.95, interactive: false }).addTo(map);
    this.line = L.polyline([], { color, weight: 5, opacity: 1, interactive: false }).addTo(map);
  }
  show(r) {
    this.casing.setLatLngs(r.points);
    this.line.setLatLngs(r.points);
    this.line.setStyle({ dashArray: r.onRoads ? null : "8 8" });
  }
  clear() { this.casing.setLatLngs([]); this.line.setLatLngs([]); }
  bounds() { return this.line.getBounds(); }
}

// Moves along a polyline at a given speed (m/s). The driver app uses it to "drive".
export class PathMover {
  constructor(points, mps) {
    this.p = points.map((x) => L.latLng(x));
    this.i = 1; this.pos = this.p[0]; this.mps = mps;
  }
  get done() { return this.i >= this.p.length; }
  step(dt) {
    let left = this.mps * dt;
    while (left > 0 && this.i < this.p.length) {
      const next = this.p[this.i], d = this.pos.distanceTo(next);
      if (d <= left) { this.pos = next; left -= d; this.i++; }
      else {
        const f = left / d;
        this.pos = L.latLng(this.pos.lat + (next.lat - this.pos.lat) * f, this.pos.lng + (next.lng - this.pos.lng) * f);
        left = 0;
      }
    }
    return this.pos;
  }
}

// Glides a marker to a new position over `ms` (positions arrive once a second).
export function glide(marker, to, ms = 950) {
  const from = marker.getLatLng(), t0 = performance.now();
  if (window.matchMedia("(prefers-reduced-motion: reduce)").matches) return marker.setLatLng(to);
  cancelAnimationFrame(marker._glide);
  const tick = (t) => {
    const f = Math.min(1, (t - t0) / ms);
    marker.setLatLng([from.lat + (to[0] - from.lat) * f, from.lng + (to[1] - from.lng) * f]);
    if (f < 1) marker._glide = requestAnimationFrame(tick);
  };
  marker._glide = requestAnimationFrame(tick);
}

// ---- formatting ----------------------------------------------------------------------
export const fmt = {
  money: (cents) => "$" + (cents / 100).toFixed(2),
  min: (s) => Math.max(1, Math.round(s / 60)),
  km: (m) => (m / 1000).toFixed(m < 10000 ? 1 : 0) + " km",
};
export const $ = (sel) => document.querySelector(sel);
export function randomId() { return 1 + Math.floor(Math.random() * 99999); }
export function esc(s) { return String(s).replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" })[c]); }
