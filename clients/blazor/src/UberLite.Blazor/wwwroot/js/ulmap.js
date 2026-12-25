// Thin Leaflet wrapper called from C# (Services/LeafletMap.cs) through JS interop.
// C# says WHAT should be on the map; this file only knows HOW to draw it.
(function () {
  const maps = {};

  const icons = {
    car: { color: "#111827", fill: "#111827", radius: 9, label: "🚗" },
    me: { color: "#111827", fill: "#111827", radius: 9, label: "🚗" },
    pickup: { color: "#15803d", fill: "#22c55e", radius: 8 },
    dropoff: { color: "#b91c1c", fill: "#ef4444", radius: 8 },
  };

  function makeMarker(lat, lng, kind) {
    const style = icons[kind] || icons.pickup;
    if (style.label) {
      return L.marker([lat, lng], {
        icon: L.divIcon({ className: "ul-car", html: `<span>${style.label}</span>`, iconSize: [28, 28], iconAnchor: [14, 14] }),
        keyboard: false,
      });
    }
    return L.circleMarker([lat, lng], { radius: style.radius, color: style.color, fillColor: style.fill, fillOpacity: 0.9, weight: 3 });
  }

  // Moves a marker smoothly over ~0.9 s (about one GPS ping), so cars glide instead of jumping.
  function glideTo(marker, lat, lng) {
    if (marker._ulAnim) cancelAnimationFrame(marker._ulAnim);
    const from = marker.getLatLng();
    const start = performance.now();
    const dur = 900;
    const step = (now) => {
      const t = Math.min(1, (now - start) / dur);
      marker.setLatLng([from.lat + (lat - from.lat) * t, from.lng + (lng - from.lng) * t]);
      if (t < 1) marker._ulAnim = requestAnimationFrame(step);
    };
    marker._ulAnim = requestAnimationFrame(step);
  }

  window.ulMap = {
    create(id, dotnetRef, lat, lng, zoom) {
      if (maps[id]) this.destroy(id);
      const map = L.map(id, { zoomControl: true }).setView([lat, lng], zoom);
      L.tileLayer("https://{s}.basemaps.cartocdn.com/rastertiles/voyager/{z}/{x}/{y}{r}.png", {
        maxZoom: 19,
        subdomains: "abcd",
        attribution: '&copy; <a href="https://www.openstreetmap.org/copyright">OpenStreetMap</a> &copy; <a href="https://carto.com/attributions">CARTO</a>',
      }).addTo(map);
      map.on("click", (e) => dotnetRef.invokeMethodAsync("OnMapClick", e.latlng.lat, e.latlng.lng));
      maps[id] = { map, layers: {} };
      // The panel and map are laid out by CSS after first render; make Leaflet re-measure.
      setTimeout(() => map.invalidateSize(), 0);
    },

    setMarker(id, key, lat, lng, kind, glide) {
      const m = maps[id];
      if (!m) return;
      const existing = m.layers[key];
      if (existing && existing._ulKind === kind) {
        if (glide) glideTo(existing, lat, lng);
        else existing.setLatLng([lat, lng]);
        return;
      }
      if (existing) m.map.removeLayer(existing);
      const marker = makeMarker(lat, lng, kind).addTo(m.map);
      marker._ulKind = kind;
      m.layers[key] = marker;
    },

    setLine(id, key, points, dashed, color) {
      const m = maps[id];
      if (!m) return;
      if (m.layers[key]) m.map.removeLayer(m.layers[key]);
      m.layers[key] = L.polyline(points, { color, weight: 5, opacity: 0.8, dashArray: dashed ? "8 8" : null }).addTo(m.map);
    },

    remove(id, key) {
      const m = maps[id];
      if (!m || !m.layers[key]) return;
      m.map.removeLayer(m.layers[key]);
      delete m.layers[key];
    },

    fit(id, points) {
      const m = maps[id];
      if (!m || points.length === 0) return;
      if (points.length === 1) m.map.panTo(points[0]);
      else m.map.fitBounds(L.latLngBounds(points), { padding: [60, 60], maxZoom: 16 });
    },

    destroy(id) {
      const m = maps[id];
      if (!m) return;
      m.map.remove();
      delete maps[id];
    },
  };

  // sessionStorage helpers for Services/BrowserStorage.cs
  window.ulStore = {
    get: (k) => sessionStorage.getItem(k),
    set: (k, v) => sessionStorage.setItem(k, v),
    remove: (k) => sessionStorage.removeItem(k),
  };
})();
