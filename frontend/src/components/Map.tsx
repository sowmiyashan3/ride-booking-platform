// The street map and the things drawn on it, as React components.
//
// Leaflet manages its own DOM, so React doesn't render the map itself. Instead
// useLeafletMap() creates one Leaflet map in an effect, and <Marker> / <RoutePath>
// are components that render nothing: each one adds a Leaflet layer when it mounts,
// updates it when its props change, and removes it when it unmounts. The pages then
// describe the map declaratively ("there is a pickup pin here, a route there") and
// React keeps Leaflet in sync.
import L from "leaflet";
import "leaflet/dist/leaflet.css";
import { useEffect, useRef, useState } from "react";
import type { LatLng, Route } from "../lib/geo";

export interface AppConfig {
  center: LatLng;
  road_routes: boolean;
}

declare global {
  interface Window {
    ulMap?: L.Map; // handle for the automated browser test
  }
}

export function useLeafletMap() {
  const el = useRef<HTMLDivElement>(null);
  const [map, setMap] = useState<L.Map | null>(null);
  const [config, setConfig] = useState<AppConfig | null>(null);

  useEffect(() => {
    let m: L.Map | undefined;
    let cancelled = false;
    fetch("/v1/app/config")
      .then((r) => r.json() as Promise<AppConfig>)
      .then((cfg) => {
        if (cancelled || !el.current) return;
        m = L.map(el.current, { zoomControl: false }).setView(cfg.center, 14);
        L.control.zoom({ position: "bottomright" }).addTo(m);
        // Real street map: OpenStreetMap data, CARTO style. Needs internet.
        L.tileLayer("https://{s}.basemaps.cartocdn.com/rastertiles/voyager/{z}/{x}/{y}{r}.png", {
          maxZoom: 19,
          subdomains: "abcd",
          attribution:
            '&copy; <a href="https://www.openstreetmap.org/copyright">OpenStreetMap</a> contributors &copy; <a href="https://carto.com/attributions">CARTO</a>',
        }).addTo(m);
        window.ulMap = m;
        setConfig(cfg);
        setMap(m);
      });
    return () => {
      cancelled = true;
      m?.remove();
    };
  }, []);

  return { el, map, config };
}

/** Calls `onClick` with the tapped point. The latest callback is always used. */
export function useMapClick(map: L.Map | null, onClick: (p: LatLng) => void) {
  const latest = useRef(onClick);
  latest.current = onClick;
  useEffect(() => {
    if (!map) return;
    const h = (e: L.LeafletMouseEvent) => latest.current([e.latlng.lat, e.latlng.lng]);
    map.on("click", h);
    return () => {
      map.off("click", h);
    };
  }, [map]);
}

const ICONS = {
  pickup: () => L.divIcon({ className: "", html: '<div class="pin"></div>', iconSize: [18, 18], iconAnchor: [9, 9] }),
  dest: () => L.divIcon({ className: "", html: '<div class="pin dest"></div>', iconSize: [18, 18], iconAnchor: [9, 9] }),
  car: () => L.divIcon({ className: "", html: '<div class="carm"></div>', iconSize: [22, 22], iconAnchor: [11, 11] }),
  me: () => L.divIcon({ className: "", html: '<div class="carm me"></div>', iconSize: [22, 22], iconAnchor: [11, 11] }),
};

const reducedMotion = () => window.matchMedia("(prefers-reduced-motion: reduce)").matches;

/** A pin or car on the map. With `glide`, position changes animate over ~1 s
 *  (positions arrive once a second, so the car moves smoothly instead of jumping). */
export function Marker({ map, at, kind, glide = false }: { map: L.Map | null; at: LatLng | null; kind: keyof typeof ICONS; glide?: boolean }) {
  const marker = useRef<L.Marker | null>(null);
  const frame = useRef(0);
  const visible = map !== null && at !== null;

  useEffect(() => {
    if (!map || !at) return;
    const m = L.marker(at, { icon: ICONS[kind](), keyboard: false, zIndexOffset: kind === "car" || kind === "me" ? 500 : 0 }).addTo(map);
    marker.current = m;
    return () => {
      cancelAnimationFrame(frame.current);
      m.remove();
      marker.current = null;
    };
    // created once per (map, kind, visible); later positions are applied below
  }, [map, kind, visible]);

  useEffect(() => {
    const m = marker.current;
    if (!m || !at) return;
    cancelAnimationFrame(frame.current);
    if (!glide || reducedMotion()) return void m.setLatLng(at);
    const from = m.getLatLng();
    const t0 = performance.now();
    const tick = (t: number) => {
      const f = Math.min(1, (t - t0) / 950);
      m.setLatLng([from.lat + (at[0] - from.lat) * f, from.lng + (at[1] - from.lng) * f]);
      if (f < 1) frame.current = requestAnimationFrame(tick);
    };
    frame.current = requestAnimationFrame(tick);
  }, [at, glide]);

  return null;
}

/** A route line with a white casing. Dashed when it's a straight-line guess. */
export function RoutePath({ map, route }: { map: L.Map | null; route: Route | null }) {
  const layers = useRef<{ casing: L.Polyline; line: L.Polyline } | null>(null);
  useEffect(() => {
    if (!map) return;
    const color = getComputedStyle(document.documentElement).getPropertyValue("--route").trim();
    const casing = L.polyline([], { color: "#fff", weight: 9, opacity: 0.95, interactive: false }).addTo(map);
    const line = L.polyline([], { color, weight: 5, interactive: false }).addTo(map);
    layers.current = { casing, line };
    return () => {
      casing.remove();
      line.remove();
      layers.current = null;
    };
  }, [map]);
  useEffect(() => {
    const l = layers.current;
    if (!l) return;
    const pts = route?.points ?? [];
    l.casing.setLatLngs(pts);
    l.line.setLatLngs(pts);
    l.line.setStyle({ dashArray: route && !route.onRoads ? "8 8" : undefined });
  }, [route, map]);
  return null;
}

/** Zooms the map to show these points, leaving room for the panel on the left. */
export function frame(map: L.Map | null, points: LatLng[]) {
  if (!map || points.length === 0) return;
  const wide = window.innerWidth > 640;
  map.fitBounds(L.latLngBounds(points), {
    paddingTopLeft: wide ? [400, 60] : [40, 40],
    paddingBottomRight: wide ? [60, 60] : [40, Math.round(window.innerHeight * 0.55)],
    maxZoom: 16,
  });
}
