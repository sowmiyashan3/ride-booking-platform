# Distributed Real-Time Ride-Booking Platform

A ride-booking backend like the one behind Uber, written in C++20. Drivers send their GPS location every second, riders get a price and book a ride, and the server finds the nearest free driver and takes the trip from request to drop-off. I also built rider and driver apps in plain JavaScript, React and C# to use it on a real map.

![Architecture](docs/architecture.png)

## What it does

1. Drivers stay connected over a WebSocket and send a 32-byte GPS ping every second.
2. A rider asks for a price (`POST /v1/quotes`) and books the ride (`POST /v1/trips`).
3. The server finds the nearest free drivers, reserves one and sends them an offer.
4. The driver accepts, and the trip goes **requested → matched → driver arrived → in progress → completed**, with live updates to the rider at every step.

It has to stay fast with thousands of drivers at once, never give one driver two trips, and come back after a crash without losing a trip.

## What I built

**Server (C++20, Drogon)**
- **Live location in memory:** pings go through lock-free queues to 4 shard threads, which keep an H3 hexagon index of where every driver is. The database is never on this path.
- **Matching:** event-driven on 4 worker threads. A new trip looks for nearby drivers, and a driver who becomes free takes the oldest trip waiting nearby. Optional extras: batch matching with the Hungarian algorithm, and ranking drivers by real driving time on an OpenStreetMap road graph (Dijkstra).
- **No double booking**, in three layers: a CAS to reserve a driver in memory, optimistic SQL (`UPDATE … WHERE state = from`), and a partial unique index in Postgres.
- **Crash recovery:** on restart, driver states come back from Postgres and positions from Redis.
- **Surge pricing** per zone, smoothed so prices don't jump around, read without locks.
- **GPS history** written to disk with io_uring, compressed (delta + varint + LZ4) with a checksum on every block.
- **Auth:** 15-minute JWTs, single-use refresh tokens, logout and revocation that reach every server in about a second. TLS through nginx.
- **Several servers:** each one owns part of the city, and they talk through Redis.

**Apps**
- Rider and driver apps on a real street map, in plain JavaScript (`web/`), React + TypeScript (`frontend/`) and C# Blazor WebAssembly (`clients/blazor/`).
- A load simulator with thousands of fake drivers and riders, plus a live operations map.

**Tech stack:** C++20, Drogon, PostgreSQL + PostGIS, Redis, H3, io_uring, LZ4, OpenSSL, React, TypeScript, C# / .NET 8, Leaflet, Prometheus, Grafana, GoogleTest.

## Architecture

The diagram above shows the main parts:
- **Network:** driver WebSocket, rider WebSocket and the HTTP API, with the JWT checked on every call.
- **Live location:** shard threads and the H3 geo index, all in memory.
- **Matching:** the dispatcher, plus optional road ETA and batch matching.
- **Background threads:** surge pricing, flushing positions to Redis, and archiving GPS history.
- **Storage:** Postgres is the source of truth (trips, audit log, quotes, tokens). Redis holds positions and pub/sub between servers.

## Results

Measured with the load simulator on my laptop (12 threads) and on a 2-core cloud VM.

| What | Result |
|---|---|
| GPS pings | 100,000 per second with 0 dropped |
| Ping handling latency | p50 23 µs (was 135 µs before replacing polling with futex sleep) |
| Trip created → first offer | p50 1.2 ms, p99 4.0 ms |
| Booking (`POST /v1/trips`) | p50 1.5 ms, p99 4.9 ms |
| Double bookings | 0, including 234 real races for the same driver |
| Crash recovery (`kill -9` mid-load) | back up in about 230 ms, every trip finished |
| Event-driven vs polling matcher | 10.8× fewer searches under overload |
| Batch vs greedy (few drivers) | 34% shorter pickups, 28% more trips completed |
| Road time vs straight line | 31% shorter pickup drives |
| GPS archive | about 3.6× smaller |
| 2-hour soak test at 30k pings/s | memory stayed flat |

## How to run (Ubuntu 24.04)

```bash
cd ride-booking-platform
./scripts/install_deps.sh            # compilers, Drogon, H3, Postgres + PostGIS, Redis
./scripts/setup_db.sh                # creates the database and runs the migrations
cmake --preset release && cmake --build --preset release -j
ctest --preset release               # 74 tests
./build/uberlite_server config/config.json
```

Then open **http://localhost:8080**. Pick **Rider** in one window and **Driver** in another: place the car and go online as the driver, then book a ride as the rider. The React apps are at `/app`, and the C# apps at `/blazor/index.html` after running `clients/blazor/publish.sh`.

For routes that follow real streets, build a road graph once:
```bash
wget https://download.bbbike.org/osm/bbbike/Dallas/Dallas.osm.pbf
./build/build_road_graph Dallas.osm.pbf data/roads.bin
```
Then set `"road_graph": "data/roads.bin"` in `config/config.json`.

Add simulated traffic:
```bash
./build/uberlite_sim --drivers 2000 --riders 1000 --trip-rate 20 --duration 60
```

## Testing

| Command | What it checks |
|---|---|
| `ctest --preset release` | 74 unit tests, also run under ThreadSanitizer and AddressSanitizer |
| `./scripts/chaos_test.sh` | kills the server mid-load, restarts it, and runs 7 database checks |
| `./scripts/soak_test.sh` | hours of steady load, watching memory and latency |
| `./scripts/run_benchmark.sh` | full benchmark, results in `results/` |
| `./scripts/flamegraph.sh` | CPU flame graph under load |
| `./scripts/cluster_test.sh` | several servers, then kills one |
| `node tests/browser/e2e.mjs` | a full ride in real Chrome |
| `cd frontend && npm test` | React app tests |
| `cd clients/blazor && dotnet test tests/UberLite.Core.Tests` | C# tests |

## Project layout

```
src/core/        core library: lock-free queue, geo index, matching, pricing, auth, storage
src/server/      Drogon server: REST, WebSockets, dispatcher, Postgres, recovery
sim/             load simulator
web/             JavaScript rider and driver apps, live map
frontend/        React + TypeScript apps
clients/blazor/  C# apps
tools/           road graph builder, trace reader, benchmarks
tests/           unit tests and the browser test
migrations/      database schema and seed data
scripts/         setup, benchmarks, crash test, TLS, cluster
deploy/          Prometheus and Grafana
docs/            architecture diagram and screenshots
```

## What I'd do next

- Automatic failover when a server dies (right now its area can't book until it restarts).
- Live traffic in the road times.
- Clean up trips whose driver never comes back after a crash.
- Batch several GPS pings per WebSocket frame, since the network path is now the biggest CPU cost.

## Data credits

Map data © OpenStreetMap contributors (ODbL), map tiles by CARTO. `tests/data/roads-helsinki.bin` is built from the Helsinki sample in the pyrosm package.
