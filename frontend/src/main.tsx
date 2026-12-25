import { StrictMode, useEffect, useState } from "react";
import { createRoot } from "react-dom/client";
import "./styles.css";
import Rider from "./pages/Rider";
import Driver from "./pages/Driver";

// Hash routes (#/rider, #/driver), so the C++ server only has to serve one static
// index.html and no URL needs a server-side fallback.
function useHashRoute() {
  const [route, setRoute] = useState(location.hash.slice(1) || "/");
  useEffect(() => {
    const on = () => setRoute(location.hash.slice(1) || "/");
    window.addEventListener("hashchange", on);
    return () => window.removeEventListener("hashchange", on);
  }, []);
  return route;
}

function Home() {
  return (
    <main className="home">
      <h1>Ride-Booking Platform</h1>
      <p className="lede">
        A real-time ride-booking backend in C++. Open the rider and the driver app in two windows side by side, and book a ride from one to the
        other.
      </p>
      <a className="app" href="#/rider">
        <b>Rider app</b>
        <span>Pick a pickup and destination on the map, see the price, request a ride, and watch your car come to you along the roads.</span>
      </a>
      <a className="app" href="#/driver">
        <b>Driver app</b>
        <span>Put your car on the map, go online, accept a request, and drive the route to the pickup and the destination.</span>
      </a>
      <a className="app" href="/map.html">
        <b>Live operations map</b>
        <span>Every driver, waiting rider and surge zone in the city, updated every second.</span>
      </a>
    </main>
  );
}

function App() {
  const route = useHashRoute();
  useEffect(() => {
    document.title = route === "/rider" ? "Ride-Booking Platform · Ride" : route === "/driver" ? "Ride-Booking Platform · Drive" : "Ride-Booking Platform";
    document.body.classList.toggle("with-map", route === "/rider" || route === "/driver");
  }, [route]);
  if (route === "/rider") return <Rider />;
  if (route === "/driver") return <Driver />;
  return <Home />;
}

createRoot(document.getElementById("root")!).render(
  <StrictMode>
    <App />
  </StrictMode>,
);
