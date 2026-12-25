// Driver app. This page IS the driver's phone: it opens the same /ws/driver socket as
// the real apps and the simulator, sends a 32-byte binary GPS ping every second, answers
// offers with the same JSON commands, and drives along real road routes.
//
// Screens: place -> ready -> idle -> offer -> topickup -> waiting -> ontrip -> idle
import { useEffect, useRef, useState } from "react";
import { Auth, useSession } from "../lib/auth";
import { encodePing, fetchRoute, fmt, PathMover, type LatLng, type Route } from "../lib/geo";
import { useInterval, useLatest } from "../lib/hooks";
import { frame, Marker, RoutePath, useLeafletMap, useMapClick } from "../components/Map";
import { Panel, SignIn, SpeedPicker, Who } from "../components/Panel";

const auth = new Auth("driver");

type Step = "place" | "ready" | "idle" | "offer" | "topickup" | "waiting" | "ontrip";
const OFFER_SECONDS = 15;
const MAX_MPS = 55; // the server rejects pings faster than 70 m/s as GPS spoofing

interface Offer {
  trip_id: number;
  fare_cents: number;
  distance_to_pickup_m: number;
  pickup_eta_s?: number;
}
interface Trip {
  id: number;
  pickup: LatLng;
  dropoff: LatLng;
  fare: number;
}
type DriverMsg =
  | { type: "welcome"; trip_id?: number; trip_state?: string }
  | { type: "handoff"; node: number; url: string }
  | ({ type: "offer" } & Offer)
  | { type: "offer_expired" | "offer_cancelled"; trip_id: number }
  | { type: "trip_assigned"; trip_id: number; pickup: { lat: number; lng: number }; dropoff: { lat: number; lng: number } }
  | { type: "ack"; trip_id: number; state: string }
  | { type: "trip_completed" | "trip_cancelled"; trip_id: number }
  | { type: "error"; error: string };

declare global {
  interface Window {
    ulState?: () => unknown; // for the automated browser test
  }
}

export default function Driver() {
  const session = useSession(auth);
  const { el, map } = useLeafletMap();
  const [step, setStep] = useState<Step>("place");
  const [me, setMe] = useState<LatLng | null>(null);
  const [online, setOnline] = useState(false);
  const [offer, setOffer] = useState<Offer | null>(null);
  const [offerLeft, setOfferLeft] = useState(OFFER_SECONDS);
  const [trip, setTrip] = useState<Trip | null>(null);
  const [line, setLine] = useState<Route | null>(null);
  const [speed, setSpeed] = useState(1);
  const [progress, setProgress] = useState({ done: true, eta: 0 });
  const [stats, setStats] = useState({ rides: 0, earned: 0 });
  const [note, setNote] = useState("");

  const mover = useRef<PathMover | null>(null); // changes every second: kept out of React state
  const ws = useRef<WebSocket | null>(null);
  const seq = useRef(0);

  // ---- driving ------------------------------------------------------------------------
  // Drives the road route. Base speed = the route's own average speed (so it takes as
  // long as it really would), times the 1x/4x/10x speed-up.
  async function driveTo(from: LatLng, target: LatLng, show: boolean) {
    const r = await fetchRoute(auth, from, target);
    const base = Math.min(r.meters / Math.max(1, r.seconds), 20);
    mover.current = new PathMover([from, ...r.points, target], Math.min(MAX_MPS, base * speed), base);
    setProgress({ done: false, eta: r.seconds / speed });
    setLine(show ? r : null);
    return r;
  }

  function changeSpeed(x: number) {
    setSpeed(x);
    const m = mover.current;
    if (m) m.mps = Math.min(MAX_MPS, m.baseMps * x);
  }

  // One tick per second: move the car, send a GPS ping (if online), update the ETA.
  useInterval(
    () => {
      let pos = me!;
      const m = mover.current;
      if (m && !m.done) {
        pos = m.step(1);
        setMe(pos);
        if (m.done) setLine(null);
      }
      if (online && ws.current?.readyState === WebSocket.OPEN) {
        seq.current += 1;
        ws.current.send(encodePing(seq.current, pos, Date.now()));
      }
      // While a new route is being fetched there is no mover yet: keep "not arrived".
      if (m) setProgress({ done: m.done, eta: m.remaining() / m.mps });
    },
    me ? 1000 : null,
  );

  useMapClick(map, async (p) => {
    if (!session.token) return;
    if (step === "place") {
      const r = await fetchRoute(auth, p, p); // snaps the car to the nearest street corner
      setMe(r.points[0]);
      setStep("ready");
    } else if ((step === "idle" || step === "ready") && me) {
      await driveTo(me, p, false);
    }
  });

  // ---- the driver WebSocket ---------------------------------------------------------------
  const send = (m: object) => {
    if (ws.current?.readyState === WebSocket.OPEN) ws.current.send(JSON.stringify(m));
  };

  async function onMessage(m: DriverMsg) {
    switch (m.type) {
      case "welcome":
        setNote(m.trip_id ? `You have ride #${m.trip_id} in progress (${m.trip_state}).` : "");
        break;
      case "handoff":
        setNote("This area is served by another server; reconnecting there.");
        break;
      case "offer":
        setOffer(m);
        setOfferLeft(OFFER_SECONDS);
        setStep("offer");
        break;
      case "offer_expired":
      case "offer_cancelled":
        setOffer(null);
        setStep("idle");
        setNote(m.type === "offer_expired" ? "The request timed out." : "The rider cancelled.");
        break;
      case "trip_assigned": {
        const t: Trip = { id: m.trip_id, pickup: [m.pickup.lat, m.pickup.lng], dropoff: [m.dropoff.lat, m.dropoff.lng], fare: offer?.fare_cents ?? 0 };
        setTrip(t);
        setOffer(null);
        setNote("");
        mover.current = null;
        setProgress({ done: false, eta: 0 }); // "I've arrived" stays off until the car gets there
        setStep("topickup");
        if (me) {
          const r = await driveTo(me, t.pickup, true);
          frame(map, r.points);
        }
        break;
      }
      case "ack":
        if (!trip || m.trip_id !== trip.id) break;
        if (m.state === "DRIVER_ARRIVED") setStep("waiting");
        else if (m.state === "IN_PROGRESS") {
          mover.current = null;
          setProgress({ done: false, eta: 0 });
          setStep("ontrip");
          if (me) await driveTo(me, trip.dropoff, true);
        }
        break;
      case "trip_completed":
      case "trip_cancelled":
        if (!trip || m.trip_id !== trip.id) break;
        if (m.type === "trip_completed") {
          setStats((s) => ({ rides: s.rides + 1, earned: s.earned + trip.fare }));
          setNote(`Ride complete: ${fmt.money(trip.fare)} earned.`);
        } else setNote("The rider cancelled the ride.");
        setTrip(null);
        setLine(null);
        mover.current = null;
        setProgress({ done: true, eta: 0 });
        setStep("idle");
        break;
      case "error":
        setNote(`Server: ${m.error}`);
        break;
    }
  }

  // Connected while online. Reconnects after a drop, and after every token refresh.
  const handler = useLatest(onMessage);
  const [reconnects, setReconnects] = useState(0);
  useEffect(() => {
    if (!online || !session.token) return;
    const sock = new WebSocket(auth.wsUrl("/ws/driver"));
    sock.binaryType = "arraybuffer";
    seq.current = 0; // sequence numbers restart with each connection
    ws.current = sock;
    let closedByUs = false;
    let retry: ReturnType<typeof setTimeout> | undefined;
    sock.onmessage = (ev) => void handler.current(JSON.parse(ev.data) as DriverMsg);
    sock.onclose = (ev) => {
      if (closedByUs) return;
      if (ev.reason !== "handoff") setNote("Connection lost. Reconnecting…");
      retry = setTimeout(() => setReconnects((n) => n + 1), 1500);
    };
    return () => {
      closedByUs = true;
      clearTimeout(retry);
      sock.close();
      if (ws.current === sock) ws.current = null;
    };
  }, [online, session.token, reconnects, handler]);

  // Offer countdown (the server withdraws the offer after 15 s on its own).
  useInterval(() => setOfferLeft((s) => Math.max(0, s - 1)), step === "offer" ? 1000 : null);

  useEffect(() => {
    window.ulState = () => ({ step, online, done: mover.current?.done, i: mover.current?.i, mps: mover.current?.mps });
  });

  function answer(type: "accept" | "decline") {
    if (!offer) return;
    send({ type, trip_id: offer.trip_id });
    if (type === "decline") {
      setOffer(null);
      setStep("idle");
    }
  }

  function signOut() {
    setOnline(false);
    auth.signOut();
    mover.current = null;
    setMe(null);
    setTrip(null);
    setOffer(null);
    setLine(null);
    setNote("");
    setStep("place");
  }

  // ---- screens -------------------------------------------------------------------------
  const eta = (
    <div className="big" id="eta">
      {progress.done ? "0" : fmt.min(progress.eta)}
      <small>min</small>
    </div>
  );
  let screen;
  if (!session.token) {
    screen = <SignIn auth={auth} inputId="did" label="Driver" hint="Development sign-in: pick any driver ID." />;
  } else if (step === "place") {
    screen = (
      <>
        <p className="step-title">Where's your car?</p>
        <p className="hint">Tap the map to place your car on a street.</p>
      </>
    );
  } else if (step === "ready") {
    screen = (
      <>
        <p className="step-title">Ready to drive</p>
        <p className="hint">Go online to receive ride requests. While you wait, tap the map to drive somewhere.</p>
        <button
          id="online"
          onClick={() => {
            setNote("");
            setOnline(true);
            setStep("idle");
          }}
        >
          Go online
        </button>
      </>
    );
  } else if (step === "idle") {
    screen = (
      <>
        <p className="status">Online</p>
        <p className="step-title">Waiting for a ride request</p>
        <p className="hint">Tap the map to reposition. Your car drives there along the roads.</p>
        <SpeedPicker speed={speed} onChange={changeSpeed} />
        <div className="facts">
          <div>
            Rides today<b>{stats.rides}</b>
          </div>
          <div>
            Earned<b>{fmt.money(stats.earned)}</b>
          </div>
        </div>
        <button
          className="secondary"
          id="offline"
          onClick={() => {
            setOnline(false);
            setStep("ready");
          }}
        >
          Go offline
        </button>
      </>
    );
  } else if (step === "offer" && offer) {
    screen = (
      <>
        <div className="offer">
          <p className="status" style={{ color: "var(--ink)" }}>
            New ride request
          </p>
          <div className="big">{fmt.money(offer.fare_cents)}</div>
          <div className="facts">
            <div>
              To pickup<b>{offer.pickup_eta_s != null ? `${fmt.min(offer.pickup_eta_s)} min` : fmt.km(offer.distance_to_pickup_m)}</b>
            </div>
            <div>
              Pickup is<b>{fmt.km(offer.distance_to_pickup_m)}</b>
            </div>
          </div>
          <div className="timer" role="progressbar" aria-label="Time left to answer" aria-valuemin={0} aria-valuemax={OFFER_SECONDS} aria-valuenow={offerLeft}>
            <i style={{ width: `${(offerLeft / OFFER_SECONDS) * 100}%` }} />
          </div>
        </div>
        <div className="row">
          <button className="secondary" id="decline" onClick={() => answer("decline")}>
            Decline
          </button>
          <button id="accept" onClick={() => answer("accept")}>
            Accept
          </button>
        </div>
      </>
    );
  } else if (step === "topickup") {
    screen = (
      <>
        <p className="status">Ride #{trip?.id}</p>
        <p className="step-title">Drive to the pickup</p>
        {eta}
        <SpeedPicker speed={speed} onChange={changeSpeed} />
        <button id="arrived" disabled={!progress.done} onClick={() => trip && send({ type: "arrived", trip_id: trip.id })}>
          I've arrived
        </button>
      </>
    );
  } else if (step === "waiting") {
    screen = (
      <>
        <p className="status">Ride #{trip?.id}</p>
        <p className="step-title">At the pickup</p>
        <p className="hint">Start the trip when your rider is in the car.</p>
        <button id="start" onClick={() => trip && send({ type: "start", trip_id: trip.id })}>
          Start trip
        </button>
      </>
    );
  } else if (step === "ontrip") {
    screen = (
      <>
        <p className="status">Ride #{trip?.id}</p>
        <p className="step-title">Drive to the destination</p>
        {eta}
        <SpeedPicker speed={speed} onChange={changeSpeed} />
        <button id="end" disabled={!progress.done} onClick={() => trip && send({ type: "end", trip_id: trip.id })}>
          End trip
        </button>
      </>
    );
  }

  return (
    <>
      <div className="map" ref={el} aria-label="Map" />
      <Marker map={map} at={trip?.pickup ?? null} kind="pickup" />
      <Marker map={map} at={trip?.dropoff ?? null} kind="dest" />
      <Marker map={map} at={me} kind="me" glide />
      <RoutePath map={map} route={line} />
      <Panel
        title="Ride-Booking Platform · Driver"
        who={<Who session={session} label="Driver" blurb="Drive on a real street map" extra={online ? "online" : "offline"} onSignOut={signOut} />}
      >
        {screen}
        {note && <p className="msg">{note}</p>}
      </Panel>
    </>
  );
}
