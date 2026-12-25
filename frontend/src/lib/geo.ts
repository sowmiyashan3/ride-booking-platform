// Road routes, distances, moving along a route, and number formatting.
// Pure functions (no React, no Leaflet), so they are unit-tested in geo.test.ts.
import type { Auth } from "./auth";

export type LatLng = [number, number];

export interface Route {
  points: LatLng[];
  seconds: number;
  meters: number;
  onRoads: boolean; // false = the server has no road graph; this is a straight-line guess
}

const R = 6_371_000;
const rad = (d: number) => (d * Math.PI) / 180;

/** Great-circle distance in meters. */
export function distance(a: LatLng, b: LatLng): number {
  const dLat = rad(b[0] - a[0]);
  const dLng = rad(b[1] - a[1]);
  const h = Math.sin(dLat / 2) ** 2 + Math.cos(rad(a[0])) * Math.cos(rad(b[0])) * Math.sin(dLng / 2) ** 2;
  return 2 * R * Math.asin(Math.sqrt(h));
}

/** GET /v1/route: the fastest route as a line that follows every bend of the streets.
 *  Without a road graph on the server, falls back to a dashed straight line. */
export async function fetchRoute(auth: Auth, from: LatLng, to: LatLng): Promise<Route> {
  try {
    const r = await auth.api<{ points: LatLng[]; seconds: number; meters: number }>(
      `/v1/route?from=${from[0]},${from[1]}&to=${to[0]},${to[1]}`,
    );
    return { ...r, onRoads: true };
  } catch {
    const m = distance(from, to) * 1.3;
    return { points: [from, to], seconds: m / 8, meters: m, onRoads: false };
  }
}

/** Moves along a polyline at `mps` meters per second. The driver app uses it to drive. */
export class PathMover {
  pos: LatLng;
  i = 1;
  constructor(readonly points: LatLng[], public mps: number, readonly baseMps = mps) {
    this.pos = points[0];
  }
  get done() {
    return this.i >= this.points.length;
  }
  step(dt: number): LatLng {
    let left = this.mps * dt;
    while (left > 0 && !this.done) {
      const next = this.points[this.i];
      const d = distance(this.pos, next);
      if (d <= left) {
        this.pos = next;
        left -= d;
        this.i++;
      } else {
        const f = left / d;
        this.pos = [this.pos[0] + (next[0] - this.pos[0]) * f, this.pos[1] + (next[1] - this.pos[1]) * f];
        left = 0;
      }
    }
    return this.pos;
  }
  /** Meters still to drive. */
  remaining(): number {
    if (this.done) return 0;
    let d = distance(this.pos, this.points[this.i]);
    for (let k = this.i; k + 1 < this.points.length; k++) d += distance(this.points[k], this.points[k + 1]);
    return d;
  }
}

/** A driver's GPS ping, exactly as the phones send it:
 *  u64 seq | f64 lat | f64 lng | i64 timestamp_ms, 32 bytes, little-endian. */
export function encodePing(seq: number, at: LatLng, tsMs: number): ArrayBuffer {
  const b = new ArrayBuffer(32);
  const v = new DataView(b);
  v.setBigUint64(0, BigInt(seq), true);
  v.setFloat64(8, at[0], true);
  v.setFloat64(16, at[1], true);
  v.setBigInt64(24, BigInt(tsMs), true);
  return b;
}

export const fmt = {
  money: (cents: number) => "$" + (cents / 100).toFixed(2),
  min: (s: number) => Math.max(1, Math.round(s / 60)),
  km: (m: number) => (m / 1000).toFixed(m < 10_000 ? 1 : 0) + " km",
};

export const randomId = () => 1 + Math.floor(Math.random() * 99_999);
