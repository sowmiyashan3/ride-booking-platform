# Distributed Real-Time Ride-Booking Platform

A real-time ride-booking backend in C++20, with rider and driver apps.

The server behind a ride-hailing app. Drivers stream their GPS location over
WebSockets, riders ask for a price and book a ride, and the server finds the
nearest free driver, offers them the trip, and drives the trip through its life:
**requested → matched → driver arrived → in progress → completed**.

It is built to stay **fast** and **correct** with thousands of people using it at
once, and to come back after a crash without losing or double-booking a single trip.

- **Stack:** C++20 (coroutines), Drogon (HTTP and WebSockets), PostgreSQL + PostGIS, Redis, Uber's H3 hexagon grid, Linux io_uring, LZ4
- **Size:** about 10,000 lines of C++ (server, core library, load simulator, tools) with 74 unit tests
- **Read [DESIGN.md](DESIGN.md)** for every design choice explained, file by file, with likely interview questions
- **Verified:** unit tests pass under ThreadSanitizer and AddressSanitizer; a `kill -9` crash test checks 7 database invariants
- **Runs on several servers** (each owns part of the city), behind **TLS**, with **revocable tokens**, and matches by **road travel time** on real OpenStreetMap data
- **Rider and driver apps** on a real street map, three times over: plain JavaScript, React + TypeScript, and C# (Blazor WebAssembly). Book a ride in one window, drive it in the other; cars and routes follow the actual roads

![Distributed Real-Time Ride-Booking Platform: architecture](docs/architecture.png)

---

## 1. How one ride works

```
  Driver app                      SERVER                                    Rider app
 ───────────                ─────────────────────                         ───────────
 GPS ping every 1s ──WS──►  geo index (hex grid, in memory)
                                                                ◄── POST /v1/quotes  "how much?"
                            fare = distance + time, × surge      ──► $18.40, quote valid 2 min
                                                                ◄── POST /v1/trips   "book it"
                            find nearest IDLE drivers (H3 rings)
                            CAS driver IDLE→RESERVED (one winner)
 ◄──WS── "offer"            start 15 s offer timer
 "accept" ──WS──►           DB: REQUESTED→MATCHED (optimistic)   ──WS──► "MATCHED, car is 3 min away"
 GPS pings ──WS──►          forward live position               ──WS──► "driver_loc" (moving car)
 "arrived","start","end" ►  DB: each step is a checked transition ──WS──► trip updates
```

The same flow in the code:

| Step | What happens | File |
|---|---|---|
| Ping arrives | 32-byte binary frame parsed with one `memcpy`, pushed onto a lock-free queue | `src/server/ws_driver.cpp` |
| Ping applied | That driver's shard thread drops stale or spoofed pings and moves the driver between hexagons | `src/core/geo/geo_index.cpp` |
| Quote | Pickup checked against the service-area polygon (PostGIS), surge read lock-free, fare computed in integer cents | `src/server/http_api.cpp`, `src/core/pricing/` |
| Booking | Inserted with an `Idempotency-Key`: a retried request returns the same trip | `src/server/trip_repo.cpp` |
| Matching | Event-driven, on 4 matcher threads: a new trip searches nearby drivers; a freed driver takes the oldest waiting trip nearby. Optional **batch mode**: every 2 s, one optimal (Hungarian) assignment. CAS reservation, offer timeout, expiry | `src/server/dispatcher.cpp`, `src/core/matching/waiting_index.h` |
| Lifecycle | Compile-time transition table; the database enforces the same rules | `src/core/trips/state_machine.h` |
| Durability | Every state change is an audit event; GPS traces go to compressed segment files via io_uring | `trip_repo.cpp`, `src/core/storage/` |
| Crash recovery | On restart, rebuild driver states from Postgres and positions from Redis | `src/server/recovery.cpp` |

---

## 2. Architecture

The diagram at the top shows the main parts ([SVG version](docs/architecture.svg)), left to right. In a little more detail:

- **Apps** talk to one C++ process: drivers over a WebSocket (32-byte binary GPS pings), riders over REST plus a WebSocket for live updates. An optional **nginx** in front adds TLS.
- **Network** (Drogon, 4 IO threads) checks the JWT on every call and hands work off without blocking.
- **Live location** never touches the database: pings go through lock-free queues to 4 shard threads (one writer per driver), which keep an in-memory H3 hexagon index and the driver registry.
- **Matching** pairs trips with drivers: event-driven on 4 worker threads, reserving a driver with one CAS. Optional: **road-graph** drive times (Dijkstra on OpenStreetMap) and **batch** assignment (Hungarian, every 2 s).
- **Background threads** each do one job: surge prices every 5 s, positions to Redis every 1 s, revocations from Redis every 1 s, GPS history to disk with io_uring, and crash recovery at start-up.
- **Storage:** PostgreSQL + PostGIS is the source of truth (trips, audit log, quotes, refresh tokens). Redis holds the last driver positions, the revocation list and the pub/sub channels between nodes. GPS history goes to compressed, checksummed files.
- **Several nodes (optional):** each server owns part of the city (rendezvous hashing on H3 cells), redirects riders with 307 and hands drivers over.
- **No double booking**, in three layers: CAS in memory, optimistic SQL (`UPDATE … WHERE state = from`), and a partial unique index in Postgres.

**Main design rule:** PostGIS is *not* on the hot path. Thousands of location
pings per second update an in-memory index. PostGIS handles the colder questions:
"is this pickup inside our service area?" and "which trips started near here?".

### Folder map

```
src/core/        no web framework here: pure C++, unit-tested
  concurrency/   lock-free queue, epoch-based reclamation, arena, sharded LRU
  geo/           H3 helpers, driver registry (atomics + seqlock), sharded geo index, road graph (CSR + Dijkstra)
  pricing/       fare (integer cents), surge engine (EWMA + hysteresis, versioned snapshots)
  trips/         trip state machine (constexpr table + static_asserts)
  matching/      waiting-trip index (oldest-first per H3 zone, claim = erase),
                 batch assignment solver (Hungarian + union-find components)
  auth/          JWT HS256 sign / verify (OpenSSL HMAC, constant-time compare), revocation list
  cluster/       which node owns which part of the city (rendezvous hashing on H3 cells)
  storage/       CRC32C, varint, trace block format, io_uring archiver
  observability/ lock-free histograms, Prometheus/JSON metrics
src/server/      Drogon app: REST, WebSockets, dispatcher, Postgres repo, recovery
sim/             load simulator (thousands of fake drivers and riders)
web/             rider app, driver app, live operations map (Leaflet + OpenStreetMap tiles); web/react/ = React build
frontend/        the rider and driver apps in React + TypeScript (Vite), built into web/react/
clients/blazor/  the rider and driver apps in C# (Blazor WebAssembly), published into web/blazor/
tools/           trace_reader, bench_core, build_road_graph (OpenStreetMap -> data/roads.bin)
tests/           74 GoogleTest tests (incl. race tests for TSan; tests/data holds a small real road network)
migrations/      SQL schema + seed data (100k riders/drivers, Dallas service area)
scripts/         install, DB setup, benchmark, crash test, invariant checks
deploy/          Prometheus + Grafana dashboard
docs/            architecture diagram (+ the script that draws it), screenshots, flame graphs
```

---

## 3. The systems pillars: what is implemented, and where

| # | Pillar | In this project | Where |
|---|---|---|---|
| 1 | **Memory management** | Per-thread **arena allocator** (pmr) for matching scratch space: zero mallocs in steady state. **Sharded LRU** cache for idempotent replays. **Zero-copy** binary ping parsing. Preallocated driver table (no reallocation, stable references). | `concurrency/arena.h`, `sharded_lru.h`, `ws_driver.cpp`, `driver_registry.h` |
| 2 | **Multithreading** | Drogon IO threads, 4 geo shard threads, 4 matcher worker threads, a surge thread, a Redis flush thread, and a trace archiver thread, each with one job. | `geo_index.cpp`, `dispatcher.cpp`, `background.cpp`, `trace_archiver.cpp` |
| 3 | **Concurrency control** | **Lock-free bounded MPMC queue** (Vyukov). **CAS driver reservation** (exactly one winner, tested with 8 racing threads). **Seqlock** positions. **Epoch-Based Reclamation** for the surge table. **Striped locks** for connections and pending offers. **Optimistic concurrency** in SQL. | `mpmc_queue.h`, `driver_registry.h`, `ebr.cpp`, `dispatcher.cpp` |
| 4 | **Async I/O** | **io_uring** writes with **O_DIRECT** (4 KiB-aligned buffers, up to 8 blocks in flight), io_uring `FSYNC` with `IO_DRAIN`. Falls back to `pwrite` when io_uring is blocked (e.g. Docker seccomp). All Postgres/Redis calls are non-blocking coroutines. | `trace_archiver.cpp`, `trip_repo.cpp` |
| 5 | **Durability & recovery** | Each transition + audit row in **one SQL statement**. **Idempotency keys**. **Group commit**: one fsync per second covers many blocks, and Redis positions are batched. **CRC32C** (SSE4.2) on every block. **Crash recovery** from Postgres + Redis, tested with `kill -9`. | `trip_repo.cpp`, `recovery.cpp`, `crc32c.cpp`, `scripts/chaos_test.sh` |
| 6 | **Algorithms & compression** | H3 hex **k-ring search** (+1 ring for accuracy), haversine, **event-driven two-sided matching** with a **lost-wake-up guard** (fence + re-check) and an exponential-backoff safety net, **batch matching**: optimal assignment by the **Hungarian algorithm** on **union-find** components (minimises total pickup distance; `matching_mode: "batch"`), **road travel time**: one bounded **Dijkstra** per trip over the reversed road graph (CSR) ranks drivers by driving time, not straight-line distance; **EWMA** surge with **hysteresis**. Compression: **delta + zigzag + varint** per driver, then **LZ4**, with **keyframes** every 16 blocks so corruption stays contained. | `geo_index.cpp`, `matching/assignment.cpp`, `geo/road_graph.cpp`, `surge.cpp`, `trace_format.cpp` |
| 7 | **MVCC & snapshots** | **Versioned, immutable surge snapshots**: each quote records the version it was priced with. **Sequence-numbered pings** (late pings can't move a driver backwards). Trip `version` column = optimistic lock + audit sequence. | `surge.h`, `geo_index.cpp`, `001_schema.sql` |
| 8 | **Observability & testing** | **HDR-style lock-free histograms** (p50/p90/p99/p999), Prometheus `/metrics`, Grafana dashboard, load simulator, **kill -9 crash test**, SQL invariant checks, **TSan/ASan/UBSan**, property test of the state machine, `perf`-friendly builds. | `histogram.h`, `metrics.cpp`, `sim/`, `tests/`, `scripts/` |
| 9 | **Networking & protocol** | Binary location protocol, WebSocket offer/ack protocol, per-session sequence reset, "replaced" handling on reconnect, refusing connections while recovering. | `ws_driver.cpp`, `ws_rider.cpp` |
| 10 | **Resilience** | Bounded queues + **load shedding** (drop pings instead of using unbounded memory), retry/expire policies, safe shutdown order. A DB error never crashes the server (`spawn()` wrapper). | `geo_index.cpp`, `dispatcher.h`, `main.cpp` |
| 11 | **Security & trust** | **GPS spoof detection** (rejects pings faster than 70 m/s), actor checks on every transition (a rider can't mark "driver arrived"), quote bound to rider, input validation. **JWT (HS256) authentication** on every REST call and WebSocket handshake: identity comes from the signed token, never from the request body; roles rider / driver / admin; constant-time signature check, `alg:none` rejected, expiry with leeway; another rider's trip answers 404 (doesn't reveal it exists). **15-minute access tokens + rotating refresh tokens** (stored hashed; reuse of a used one revokes the session), **logout and admin revocation** enforced on every server within ~1.5 s and closing live WebSockets. **TLS 1.2/1.3** (HTTPS + wss) through nginx. | `auth/jwt.cpp`, `auth/revocation.cpp`, `server/auth_api.cpp`, `scripts/tls_proxy.sh` |
| 12 | **Scale-out** | **Several nodes**, each owning part of the city: **rendezvous hashing** on H3 cells, 307 redirects for rider requests, **driver handoff** between nodes, rider pushes relayed through **Redis pub/sub**, per-node recovery. Tested by killing one node mid-run. | `cluster/shard_map.h`, `server/cluster.cpp`, `scripts/cluster.sh` |

**Defense in depth against double booking**, the most important correctness property:
1. In memory: driver state changes only by **CAS**, so exactly one matcher wins.
2. The `Driver::trip_id` ownership token: only the owner of a reservation can release it.
3. In the database: a **partial unique index** `one_active_trip_per_driver`. Even a bug could not commit two active trips for one driver.
4. In tests: the simulator flags any offer sent to a busy driver, and the server counts `double_assign_violations`. Both must stay 0.

---

## 4. Run it on Ubuntu 24.04

### 4.1 Install (once)

```bash
cd ride-booking-platform
./scripts/install_deps.sh      # (Ubuntu 24.04+) compilers, Drogon, H3, liburing, LZ4, GTest, Postgres+PostGIS, Redis
./scripts/setup_db.sh          # creates DB "uberlite" (user/pass: uberlite), applies migrations
```

> Prefer containers for the databases? `docker compose up -d` starts Postgres+PostGIS
> and Redis with the schema already applied. Skip `setup_db.sh` except for `--reset`.

### 4.2 Build and test

```bash
cmake --preset release && cmake --build --preset release -j
ctest --preset release                 # 74 tests
```

Sanitizer builds (run these before you claim "thread-safe" in an interview):

```bash
cmake --preset tsan && cmake --build --preset tsan -j && ./build-tsan/ul_tests
cmake --preset asan && cmake --build --preset asan -j && ASAN_OPTIONS=detect_leaks=0 ./build-asan/ul_tests
```

### 4.2b Try it in the browser (rider + driver apps)

You need a road graph for routes along real streets (once, ~2 minutes):

```bash
wget https://download.bbbike.org/osm/bbbike/Dallas/Dallas.osm.pbf
./build/build_road_graph Dallas.osm.pbf data/roads.bin
```
Set `"road_graph": "data/roads.bin"` in `config/config.json`, then:

```bash
./build/uberlite_server config/config.json
```

Open **http://localhost:8080** and pick:
- **Rider app** (`/rider`): sign in with any rider ID, tap your pickup, tap your destination,
  see the price and the route, **Request ride**, then watch the car come to you along the roads.
- **Driver app** (`/driver`, in a second window): sign in with any driver ID, tap the map to place
  your car, **Go online**. When the rider requests, you get the offer (15 s to answer). Accept and
  the car drives the road route; press **I've arrived**, **Start trip**, **End trip** as it goes.
  Use 4× or 10× speed so you don't wait in real time.
- **Live operations map** (`/map`): every driver and waiting rider, plus surge zones.

Add traffic with the simulator: `./build/uberlite_sim --drivers 300 --riders 300 --trip-rate 1 --duration 600 --roads data/roads.bin`
(with `--roads`, simulated cars drive along the streets too).

| Rider app (on the ride) | Driver app (an offer) |
|---|---|
| ![Rider app](docs/rider-app.png) | ![Driver app](docs/driver-app.png) |

*These screenshots were taken on a machine without internet, so the grey lines underneath are the
road graph itself, drawn by the test. On your machine the real map tiles (OpenStreetMap, CARTO) show.*

Without a road graph everything still works, but routes are dashed straight lines and the apps
say so. Automated version of the whole ride: `tests/browser/e2e.mjs` (a real Chrome drives both apps).

**React version.** The same rider and driver apps, rebuilt in **React 18 + TypeScript** (Vite),
live in `frontend/`. A ready build is already in `web/react/`, so with the server running just open
**http://localhost:8080/app** (or `/react/#/rider` and `/react/#/driver`). To work on it:

```bash
cd frontend && npm install
npm run dev        # http://localhost:5173 with hot reload; API and WebSockets go to the server on :8080
npm test           # unit tests (routes, driving along a route, the binary GPS frame)
npm run build      # type-check, then rebuild web/react/ for the C++ server to serve
```
`APP=react node tests/browser/e2e.mjs` runs the full browser ride against the React apps.

**C# version.** The same two apps once more, in **C# 12 / .NET 8** with **Blazor WebAssembly**: the C#
is compiled to WebAssembly and runs in the browser. They live in `clients/blazor/` and use the same
protocol as the phones (REST, `/ws/rider`, `/ws/driver` with 32-byte binary pings).

```bash
sudo apt install dotnet-sdk-8.0               # once
cd clients/blazor
./publish.sh                                   # builds and copies the app into web/blazor/
dotnet test tests/UberLite.Core.Tests          # unit tests: GPS frame, geometry, route following, JSON
```
With the server running, open **http://localhost:8080/blazor/index.html** (rider and driver in two windows).
The configs in `config/` already list the `.wasm` and `.json` file types the server needs for this.

| `clients/blazor/` | What it holds |
|---|---|
| `src/UberLite.Core/` | Pure C#: the 32-byte GPS frame (`BinaryPrimitives`, little-endian), haversine, driving along a route, tolerant JSON readers, trip states, money in integer cents |
| `src/UberLite.Blazor/Services/` | Sign-in with one shared token refresh, typed REST calls, a WebSocket that reconnects with a fresh token, the Leaflet map through JS interop |
| `src/UberLite.Blazor/Pages/` | `Rider.razor` and `Driver.razor` (hash routes `#/rider`, `#/driver`) |
| `tests/UberLite.Core.Tests/` | xUnit tests |

For hot reload, `dotnet watch --project src/UberLite.Blazor` serves the app on its own port; set
`"ApiBase": "http://localhost:8080/"` in `src/UberLite.Blazor/wwwroot/appsettings.json` and allow that
origin with a CORS header on the server.

### 4.3 Start the server and try it by hand

```bash
./build/uberlite_server config/config.json
curl localhost:8080/health
# {"ready":true,"status":"ok","trace_backend":"io_uring+O_DIRECT"}
```

In a second terminal. Every call needs a token. In development the server hands
them out at `POST /v1/auth/dev-token` (a stand-in for a real login service; turn it
off with `"dev_tokens_enabled": false`):

```bash
# 0. get a token for rider 42 (and an admin one for the admin-only endpoints)
TOKEN=$(curl -s -XPOST localhost:8080/v1/auth/dev-token -H 'content-type: application/json' -d '{"role":"rider","id":42}' | python3 -c 'import sys,json;print(json.load(sys.stdin)["token"])')
ADMIN=$(curl -s -XPOST localhost:8080/v1/auth/dev-token -H 'content-type: application/json' -d '{"role":"admin","id":0}' | python3 -c 'import sys,json;print(json.load(sys.stdin)["token"])')

# 1. price a ride (downtown Dallas -> Love Field)
curl -s -XPOST localhost:8080/v1/quotes -H "Authorization: Bearer $TOKEN" -H 'content-type: application/json' \
  -d '{"pickup":{"lat":32.7767,"lng":-96.7970},"dropoff":{"lat":32.8471,"lng":-96.8518}}'

# 2. book it (paste the quote_id). Run it twice: same trip comes back (idempotency). Note its "id".
curl -s -i -XPOST localhost:8080/v1/trips -H "Authorization: Bearer $TOKEN" -H 'content-type: application/json' \
  -H 'Idempotency-Key: my-first-ride' -d '{"quote_id":"<QUOTE_ID>"}'

# 3. look at it, and at the audit log
curl -s localhost:8080/v1/trips/<TRIP_ID> -H "Authorization: Bearer $TOKEN"
# without a token -> 401; with another rider's token -> 404
PGPASSWORD=uberlite psql -h 127.0.0.1 -U uberlite -d uberlite -c "select * from trip_events where trip_id=<TRIP_ID>"
```

With no drivers connected, the trip stays `REQUESTED` and expires after 60 s. Next, add drivers.

The simulator signs its own tokens with the same secret as `config.json`. If you
change the secret (or set `UL_JWT_SECRET`), pass `--jwt-secret <same value>` to it.
The server prints a warning at start-up while the default development secret is in use.

### 4.4 Load test: the simulator

```bash
./build/uberlite_sim --drivers 2000 --riders 1000 --trip-rate 20 --duration 60
```

It connects every driver and rider, sends one GPS ping per driver per second,
books trips at random (Poisson) times, accepts most offers, drives each trip to
completion, retries 5% of bookings (idempotency check) and cancels 3%. At the end
it prints client-side and server-side results and writes `sim_report.json`.

Contention test (few drivers, bursts of riders booking at one spot at once):

```bash
./build/uberlite_sim --drivers 300 --riders 1500 --trip-rate 5 --burst 60 --burst-every 5 --duration 60
```

Useful options: `--burst --burst-every --burst-radius-m --drivers --riders --trip-rate --duration --threads --accept-prob
--cancel-prob --retry-prob --pickup-s --pickup-speed --ride-s --radius-km --ping-hz --jwt-secret --auth`.

### 4.5 Full benchmark (saves everything)

```bash
./scripts/run_benchmark.sh                          # 5000 drivers, 40 trips/s, 60 s
DRIVERS=10000 RIDERS=5000 RATE=80 ./scripts/run_benchmark.sh
PERF=1 ./scripts/run_benchmark.sh                   # + CPU profile
```

Results go to `results/<timestamp>/`: microbenchmarks, simulator output, Prometheus
snapshot, server RSS/CPU, invariant checks and trace-archive verification.

**On your 8 GB machine:** start with 5,000 drivers. Each WebSocket is a file
descriptor; the script raises `ulimit -n`. If it can't, run `ulimit -n 65536` first,
or raise the limit in `/etc/security/limits.conf`.

### 4.6 Live map

```bash
./build/uberlite_server config/config.json        # terminal 1 (from the project folder)
./build/uberlite_sim --drivers 3000 --riders 1500 --trip-rate 25 --burst 40 --burst-every 3 --duration 600   # terminal 2
```

Open **http://localhost:8080/map.html**. Every dot is a driver streaming GPS: teal = free,
amber = driving to a pickup, blue = carrying a rider. Red rings are riders waiting for a
driver, and shaded hexagons are surge-pricing zones. The panel shows live throughput,
latency and the double-booking counter. Data comes from `GET /v1/map/snapshot` (built in
~1 ms for 2,500 drivers). That endpoint exposes every driver's position, so it's for demos
only: set `"map_demo_enabled": false` in production.

![Live map](docs/map-demo.png)
*(Screenshot taken without internet, so the street map tiles are missing; on your machine
they load from CARTO/OpenStreetMap.)*

### 4.7 Soak test (hours)

```bash
./scripts/soak_test.sh                      # 2 hours at 30,000 pings/s
MINUTES=30 ./scripts/soak_test.sh           # shorter
```

Samples memory, CPU and **per-minute** latency (histograms reset each minute) into
`results/soak-*/soak.csv`, and prints a verdict: is memory flat apart from the bounded
idempotency cache, and does latency drift? Note: 2 hours at 30k pings/s writes ~1.4 GB of
GPS archive to `data/traces`.

### 4.8 Flame graph

```bash
./scripts/flamegraph.sh                     # profile at 100,000 pings/s (needs sudo for perf)
DRIVERS=2000 PING_HZ=5 ./scripts/flamegraph.sh
```

Records 20 s of CPU samples with `perf`, then writes `flame.svg` (open in a browser; the
wider a bar, the more CPU), plus CPU split **by thread** (`ul-shard-*`, `ul-match-*`,
Drogon IO…) and **by component** (kernel, Drogon, our code, libc…). Server threads are
named, so the profile reads in terms of jobs.

### 4.9 Crash test

```bash
./scripts/chaos_test.sh                      # kill -9 at t=25 s with trips in flight
DRIVERS=5000 RATE=40 KILL_AT=30 ./scripts/chaos_test.sh
```

It starts the server and simulator, `kill -9`s the server mid-run, restarts it,
lets the simulator reconnect and finish, then runs `scripts/check_invariants.sql`.
Every check must print no rows. It also verifies the GPS archive's checksums.

### 4.10 Dashboard (optional)

```bash
docker compose --profile monitoring up -d    # Prometheus :9090, Grafana :3000 (admin/admin)
```

Open Grafana → Dashboards → Ride-Booking Platform while a simulation runs. It shows pings/s,
latency percentiles, trips/s, queue depths, contention and the double-assignment counter.

### 4.11a TLS (HTTPS + secure WebSockets)

Ubuntu's Drogon package has no TLS support built in, so TLS ends at nginx in front of
the server (the usual production setup):

```bash
./scripts/gen_dev_cert.sh                            # private CA + certificate for localhost
./build/uberlite_server config/config.proxied.json   # app listens on 127.0.0.1:8080 only
./scripts/tls_proxy.sh start                         # https://localhost:8443 and wss://localhost:8443
curl --cacert certs/ca.crt https://localhost:8443/health
BENCH=1 ./scripts/tls_proxy.sh start                 # + tunnels to measure TLS cost with the simulator (ports 9080 / 9443)
```

### 4.11b Road travel time (your Dallas map)

```bash
wget https://download.bbbike.org/osm/bbbike/Dallas/Dallas.osm.pbf     # on your laptop (~40 MB)
./build/build_road_graph Dallas.osm.pbf data/roads.bin               # prints node/edge counts and bounds
```
Then set `"road_graph": "data/roads.bin"` in `config/config.json` (`"pickup_cost": "eta"` is
the default). Compare straight-line vs road-time matching:
`ROADS=data/roads.bin CENTER=32.78,-96.80 RADIUS=8 ./scripts/compare_pickup_cost.sh`.
(Results below used a real Utrecht extract, because the build machine couldn't download Dallas.
For another city, add its service area: `./scripts/add_service_area.sh <name> <bounds>`.)

### 4.11c Several servers

```bash
./scripts/cluster.sh start 3        # nodes on :8080 :8081 :8082, each owns part of the city
./build/uberlite_sim --nodes 127.0.0.1:8080,127.0.0.1:8081,127.0.0.1:8082 --drivers 3000 --riders 1500 --trip-rate 25 --duration 60
./scripts/cluster.sh stop
./scripts/cluster_test.sh           # 1 node vs 2 nodes under the same load, then kill -9 one node mid-run
```

### 4.12 Flame graph by hand

```bash
PERF=1 ./scripts/run_benchmark.sh
git clone https://github.com/brendangregg/FlameGraph ~/FlameGraph
perf script -i results/<run>/perf.data | ~/FlameGraph/stackcollapse-perf.pl | ~/FlameGraph/flamegraph.pl > flame.svg
```

All builds keep frame pointers (`-fno-omit-frame-pointer`), so the stacks are readable.

---

## 5. Reading the metrics

`GET /v1/stats` (JSON) and `GET /metrics` (Prometheus). Latencies are in microseconds.

| Metric | Meaning | Healthy |
|---|---|---|
| `ping_ingest_us` | WebSocket frame received → applied to the geo index | p99 well under 1 ms |
| `nearby_query_us` | One nearest-driver search | tens of µs |
| `match_dispatch_us` | Trip created → first offer sent to a driver (pure server work) | ~1 ms |
| `time_to_match_us` | Trip created → driver accepted and DB says MATCHED. **Includes the simulated driver's 50–300 ms reaction time**, so most of it is the "human". | ≈ reaction time + a few ms |
| `db_transition_us` | One optimistic state change in Postgres (statement + audit row) | 1–5 ms |
| `trace_block_write_us` | One 64 KiB io_uring O_DIRECT write | depends on your SSD |
| `pings_backpressure` | Pings dropped because a shard queue was full | 0 (if not: the server is overloaded) |
| `pings_stale` / `pings_spoof_rejected` | Out-of-order / impossible-speed pings | 0 in the sim |
| `reservation_conflicts` | Two trips tried to grab the same driver; the loser moved on | > 0 under heavy load: expected and handled |
| `trip_side_matches` / `driver_side_matches` | Offers made by a new trip finding a driver / by a freed driver finding a waiting trip | under overload, mostly driver-side |
| `safety_net_matches` | Matches found only by the slow safety-net sweep | ~0 (proves event-driven matching misses almost nothing) |
| `trips_waiting` (gauge) | Trips parked waiting for a free driver | 0 unless supply < demand |
| `matched_pickup_m` | Driver → pickup distance of matched trips (meters; `mean` in `/v1/stats`) | compare greedy vs batch |
| `batch_size` / `batch_solve_us` | Batch mode: trips per round / time to build and solve it | solve well under the 2 s window |
| `auth_failures` | Requests or WebSockets rejected for a missing or invalid token | 0 in the sim |
| `double_assign_violations` | **Must be 0. Always.** | 0 |
| `trace_bytes_raw / trace_bytes_stored` | GPS archive compression ratio | 3–6× |

`POST /v1/stats/reset` zeroes the latency histograms, so the next read covers only the time
since the reset (used by the soak test).

---

## 6. Results measured during development

Measured in a **2-vCPU cloud VM** with the server, Postgres, Redis and the
simulator all sharing those 2 cores. Your 12-thread laptop should do better.
Re-run and use **your own** numbers.

**Microbenchmarks** (`bench_core`, 10,000 drivers):

| | |
|---|---|
| Lock-free queue, 4 producers → 1 consumer | 22.7 M items/s |
| Nearest-16-drivers query | p50 10 µs, p99 35 µs |
| Surge lookup (EBR-protected, lock-free) | 15 ns |

**Load test** (3,000 drivers, 1,500 riders, 30 trips/s, 60 s; ~5,000 pings/s):

| | p50 | p99 |
|---|---|---|
| Ping ingest (frame → index) | 135 µs | 511 µs |
| Nearest-driver query | 67 µs | 271 µs |
| Trip created → first offer | 1.2 ms | 4.0 ms |
| Postgres state transition | 1.1 ms | 3.8 ms |
| POST /v1/quotes (client view) | 1.4 ms | 5.6 ms |
| POST /v1/trips (client view) | 1.5 ms | 4.9 ms |

1,765 trips booked, 1,764 matched, 0 double offers, 102/102 idempotent retries
returned the same trip, 0 pings dropped, GPS archive compressed 3.6×.

**Matcher v1 (polling) vs v2 (event-driven)**, under 7× overload (200 drivers,
100 trips/s): geo searches dropped from **112,967 to 10,447 (10.8× fewer)** with the
same number of trips matched and 0 double bookings. Normal-load latency is unchanged.
Full table and caveats in [DESIGN.md §7.5](DESIGN.md).

**Crash test** (1,500 drivers, `kill -9` with ~175 trips in flight): back up and
ready in **228 ms** (recovery itself: 78 ms), all 1,500 drivers reconnected, every
trip finished (613 completed, 23 cancelled, 0 stuck), all 7 invariants passed, and
0 corrupt blocks in the GPS archive.

**Batch vs greedy matching** (same 2-vCPU VM, 200 drivers, 600
riders, 4 trips/s for 150 s, pickup drive at 25 m/s so a shorter pickup frees the
driver sooner; two runs of each):

| | greedy (default) | batch (2 s window) |
|---|---|---|
| Average pickup distance | 1,989 / 2,199 m | **1,314 / 1,439 m (−34%)** |
| Pickup distance p90 | 4,351 / 4,607 m | 2,815 / 3,455 m |
| Trips completed in the window | 310 / 279 | **398 / 374 (+28–34%)** |
| Trips expired (no driver in 60 s) | 48 / 51 | 39 / 52 |
| Trip → offer, median | 0.25 s | 2.1 s |
| Solver time per round, p99 | | 19–22 ms (up to 141 trips) |
| Double bookings | 0 | 0 |

With **plenty of drivers** (300 drivers, 5 trips/s) the gain almost disappears:
average pickup 707 → 687 m (−3%), for 1.2 s more waiting. So **greedy stays the
default** and batch is the mode to switch on when supply is scarce. A real
dispatcher would switch per zone, based on the ratio of waiting trips to free drivers.
Run it yourself: `scripts/compare_matching.sh`.

**TLS** (3,000 drivers, ~9,000 pings/s, 30 trips/s; both paths cross the same two proxies,
so the difference is TLS itself): booking p50 1.73 → 2.43 ms, p99 8.7 → 23.6 ms; proxy CPU
+12.5 s over 75 s for encrypting *both* ends (in production the phones do half). Server-side
ping latency is unchanged (TLS ends before the server). TLS 1.3 negotiated, 1.1 refused,
unverified clients rejected.

**Token revocation:** 21/21 end-to-end checks on two servers. A revocation on one server was
enforced on the other within 1.6 s, and a revoked driver's live WebSocket was closed at once.

**Road travel time vs straight line** (real OpenStreetMap data for Utrecht, a city of canals
and one-way streets: 14,569 intersections. 250 drivers, 3 trips/s, 150 s. A pickup takes the
real drive time on the road graph, compressed 4x. Two runs each):

| | straight line | road travel time |
|---|---|---|
| Greedy: real pickup drive, average | 134 / 143 s | **92 / 100 s (−31%)** |
| Greedy: pickup drive p90 | 287 / 319 s | 175 / 199 s |
| Straight-line distance of chosen drivers | 470 / 521 m | 560 / 583 m (farther, yet faster) |
| Batch: completed trips | 385 / 386 | **430 / 445 (+12–15%)** |
| One road search (16 candidates) | | p50 0.6 ms, p99 2.0–2.6 ms |

**Several servers** (2 nodes on the same 2-core machine, 1,500 drivers, 15 trips/s, 45 s):

| | 1 node | 2 nodes |
|---|---|---|
| Trips matched | 665 | 685 (496 on node 0, 189 on node 1) |
| Average pickup distance | 217 m | 218 m (no visible border penalty at this density) |
| Offer p99 | 6.9 ms | 11.8 ms (two servers sharing 2 cores) |
| Driver handoffs / pushes relayed between nodes | | 105 / 5,755 |
| Double bookings, invariants | 0, clean | 0, clean |

`kill -9` of node 1 for 15 s: node 0's area kept booking (184 trips during the outage);
node 1 came back, recovered its 47 active trips in 84 ms, every trip finished, 0 double
bookings, all invariants clean. Honest limit: this machine has 2 cores, so it can't show
throughput *scaling*; it shows the split works and fails safely.

**Routes stay on the roads** (Utrecht, 150 simulated cars for 25 s, positions compared with
the road geometry): median 1.4 m from a road, 99% within 3.2 m; a 4.8 km route from
`/v1/route` never strays more than 4.4 m. See `docs/roads-check.png`. A full ride through both
web apps in real Chrome (book, offer, accept, drive, arrive, start, end) passes with no page errors.

**Per-zone auto mode (experimental):** in the tests so far it rarely switched (one zone, once,
with no batch offers), because free drivers in neighbouring zones keep the pressure low. It is
off by default; greedy remains the default.

---

## 7. Design decisions (interview talking points)

- **Why is the geo index in memory, not in PostGIS?** At 10k pings/s an UPDATE+index write per ping would saturate Postgres. Positions are ephemeral (a new one arrives every second), so they live in RAM. Redis keeps a 1 s-stale copy for warm restarts, and Postgres stores only durable facts (trips).
- **Why shard by driver, not by hexagon?** All pings of one driver go to the same thread, in order. One writer per driver means positions need no locks (seqlock for readers) and sequence checks need no CAS. A matching query has to look in every shard (4 lookups per cell), which is cheap.
- **Why CAS on driver state and not a mutex?** The reservation is one atomic instruction. No lock is ever held across I/O (sending the offer, the DB call). Losing the CAS just means "try the next driver".
- **Why both an in-memory CAS and a unique index?** The CAS makes the common path fast, and the index makes the invariant impossible to break, even after a crash or a bug. Postgres is the source of truth.
- **Why optimistic concurrency (`UPDATE … WHERE state = $from`)?** Two events can race, for example the rider cancels while the driver accepts. Exactly one UPDATE matches; the other sees 0 rows and handles it (release the driver, retry, or report a conflict). There are no long-held row locks.
- **Why integer cents?** Floating-point money drifts (0.1 + 0.2 ≠ 0.3). Surge is an integer ×100 multiplier.
- **Why EBR for surge?** Every quote reads the surge table. With EBR, readers take no lock and never block the writer, and old snapshots are freed only when no reader can still see them.
- **Why io_uring + O_DIRECT for GPS traces?** One thread keeps several writes in flight without blocking, bypasses the page cache (predictable latency, no double buffering), and one io_uring fsync covers many blocks (group commit).
- **Why keyframes in the trace format?** Delta encoding makes each point depend on the previous one. Resetting every 16 blocks bounds the damage of one corrupt block (tested in `test_storage.cpp`).
- **Why refuse driver connections while recovering?** A driver connecting during recovery could be told "you're IDLE" moments before recovery restores them to ON_TRIP. The crash test found exactly this bug.

Bugs found by the tooling during development (good interview stories):
1. **AddressSanitizer**: on shutdown the Redis flush thread used Drogon's Redis client after Drogon destroyed it. Fixed by ordering shutdown: our threads first, then the framework.
2. **Crash test**: drivers reconnecting during the 78 ms recovery window got a wrong state, which left trips stuck. Fixed by refusing connections until ready.
3. **Code review of Drogon**: an exception escaping a fire-and-forget coroutine calls `std::terminate()`, so one DB hiccup would kill the server. Fixed with a `spawn()` wrapper.
4. Drogon 1.8's Postgres driver throws a generic `SqlError`, not the typed `UniqueViolation`, so errors are classified by SQLSTATE code (`23505`).
5. **Load test under overload**: matching re-searched every waiting trip every second on one thread (112,967 wasted searches in 80 s). Redesigned as event-driven matching on a worker pool.
6. **Simulator double-offer check**: after the redesign, a freed driver could get a new offer *before* the "trip_completed" message. Fixed by notifying the driver before making them matchable again.
7. **Crash test on a 12-thread laptop**: 1 trip in ~1,200 stayed IN_PROGRESS forever. After a restart the server didn't tell drivers which *step* their trip was at, so apps had to guess, and one guess went wrong. Fixed: the reconnect `welcome` now includes `trip_state`.
8. **Benchmark CPU**: the new matcher threads spun while idle (server CPU 61% → 87%). Fixed by sleeping on a futex (`std::atomic::wait`).
9. **Flame graph**: at 10,000 pings/s, 76% of CPU was in the kernel and the 4 GPS shard threads took 56% of samples, all from idle polling (`yield` + 200 µs sleeps). Fixed with spin-then-futex sleep: **idle CPU 16% → 1.5% of a core, load CPU −33%, ping p50 135 → 23 µs**. Before/after flame graphs are in `docs/`.

---

## 8. Limitations and next steps

- **Auth uses one shared HS256 secret**, and `/v1/auth/dev-token` stands in for a login service. Next: RS256/EdDSA with key rotation (`kid`) so other services verify with a public key; rate limiting per token.
- **TLS ends at nginx**, not inside the server (Ubuntu's Drogon has no TLS backend). Traffic between nginx and the app is plain, on loopback or a private network.
- **Cluster: no automatic failover and a static node list.** If a node dies, its area can't book until it restarts. Next: a lease per shard (etcd) so a standby takes over, and cross-node candidate sharing for trips near borders. Throughput scaling wasn't measurable on a 2-core machine.
- **Per-zone auto mode doesn't trigger well yet.** Its demand/free-driver signal stays low when neighbouring zones have drivers. Next: switch on the *predicted pickup time* instead.
- **Breaking point not measured yet.** Raise `--drivers` / `--ping-hz` until `pings_backpressure` or p99 jumps, and profile with `PERF=1`.
- **Live contention:** on a 2-core test machine, bursts produced only 11–30 CAS conflicts; the unit tests are the strongest proof of the reservation logic.
- **Road times are free-flow** (no traffic, no turn costs), and candidates are still the 16 nearest by straight line. Next: live traffic speeds, and contraction hierarchies for city-wide queries.
- **Stuck-trip reaper:** if a driver never reconnects after a crash (or their app abandons a trip), the trip waits forever. Next: a timer that flags or cancels trips with no driver activity for N minutes.
- **Network cost dominates:** after the shard fix, the profile shows most CPU in the kernel's network path (one syscall per WebSocket frame) and in Drogon. Next: batch several pings per frame on the client, or use `SO_BUSY_POLL` / io_uring networking.
- **Docker image:** `Dockerfile` / `--profile app` are written but were not built during development (no registry access there). Native Ubuntu is the tested path.
- **Ubuntu 22.04:** Drogon and H3 aren't packaged there. Use 24.04 or build those two from source.

---

## 9. API reference

Every request carries `Authorization: Bearer <JWT>` (WebSockets: `?token=<JWT>`). A
missing or bad token gives **401**; the wrong role gives **403**. A rider token acts
as that rider (`rider_id` in a body is optional, and must match if given); an admin
token must name `rider_id`. Public: `/health`, `/metrics`, `/v1/stats`, `/v1/surge`,
the map.

| Method | Path | Body / params | Returns |
|---|---|---|---|
| POST | `/v1/auth/dev-token` | `{role: rider\|driver\|admin, id}` | `{access_token, refresh_token, expires_in_s}` (development only) |
| POST | `/v1/auth/refresh` | `{refresh_token}` | new pair; 401 `refresh_token_reused` revokes the session |
| POST | `/v1/auth/logout` | Bearer; `{refresh_token?}` | revokes this token (and its session) |
| POST | `/v1/auth/revoke` | admin; `{jti, exp?}` or `{role, id}` | revokes one token, or every token of a user |
| GET | `/v1/cluster/owner` | `lat, lng` | which node owns that point |
| GET | `/v1/route` | `from=lat,lng&to=lat,lng` | fastest road route: `{seconds, meters, points:[[lat,lng],...]}` following every bend |
| GET | `/v1/app/config` | | map centre/bounds and features for the web apps (public) |
| POST | `/v1/quotes` | `{pickup:{lat,lng}, dropoff:{lat,lng}}` | 201 quote, 422 `outside_service_area` |
| POST | `/v1/trips` | header `Idempotency-Key`; `{quote_id}` | 201 new, 200 replay, 409 rider busy, 422 bad quote |
| GET | `/v1/trips/{id}` | | trip (its rider, its driver, or admin; else 404) |
| POST | `/v1/trips/{id}/cancel` | | 200, 404, 409 |
| GET | `/v1/nearby/trips` | `lat, lng, radius_m` | trips near a point (PostGIS); admin |
| GET | `/v1/drivers/{id}` | | live state, position, H3 cell; that driver or admin |
| GET | `/v1/surge` | | active surge zones + version |
| GET | `/v1/stats`, `/metrics`, `/health` | | metrics, readiness |
| POST | `/v1/stats/reset` | | zero latency histograms (benchmarks); admin |
| GET | `/v1/map/snapshot`, `/map.html` | | live map demo (disable in production) |
| GET | `/`, `/rider`, `/driver` | | web apps (static files in `web/`) |
| GET | `/app` | | the React apps (`web/react/`, routes `#/rider` and `#/driver`) |
| WS | `/ws/driver?token=<driver JWT>` | binary ping `u64 seq, f64 lat, f64 lng, i64 ts_ms`; JSON `accept`, `decline`, `arrived`, `start`, `end`, `cancel` | `welcome`, `offer`, `trip_assigned`, `ack`, `trip_completed`, … |
| WS | `/ws/rider?token=<rider JWT>` | | `trip_update`, `driver_loc` |

---

## 10. Data credits

`tests/data/roads-helsinki.bin` is a small road graph of central Helsinki (~1.6 × 1 km), built with
`tools/build_road_graph` from the `Helsinki.osm.pbf` sample that ships with the pyrosm Python package.
Map data © OpenStreetMap contributors, available under the Open Database License (ODbL):
https://www.openstreetmap.org/copyright. Map tiles in the apps are © OpenStreetMap contributors and CARTO.
