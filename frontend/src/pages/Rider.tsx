// Rider app: choose pickup and destination on the map, see the road route and the
// price, request a ride, then watch the car come along the streets.
//
// Screens follow the trip's life on the server:
//   pickup -> dropoff -> review -> requested -> matched -> arrived -> onride -> done
import { useEffect, useRef, useState } from "react";
import { ApiError, Auth, useSession } from "../lib/auth";
import { fetchRoute, fmt, type LatLng, type Route } from "../lib/geo";
import { useLatest } from "../lib/hooks";
import { frame, Marker, RoutePath, useLeafletMap, useMapClick } from "../components/Map";
import { Panel, SignIn, Who } from "../components/Panel";

const auth = new Auth("rider");

type Step = "pickup" | "dropoff" | "review" | "requested" | "matched" | "arrived" | "onride" | "done";
type TripState = "REQUESTED" | "MATCHED" | "DRIVER_ARRIVED" | "IN_PROGRESS" | "COMPLETED" | "CANCELLED" | "EXPIRED";

interface Quote {
  quote_id: string;
  fare_cents: number;
  surge_multiplier: number;
  distance_m: number;
  duration_s: number;
}
interface Trip {
  id: number;
  state: TripState;
  driverId?: number;
  eta?: number;
  end?: TripState;
}
type RiderMsg =
  | { type: "driver_loc"; trip_id: number; lat: number; lng: number }
  | { type: "trip_update"; trip_id: number; state: TripState; driver_id?: number; eta_s?: number; driver?: { lat: number; lng: number } };

const newKey = () => (crypto.randomUUID ? crypto.randomUUID() : `${Date.now()}-${Math.random()}`);

export default function Rider() {
  const session = useSession(auth);
  const { el, map } = useLeafletMap();
  const [step, setStep] = useState<Step>("pickup");
  const [pickup, setPickup] = useState<LatLng | null>(null);
  const [dropoff, setDropoff] = useState<LatLng | null>(null);
  const [quote, setQuote] = useState<Quote | null>(null);
  const [tripRoute, setTripRoute] = useState<Route | null>(null);
  const [line, setLine] = useState<Route | null>(null);
  const [trip, setTrip] = useState<Trip | null>(null);
  const [car, setCar] = useState<LatLng | null>(null);
  const [error, setError] = useState("");
  const lastCarRoute = useRef(0);
  const framedLeg = useRef<TripState | null>(null);

  const reset = () => {
    setPickup(null);
    setDropoff(null);
    setQuote(null);
    setTripRoute(null);
    setLine(null);
    setTrip(null);
    setCar(null);
    setError("");
    framedLeg.current = null;
    setStep("pickup");
  };

  // ---- choosing places -------------------------------------------------------------
  useMapClick(map, (p) => {
    if (!session.token) return;
    if (step === "pickup") {
      setError("");
      setPickup(p);
      setStep("dropoff");
    } else if (step === "dropoff" && pickup) {
      setDropoff(p);
      setStep("review");
      void price(pickup, p);
    }
  });

  async function price(from: LatLng, to: LatLng) {
    const r = await fetchRoute(auth, from, to);
    if (r.onRoads) {
      // move both pins to the street the route starts and ends on
      from = r.points[0];
      to = r.points[r.points.length - 1];
      setPickup(from);
      setDropoff(to);
    }
    setTripRoute(r);
    setLine(r);
    frame(map, r.points);
    try {
      setQuote(
        await auth.api<Quote>("/v1/quotes", {
          method: "POST",
          body: { pickup: { lat: from[0], lng: from[1] }, dropoff: { lat: to[0], lng: to[1] } },
        }),
      );
    } catch (e) {
      setQuote(null);
      setDropoff(null);
      setLine(null);
      setStep("dropoff");
      setError(e instanceof ApiError ? e.message : "Couldn't get a price.");
    }
  }

  async function book() {
    if (!quote) return;
    try {
      // The idempotency key makes a retried request return the same trip, not a second one.
      const t = await auth.api<{ trip_id: number; state: TripState }>("/v1/trips", {
        method: "POST",
        body: { quote_id: quote.quote_id },
        headers: { "Idempotency-Key": newKey() },
      });
      setTrip({ id: t.trip_id, state: t.state });
      setError("");
      setStep("requested");
    } catch (e) {
      setError(e instanceof ApiError ? e.message : "Couldn't request the ride.");
    }
  }

  async function cancel() {
    if (!trip) return;
    try {
      await auth.api(`/v1/trips/${trip.id}/cancel`, { method: "POST", body: {} });
    } catch (e) {
      setError(e instanceof ApiError ? e.message : "Couldn't cancel.");
    }
  }

  // ---- live updates -----------------------------------------------------------------
  // Route from the car to where it's heading next, which also gives the live ETA.
  async function carRoute(at: LatLng, state: TripState) {
    lastCarRoute.current = Date.now();
    const target = state === "IN_PROGRESS" ? dropoff : pickup;
    if (!target) return;
    const r = await fetchRoute(auth, at, target);
    setLine(r);
    if (framedLeg.current !== state) {
      // once per leg: show the car and where it's going
      framedLeg.current = state;
      frame(map, [at, target, ...r.points]);
    }
    setTrip((t) => (t ? { ...t, eta: r.seconds } : t));
  }

  async function onMessage(m: RiderMsg) {
    if (!trip || m.trip_id !== trip.id) return;
    if (m.type === "driver_loc") {
      const at: LatLng = [m.lat, m.lng];
      setCar(at);
      if (Date.now() - lastCarRoute.current > 8000) await carRoute(at, trip.state);
      return;
    }
    const next: Trip = { ...trip, state: m.state };
    if (m.state === "MATCHED") {
      next.driverId = m.driver_id;
      next.eta = m.eta_s;
      setTrip(next);
      setStep("matched");
      if (m.driver) {
        const at: LatLng = [m.driver.lat, m.driver.lng];
        setCar(at);
        await carRoute(at, "MATCHED");
      }
      return;
    }
    if (m.state === "DRIVER_ARRIVED") {
      setStep("arrived");
      setLine(null);
    } else if (m.state === "IN_PROGRESS") {
      setStep("onride");
      if (car) void carRoute(car, "IN_PROGRESS");
    } else if (m.state === "COMPLETED" || m.state === "CANCELLED" || m.state === "EXPIRED") {
      next.end = m.state;
      setStep("done");
      setLine(null);
      setCar(null);
    }
    setTrip(next);
  }

  // One rider WebSocket while signed in. It reconnects after a drop, and after every
  // token refresh (the effect depends on the token, so React re-runs it).
  const handler = useLatest(onMessage);
  const [reconnects, setReconnects] = useState(0);
  useEffect(() => {
    if (!session.token) return;
    const ws = new WebSocket(auth.wsUrl("/ws/rider"));
    let closedByUs = false;
    let retry: ReturnType<typeof setTimeout> | undefined;
    ws.onmessage = (ev) => void handler.current(JSON.parse(ev.data) as RiderMsg);
    ws.onclose = () => {
      if (!closedByUs) retry = setTimeout(() => setReconnects((n) => n + 1), 1500);
    };
    return () => {
      closedByUs = true;
      clearTimeout(retry);
      ws.close();
    };
  }, [session.token, reconnects, handler]);

  // ---- screens -------------------------------------------------------------------------
  const places = (
    <ul className="places">
      <li>
        <span className="dot" />
        {pickup ? "Pickup set" : <span className="empty">Pickup: tap the map</span>}
      </li>
      <li>
        <span className="sq" />
        {dropoff ? "Destination set" : <span className="empty">Destination: tap the map</span>}
      </li>
    </ul>
  );

  let screen;
  if (!session.token) {
    screen = <SignIn auth={auth} inputId="rid" label="Rider" hint="Development sign-in: pick any rider ID. Each browser tab can be a different rider." />;
  } else if (step === "pickup") {
    screen = (
      <>
        <p className="step-title">Where are you?</p>
        <p className="hint">Tap the map to set your pickup.</p>
        {places}
      </>
    );
  } else if (step === "dropoff") {
    screen = (
      <>
        <p className="step-title">Where to?</p>
        <p className="hint">Tap the map to set your destination.</p>
        {places}
        <button className="secondary" id="again" onClick={reset}>
          Change pickup
        </button>
      </>
    );
  } else if (step === "review") {
    screen = !quote ? (
      <p className="step-title">Getting a price…</p>
    ) : (
      <>
        <p className="step-title">Your ride</p>
        <div className="big">
          {fmt.money(quote.fare_cents)}
          {quote.surge_multiplier > 1 && <small>{quote.surge_multiplier.toFixed(1)}× busy</small>}
        </div>
        <div className="facts">
          <div>
            Distance<b>{fmt.km(tripRoute?.meters ?? quote.distance_m)}</b>
          </div>
          <div>
            Ride time<b>{fmt.min(tripRoute?.seconds ?? quote.duration_s)} min</b>
          </div>
        </div>
        {tripRoute && !tripRoute.onRoads && <p className="msg">The server has no road map loaded, so this is a straight-line estimate.</p>}
        <button id="book" onClick={book}>
          Request ride
        </button>
        <button className="secondary" id="again" onClick={reset}>
          Change places
        </button>
      </>
    );
  } else if (step === "requested") {
    screen = (
      <>
        <p className="status">Request sent</p>
        <p className="step-title">Finding you a driver</p>
        <p className="hint">Offering your ride to the nearest drivers by driving time.</p>
        <button className="danger" id="cancel" onClick={cancel}>
          Cancel ride
        </button>
      </>
    );
  } else if (step === "matched") {
    screen = (
      <>
        <p className="status">Driver #{trip?.driverId} is on the way</p>
        <div className="big" id="eta">
          {trip?.eta ? fmt.min(trip.eta) : "–"}
          <small>min away</small>
        </div>
        <p className="hint">Following the roads to your pickup.</p>
        <button className="danger" id="cancel" onClick={cancel}>
          Cancel ride
        </button>
      </>
    );
  } else if (step === "arrived") {
    screen = (
      <>
        <p className="status">Driver #{trip?.driverId}</p>
        <p className="step-title">Your driver is here</p>
        <p className="hint">Meet them at the green pin.</p>
        <button className="danger" id="cancel" onClick={cancel}>
          Cancel ride
        </button>
      </>
    );
  } else if (step === "onride") {
    screen = (
      <>
        <p className="status">On your way</p>
        <div className="big" id="eta">
          {trip?.eta ? fmt.min(trip.eta) : "–"}
          <small>min to go</small>
        </div>
        <p className="hint">Arriving at your destination.</p>
      </>
    );
  } else {
    const end = trip?.end;
    screen = (
      <>
        <p className="step-title">{end === "COMPLETED" ? "You've arrived" : end === "EXPIRED" ? "No driver was free" : "Ride cancelled"}</p>
        {end === "COMPLETED" && (
          <>
            <div className="big">{fmt.money(quote?.fare_cents ?? 0)}</div>
            <p className="hint">Charged for this ride.</p>
          </>
        )}
        {end === "EXPIRED" && <p className="hint">Nobody could take the ride within a minute. Try again.</p>}
        <button id="again" onClick={reset}>
          Book another ride
        </button>
      </>
    );
  }

  return (
    <>
      <div className="map" ref={el} aria-label="Map" />
      <Marker map={map} at={pickup} kind="pickup" />
      <Marker map={map} at={dropoff} kind="dest" />
      <Marker map={map} at={car} kind="car" glide />
      <RoutePath map={map} route={line} />
      <Panel
        title="Ride-Booking Platform"
        who={
          <Who
            session={session}
            label="Rider"
            blurb="Book a ride on a real street map"
            onSignOut={() => {
              reset();
              auth.signOut();
            }}
          />
        }
      >
        {screen}
        {error && <p className="msg error">{error}</p>}
      </Panel>
    </>
  );
}
