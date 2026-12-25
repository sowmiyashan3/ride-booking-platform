# Distributed Real-Time Ride-Booking Platform: design guide

This document explains **every design choice** in the project: what each part does,
why it is built that way, what the alternatives were, and what an interviewer is
likely to ask. Read it next to the code. Every section names the file.

**Suggested reading order** (about one file per day):

| Day | Files | Section |
|---|---|---|
| 1 | this page §1–§3 | the big picture |
| 2 | `src/core/trips/state_machine.h`, `src/core/pricing/fare.h` | §4, §9 |
| 3 | `src/core/geo/driver_registry.h` | §5.2, §5.3 |
| 4 | `src/core/concurrency/mpmc_queue.h` | §5.1 |
| 5 | `src/core/geo/geo_index.*` | §6 |
| 6 | `src/server/dispatcher.*`, `src/core/matching/waiting_index.h` | §7 (most important) |
| 7 | `src/server/trip_repo.cpp`, `migrations/001_schema.sql` | §8 |
| 8 | `src/core/concurrency/ebr.*`, `src/core/pricing/surge.*` | §5.4, §9 |
| 9 | `src/core/storage/*` | §10 |
| 10 | `src/server/recovery.cpp`, `main.cpp`, `app.cpp` | §11 |
| 11 | `src/core/observability/*`, `sim/`, `tests/`, `scripts/` | §12 |
| 11b | `src/core/matching/assignment.*`, `src/core/auth/jwt.*`, `src/server/auth.*` | §7.7, §12.5 |
| 11c | `src/core/geo/road_graph.*`, `src/core/auth/revocation.*`, `src/server/auth_api.cpp`, `src/server/cluster.*` | §7.8–7.9, §12.6–12.7, §15 |
| 12 | §13–§14 | weaknesses and interview questions |

---

## 1. The big picture

Think of a taxi stand with a dispatcher.

- **Drivers** keep a walkie-talkie open (a **WebSocket**) and say "I'm here" every
  second (a **GPS ping**).
- **Riders** ask "how much to the airport?" (a **quote**), then "book it" (a **trip**).
- The **dispatcher** looks at a map divided into hexagons, picks the nearest free
  driver, and radios them an **offer**. The driver says yes or no.
- Everything important is written into a **ledger** (**PostgreSQL**), so that if
  the dispatcher faints (a crash), the next one can carry on.

The server is one C++ program. Inside it:

```
            ┌───────────────────────── uberlite_server ─────────────────────────┐
 drivers ──►│ IO threads (Drogon, 4)      parse pings / JSON, run HTTP handlers  │
            │      │ lock-free queues                                            │
            │      ▼                                                             │
            │ geo shard threads (4)       own the live map of driver positions   │
            │      │                                                             │
            │      ├──► trace archiver thread  (GPS history → disk via io_uring) │
            │      └──► "driver available" events                                │
            │                     ▼                                              │
            │ matcher threads (4)         pair trips with drivers                │
            │ surge thread                recompute prices every 5 s             │
            │ flush thread                copy positions to Redis every 1 s      │
            └────────────────────┬──────────────────────────┬────────────────────┘
                          PostgreSQL + PostGIS             Redis
                     (trips, audit log: the truth)   (last positions: a cache)
```

**Why one thread per job?** Each thread does one kind of work, so it never waits
on another kind. The GPS pipeline never waits for the database, and matching never
waits for disk writes. This is pillar 2 (multithreading).

---

## 2. Life of one GPS ping

1. The driver's phone sends **32 bytes**: `seq (8) | lat (8) | lng (8) | timestamp (8)`.
   *(`src/server/ws_driver.cpp`, `handleNewMessage`)*
   - **Why binary, not JSON?** Pings are about 99% of all traffic. Parsing
     `{"lat":32.78,...}` means scanning text and allocating strings, while 32 fixed
     bytes are read with 4 `memcpy` calls. Control messages (accept, end) are rare,
     so they stay JSON for readability.
2. The IO thread puts the ping on its driver's **shard queue** (lock-free, §5.1)
   and returns immediately. It doesn't touch the map itself. If that shard's thread is
   asleep, the IO thread wakes it (futex); see "idle shards" in §6.
3. That shard's thread pops the ping and **validates** it *(geo_index.cpp `apply`)*:
   - **Sequence number:** if `seq <= last_seq`, the ping is old or duplicated and is
     dropped. Without this, a delayed packet could move a driver backwards (pillar 7).
   - **Speed check:** if the driver "moved" faster than 70 m/s (~250 km/h), it's GPS
     garbage or spoofing, so it's rejected (security).
4. It writes the new position (seqlock, §5.3) and, if the driver entered a
   different hexagon, moves them between hexagon lists.
5. **Hooks** (`app.cpp`): hand the point to the trace archiver; if the driver is on
   a trip, push `driver_loc` to the rider; if the driver is idle, just entered a new
   hexagon, and trips are waiting, send a "driver available" event to the matcher (§7).

Measured on your laptop: **p50 127 µs, p99 367 µs** from frame received to applied.

---

## 3. Life of one trip

| Step | Where | What happens |
|---|---|---|
| Quote | `http_api.cpp` `/v1/quotes` | Fare computed in integer cents with the current surge (§9). The database refuses the quote if the pickup is outside the service polygon (PostGIS `ST_Covers`). The quote is valid for 2 minutes and is bound to that rider. |
| Book | `/v1/trips` → `trip_repo.cpp` `create_trip` | One SQL statement: check the quote, insert the trip, insert audit event #1. An `Idempotency-Key` makes retries safe (§8.3). |
| Match | `dispatcher.cpp` | §7. A driver is reserved with CAS and offered the trip, with a 15 s timer. |
| Accept | `on_accept` | Driver RESERVED → ON_TRIP in memory, then DB REQUESTED → MATCHED (optimistic, §8.2). The rider is told "matched". |
| Ride | `on_driver_event` | `arrived` → `start` → `end`. Each is a checked transition; only the assigned driver may make it. |
| Done | `release_driver` | The driver becomes IDLE and is **immediately** matched again if trips are waiting. |

---

## 4. The trip state machine (`src/core/trips/state_machine.h`)

```
REQUESTED ─match→ MATCHED ─arrive→ DRIVER_ARRIVED ─start→ IN_PROGRESS ─end→ COMPLETED
    │                │                    │
    ├─expire→ EXPIRED└─────cancel─────────┴──────────────→ CANCELLED
    └─cancel→ CANCELLED
```

- It's a **table**, not if/else chains: `kTransitions` lists `(from, event) → to`,
  plus **who** may trigger it (rider / driver / system).
- `constexpr` + `static_assert`: the compiler checks rules like "a rider can't end a
  trip" **at compile time**. If someone edits the table wrongly, the build fails.
- **The same rules are enforced again in SQL** (`UPDATE ... WHERE state = $from`), so
  even a bug in C++ can't produce an illegal jump. The invariant script checks the
  audit log for any illegal transition.
- *Test:* `test_state_machine.cpp` includes a **property test**: 10,000 random event
  sequences, checking that terminal states are final and every step is legal.

**Interview Q:** *Why is IN_PROGRESS → CANCELLED system-only?* A rider can't cancel
mid-ride; only an operator could. It's a product rule encoded in one place.

---

## 5. Concurrency toolkit

### 5.1 Lock-free bounded queue (`src/core/concurrency/mpmc_queue.h`)

**Job:** move pings from 4 IO threads to each shard thread, and tasks to matcher
threads, without locks.

**How it works (Dmitry Vyukov's design):** a ring of N cells. Each cell has a
**sequence number** that says whose turn it is:
- cell `i` starts with `seq = i`, meaning "free for the producer whose ticket is i".
- A producer takes ticket `pos` with a **CAS** on `enqueue_pos`, writes the data, then
  sets `seq = pos + 1`, meaning "ready for the consumer with ticket pos".
- A consumer takes ticket `pos` with a CAS on `dequeue_pos`, reads the data, then sets
  `seq = pos + N`, meaning "free for the producer one lap later".

The `seq` store uses `memory_order_release` and the load `acquire`: the data written
before the release is guaranteed visible after the acquire. **No mutex and no
allocation after construction.** `enqueue_pos` and `dequeue_pos` sit on separate
64-byte cache lines (`alignas(64)`), so producers and consumers don't fight over one
cache line (**false sharing**).

**Bounded on purpose:** when it's full, `try_push` returns false and we drop the ping
(`pings_backpressure`). A newer ping arrives within a second, and an unbounded queue
would let an overloaded server eat all its memory. This is **load shedding**.

**Measured:** 9.5 M items/s with 4 producers → 1 consumer on your laptop.
*Test:* 8 producers × 50,000 items. Every item arrives exactly once, in per-producer
order. Also run under ThreadSanitizer.

### 5.2 Driver reservation by CAS (`driver_registry.h`, `try_transition`)

The most important line in the project:

```cpp
bool try_transition(DriverState from, DriverState to) {
    auto f = static_cast<uint8_t>(from);
    return state.compare_exchange_strong(f, static_cast<uint8_t>(to), std::memory_order_acq_rel);
}
```

`compare_exchange` means: "if state is still IDLE, make it RESERVED; otherwise tell
me I lost." The CPU does it as **one indivisible instruction** (`lock cmpxchg` on x86).
When two matcher threads try to grab the same driver at the same instant, **exactly
one** succeeds.

**Why not a mutex per driver?** A mutex would be held while we decide and send the
offer. CAS holds nothing; the loser just tries the next driver
(`reservation_conflicts` counts these).

**Ownership token, `Driver::trip_id`:** reserving also CASes `trip_id: 0 → T`.
Releasing CASes `trip_id: T → 0`. When three things race to release the same driver
(rider cancels, offer times out, accept fails), only the one whose CAS succeeds may
release. That's how we avoid "released twice, then given two trips".

*Test:* `DriverReservation.ExactlyOneWinnerPerRound`: 8 threads race for one driver,
20,000 rounds, exactly one winner every round.

### 5.3 Seqlock for positions (`driver_registry.h`, `write_position` / `read_position`)

**Problem:** one shard thread writes a driver's (lat, lng, ts) about once per second;
many matcher threads read it. Readers must never see a half-written position (new lat,
old lng).

**Seqlock:** a counter beside the data. The writer makes it odd ("writing"), writes,
then makes it even ("done"). A reader copies the data and checks that the counter
was even and unchanged before and after; otherwise it retries.
- The writer **never waits** for readers. Readers almost never retry, because writes
  are rare and tiny.
- Fields are `std::atomic<double>` with relaxed order plus fences, so there's no data
  race in the C++ sense (ThreadSanitizer stays quiet).

**Why it works here:** there is exactly **one writer per driver**, because a driver's
pings always go to the same shard (§6). Seqlocks need a single writer.

*Test:* `Seqlock.ReadersNeverSeeTornPosition`: 3 readers against 1 writer, checking
that `lat == -lng == ts` always holds.

### 5.4 Epoch-Based Reclamation (`src/core/concurrency/ebr.*`)

**Problem:** the surge table is read by every quote and replaced every 5 s. Readers
use it with **no lock**. When can the writer `delete` the old table? A reader might
still be in the middle of reading it.

**EBR in one paragraph:** there's a global counter, the **epoch**. A reader calls
`pin()`, which writes "I'm reading, I saw epoch e" into its own slot, then reads the
pointer. A writer swaps in the new table and **retires** the old one with the current
epoch r, then bumps the epoch. The old table is freed only when **every pinned reader
shows an epoch > r**, because such a reader started after the swap and must be
looking at the new table.

**Why does `pin()` re-check the epoch in a loop?** Between "read epoch" and "write it
to my slot", the writer might bump the epoch. The loop re-reads until the slot holds
the current value, so a reader can't announce an old epoch after having read the new
pointer, and the writer can't miss a reader that announced late. All of these
operations use `seq_cst` ordering.

**Honest note:** for one small table, `std::atomic<std::shared_ptr>` (C++20) or RCU
would also work. EBR is here because it's the general tool: it scales to many objects
and readers pay no reference-count traffic. Say exactly that if asked.

*Test:* `Ebr.NoUseAfterFreeUnderChurn`: 4 readers, 20,000 swaps, plus AddressSanitizer
to prove nothing is read after being freed.

### 5.5 Striped locks

Several maps are shared by many threads: connections, pending trips, the waiting
index, the idempotency cache. One big mutex would make every thread queue up. Instead
each map is split into 32–64 **stripes**, each with its own mutex; a key's hash picks
its stripe. Two threads only wait for each other if their keys land in the same stripe.

### 5.6 Arena allocator (`src/core/concurrency/arena.h`)

Each matching round builds a short-lived candidate list. `new`/`delete` for that
means a malloc and a free per search. Instead, every matcher thread owns an **arena**:
allocation is a pointer bump, and `reset()` frees everything at once. It plugs into
`std::pmr::vector`. In steady state, a search costs **zero mallocs**.

### 5.7 Sharded LRU cache (`sharded_lru.h`)

It holds recent booking responses by `rider:Idempotency-Key`, so a retried POST is
answered from memory. It combines LRU (list + hash map, evicting the least recently
used entry) with striping (§5.5). The database stays the real guarantee (§8.3); the
cache only saves a round trip.

---

## 6. The geo index (`src/core/geo/geo_index.*`, `geo.h`)

**Hexagons (Uber's H3 library):** the Earth is tiled into hexagons. At **resolution 9**
each is about 0.1 km² (edge ~174 m). Each driver is filed under their hexagon.

**Why hexagons rather than squares?** All 6 neighbours of a hexagon are the same
distance away (a square has 4 near neighbours and 4 far diagonals), so "rings" of
hexagons approximate circles well.

**Finding nearby drivers, `nearby()`:** look in the pickup hexagon (ring 0), then the
ring around it (ring 1: 6 hexagons), ring 2 (12), and so on, collecting IDLE drivers,
until we have enough, **plus one more ring**. Why the extra ring? A driver in ring k+1
can be closer than a far corner of ring k, because hexagons are not circles. Results
are sorted by real distance (haversine). Measured: **p99 99 µs** with 5,000 drivers.

**Sharding by driver, not by area:** driver i always goes to shard `i % 4`.
- That gives one writer per driver: positions need no locks (seqlock), sequence
  checks need no CAS, and pings are processed in order.
- The cost: a search must look in all 4 shards for each hexagon. That's cheap:
  4 hash lookups under shared (read) locks.
- The alternative, sharding by area, would mean a driver crossing a boundary moves
  between threads mid-stream, which is a hard ordering problem.

**Idle shards: spin, then sleep on a futex.** The first version polled: `yield()` 64
times, then `sleep(200 µs)`, forever. The flame graph (§12) showed this burned most of the
server's CPU in the kernel (56% of samples at 10,000 pings/s) and added up to 200 µs to
every ping at light load. Now a shard spins ~256 `pause` instructions (no syscalls,
microseconds), then sets `sleeping = true` and waits on a futex. A producer wakes it only
if `sleeping` is set, so under load there are no wake-ups at all. The lost-wake-up race is
handled exactly as in §7.3: the producer writes the queue, fences, reads `sleeping`; the
shard writes `sleeping`, fences, re-reads the queue. **Measured:** idle CPU 16% → 1.5% of a
core, CPU at normal load −33%, ping p50 135 µs → 23 µs. (p99 rose slightly on the 2-core
test machine, because waking a thread costs a context switch.)

**Why not PostGIS for this?** 5,000–50,000 position updates per second as SQL UPDATEs
with index maintenance would saturate Postgres, and positions are stale within a
second anyway. In-memory is the right home for data that is hot and short-lived.
PostGIS answers the cold, durable questions: "is this point in our service area?" and
"which trips started near here?" (`/v1/nearby/trips`).

---

## 7. Matching (`src/server/dispatcher.*`, `src/core/matching/waiting_index.h`)

This is the part you'll be asked about most, and it has the best story, so it's
covered in detail.

### 7.1 Version 1: polling (what we started with)

Every trip that found no driver **re-searched every second** on a timer. All timers
ran on Drogon's main event loop, which is **one thread**.

Your contention test (200 drivers, 2,000 riders, 100 trips/s) exposed two problems:
1. **Wasted work:** 112,967 searches in 80 s, nearly all finding nothing, because
   1,500 waiting trips each asked once per second.
2. **No real parallelism:** with one thread doing retries, two matchers almost never
   raced, so the CAS defense was barely exercised (2–7 conflicts).

### 7.2 Version 2: event-driven, two directions, worker pool (current)

**Taxi-stand version:** customers don't keep asking. When a taxi becomes free, the
dispatcher gives it the customer **who has waited longest** nearby.

**(A) Trip-side, `match_trip`:** a new trip searches for the nearest IDLE drivers and
reserves one with CAS. If it finds none, it **parks** in the waiting index and stops.

**(B) Driver-side, `match_driver`:** whenever a driver **becomes available**, it looks
up the oldest waiting trip within range and takes it. "Available" happens when:
- they finish, cancel, decline or time out of a trip (`release_driver`)
- they come online (`ws_driver.cpp`)
- they're idle and drive into a new hexagon (geo hook in `app.cpp`)

**The waiting index:** waiting trips are grouped by H3 resolution-7 zone (~5 km²) and
sorted oldest first inside each zone. A lookup checks the driver's zone plus enough
neighbouring rings to cover the 5 km pickup radius. `erase()` doubles as the **claim**:
if two freed drivers reach for the same trip, exactly one `erase` returns true.
*Test:* `ConcurrentClaimsExactlyOnce`: 8 threads, 2,000 trips, each claimed once.

**Worker pool:** 4 matcher threads pull tasks (new trip, driver available, offer
timeout) from a lock-free queue (§5.1), so matching truly runs in parallel. Timers
only enqueue tasks. **Idle workers sleep** in `std::atomic::wait()` (a futex) until
an enqueue bumps a counter, so they cost zero CPU when there's no work. A first
version spun and napped instead; on your laptop that raised server CPU from 61% to 87%
at normal load. Now it's back to the old level. The subtle part: the worker reads the
counter *before* re-checking the queue, so an enqueue between the two can't be missed.

**Oldest first, not nearest first, on the driver side:** fairness. Under overload,
"nearest" lets new trips near drivers jump the queue while older ones expire. The
honest trade-off: under heavy overload, the median wait of **served** trips goes up
(everyone waits their turn) while throughput stays the same. Real systems blend wait
time and distance into one score; this is a simple version of that.

### 7.3 The hard part: the lost wake-up

The classic bug in event-driven designs is when both sides miss each other:

```
time →   Trip T                              Driver D
  1      searches: D is busy, no match
  2                                          finishes ride → IDLE
  3                                          checks waiting index: empty!
  4      parks itself in the waiting index
         → T waits forever although D is free and nearby
```

**The fix (`match_trip`, after parking):** T parks first, then **searches once more**.
Each side does *write, then full memory fence, then read*:
- the driver writes IDLE, fences, then reads the waiting index;
- the trip writes itself into the index, fences, then reads driver states.

With a `seq_cst` fence on both sides, at least one of them is guaranteed to see the
other's write. This is the same reasoning as Dekker's / Peterson's mutual exclusion.
The metric `wakeup_guard_matches` counts how often the re-check found the driver
(it's rare but non-zero, which proves the race is real).

**Safety net:** a sweep (every 1 s, bookkeeping only) re-searches a long-waiting trip
after 10 s, then 20 s, 40 s… (**exponential backoff**). One real case needs it: an
idle driver drifting across the 5 km boundary without entering a new hexagon. In
testing, `safety_net_matches` was **6 out of about 1,300 matches**. That's the
evidence for the claim "event-driven covers about 99.5%".

### 7.4 Bugs that measurement found while building v2

These are excellent interview stories, because they show you test, not just write code.

1. **Message ordering (found by the simulator's double-offer check).** When a trip
   ended, the server released the driver and *then* sent "trip_completed". The new
   matcher was fast enough to send a **new offer in between**, so the phone saw
   "new offer" before "trip done". It wasn't a double booking (the server state was
   right), but the app's view was wrong.
   **Fix:** `release_driver(idx, trip, &notice)` sends the notice **before** the
   driver becomes matchable. The order of calls on one connection is the order the
   phone receives them.
2. **Radius mismatch (found by comparing latency against v1).** A trip searched up
   to ~4.5 km (15 rings × ~300 m), but freed drivers only looked 3 km out, so some
   waits got longer. A debug check proved no trip was left waiting with a free driver
   inside the radius; the gap was the policy itself. **Fix:** one `max_pickup_m`
   (5 km) shared by both directions.
3. **Stuck trip after a crash (found by your chaos test, 1 trip in ~1,200).** After a
   restart the server told a reconnecting driver "you're on trip 2775" but **not which
   step** it was at, so the driver app had to *guess* by sending arrived → start → end
   and seeing which was accepted (~450 rejected commands per crash). In a rare race, a
   timer from before the crash fired as well, a duplicate command was rejected at the
   wrong moment, and the driver app abandoned the trip. It stayed IN_PROGRESS forever.
   **Fix:** the server tracks each driver's trip step (`Driver::trip_state`) and sends
   it in the reconnect `welcome`; the app resumes at exactly that step, and a rejected
   *duplicate* command is ignored instead of ending the trip. Verified: 4 crash runs,
   every trip finished, 0 drivers stuck mid-trip. **Lesson:** after a restart, the
   server must give clients enough state to resume without guessing.
4. **Losing every candidate in a burst:** if 60 riders book at one spot, they all
   see the same 16 nearest drivers. **Fix:** if a trip loses *every* candidate to
   other trips, it searches again (up to 4 times) before parking
   (`match_research_rounds`).

### 7.5 Before / after (2-vCPU workspace, same simulator settings)

| Test | Metric | v1 polling | v2 event-driven |
|---|---|---|---|
| Overload: 200 drivers, 100 trips/s, 60 s | geo searches | 112,967 | **10,447 (10.8× fewer)** |
| | trips matched | 1,291 | 1,321 (same; limited by supply) |
| | server CPU | 29 s | 23 s |
| Burst: 60 riders at one spot every 5 s | time to first offer p99 (3 runs) | 4.0–6.0 s | 4.5–8.1 s (same range: noisy) |
| Normal: 3,000 drivers, 30 trips/s | time to first offer p50 / p99 | 1.09 / 3.33 ms | 1.22 / 3.58 ms (+0.13 ms queue hop) |
| All tests | double assignments / double offers | 0 / 0 | 0 / 0 |
| **Your laptop**, burst test | CAS conflicts (real races) | n/a | **234, with 0 double bookings** |
| **Your laptop**, overload | geo searches | 112,727 | **~10,450 (10.8× fewer)** |

**Honest summary:** v2's win is efficiency under load (an order of magnitude less
wasted work) with no loss of correctness or normal-case latency. It isn't faster for
an individual rider.

**Live contention, proven on your laptop:** the 2-core workspace produced only 11–30
conflicts per burst run, but your 12-thread laptop produced **234 real reservation
races, all resolved with 0 double bookings**.

**Cost under bursts:** 60 simultaneous bookings queue behind each other (8 database
connections), so booking p50 rose to ~14 ms during bursts, against 1.7 ms at normal
load. That's queueing, not slowness: normal-load latency is unchanged.

### 7.6 Offers, timeouts, accept

- **Offer timer:** `runAfter(15 s)` on the event loop enqueues an `OfferTimeout` task
  carrying a **token**. A timeout only acts if the trip still has that exact offer
  outstanding (the token matches); stale timers are ignored. The alternative,
  cancelling timers, is fiddlier and racier.
- **Accept:** the pending record is removed under its stripe lock, so this coroutine
  now owns the trip's matching. Then RESERVED → ON_TRIP, then the DB transition. If
  the DB says no (the rider cancelled first), the driver is released and the trip
  re-queued if it's still REQUESTED.
- **Never hold a lock while doing I/O:** `send_offer` unlocks before sending, and
  database calls happen in coroutines with no locks held.

### 7.7 Batch matching: the Hungarian algorithm (`src/core/matching/assignment.*`)

**Why greedy can be bad.** Greedy decides one trip at a time:

```
trip A (first):  D1 is 1 km away, D2 is 2 km   -> greedy gives A the nearest, D1
trip B (next):   D1 is 1 km away, D2 is 10 km  -> only D2 is left: 10 km
greedy total 11 km        optimal: A-D2 (2 km) + B-D1 (1 km) = 3 km
```

Our greedy is also **oldest-first** on the driver side (a freed driver takes the
oldest waiting trip within 5 km, for fairness), so under scarce supply it sends
drivers on long pickups while a closer trip waits.

**What batch mode does** (`"matching_mode": "batch"`): every `batch_window_ms`
(2 s) a timer enqueues one `BatchTick` task on the matcher pool:

1. **Snapshot** every trip with no offer out (each stripe locked briefly).
2. **Build a sparse graph:** for each trip, the 16 nearest free drivers within
   `max_pickup_m`, minus drivers who declined it and disconnected drivers. Edge
   weight = pickup distance.
3. **Split into connected components** with union-find. Trips in different parts of
   the city share no drivers, so they can't affect each other. One big O(n³) problem
   becomes many small ones (measured: up to 141 trips per round, solved in ≤ 22 ms).
   A component above `batch_max_component` (400) falls back to greedy, shortest
   edges first, to bound the worst case.
4. **Solve each component exactly** with the Hungarian algorithm (Kuhn–Munkres with
   row/column potentials). Forbidden pairs get a huge cost (`kInfeasible`), so the
   solution **first maximises the number of trips served, then minimises total
   distance**. It works on rectangular matrices by transposing when there are more
   trips than drivers.
5. **Apply:** for each pair, lock the trip's stripe, check it still needs a driver,
   CAS the driver IDLE → RESERVED, send the offer. Anything that changed since the
   snapshot (rider cancelled, driver went busy) is skipped and retried next round.

**What is turned off in batch mode:** trip-side (A) and driver-side (B) matching
return immediately, and declines/timeouts don't trigger an immediate re-search. A
`batch_busy_` flag ensures only one round runs at a time, so the solver never races
itself; the CAS still protects against everything else. Expiry, recovery and the
offer protocol are unchanged, and the kill -9 test passes in batch mode too (246
trips in flight, 0 stuck).

**How it's tested:** `test_assignment.cpp` compares the solver with **brute force on
400 random matrices** (square, wide and tall, 25% forbidden pairs): same number of
matches, same minimum cost. Plus the greedy trap above (11 km vs 3 km), a case where
greedy strands a trip that batch serves, component splitting and the fallback, and
a random-city test where batch is never worse than greedy.

**Results** (README §6): with scarce drivers, average pickup **−34%** and completed
trips **+28–34%**; with plenty of drivers, −3% pickup for 1.2 s more waiting. So
greedy stays the default. The cost of batching is latency: every trip waits up to
one window (median offer time 0.25 s → 2.1 s).

**What a production system would add:** switch per zone based on the ratio of
waiting trips to free drivers, use road ETA as the cost, add a waiting-time term so
the same far-away rider isn't left over every round, and let drivers who are about
to finish a trip join the batch.

### 7.8 Road travel time instead of straight-line distance (`src/core/geo/road_graph.*`, `tools/build_road_graph.cpp`)

**The problem.** "Nearest driver" by straight line is often wrong in a real city. A
driver 400 m away across a river may need 10 minutes to reach you over the only
bridge, while one 2 km away on the same avenue needs 3. Canals, highways, rail lines
and one-way streets all do this.

**Building the graph (offline).** `build_road_graph city.osm.pbf data/roads.bin`
reads an OpenStreetMap extract with libosmium (only this tool needs it):

1. Keeps drivable ways (`highway=motorway … residential, service`), drops footways,
   private roads and construction, and applies one-way rules (`oneway=yes/-1`,
   roundabouts, motorways).
2. Keeps only intersections, way ends, and a point every ~250 m on long roads,
   joining the pieces in between. Utrecht: 15,336 nodes instead of every OSM point.
3. Edge time = length / speed. Speed comes from `maxspeed` (× 0.85 for signals and
   turns), else from the road class (motorway 100 km/h … residential 30).
4. Keeps the **largest strongly connected component** (Kosaraju, iterative). Without
   this, a point could snap to a gated parking lot from which nothing is reachable.

The output is a compact binary file: float lat/lng per node, and the edges in
**CSR** form (`offset[n+1]`, `target[m]`, `time[m]`), checked on load (a corrupt
file is refused, not trusted).

**One query per trip, not per driver.** The question is "how long would each of these
16 drivers take to reach this pickup?". That's ONE Dijkstra search *from the pickup*
over the **reversed** edges (driver → pickup direction, so one-way streets count the
right way round), and it stops as soon as all 16 drivers' nodes are settled, or at
`max_pickup_s` (15 min). Measured on Utrecht: p50 0.6 ms, p99 2–2.6 ms, about 3,600
of 14,569 nodes settled.

**Thread safety without locks.** The graph never changes after loading. Each matcher
thread has its own scratch arrays (`thread_local`), and after a search it resets only
the nodes it touched, so a query costs O(nodes visited), not O(all nodes).

**How it's used.** With `"pickup_cost": "eta"` (the default when `road_graph` is set):
- greedy: the 16 nearest drivers by straight line, re-ranked by drive time; drivers who
  can't get there in 15 min are dropped;
- driver-side: a freed driver only takes a waiting trip it can reach in 15 min;
- batch: the Hungarian cost is drive time in seconds instead of meters;
- the offer tells the driver `pickup_eta_s`.

**Results** (README §6, Utrecht): average real pickup drive −31% with greedy (134/143 s →
92/100 s); with batch, 12–15% more trips completed. The chosen drivers are *farther* as
the crow flies (470 → 560 m), yet faster to arrive.

**Tests.** A river town with one far bridge (the closer driver must be ranked slower), a
one-way loop, corrupt files, and 200 random routes on real Helsinki data compared with
an independent forward Dijkstra (exact match).

**Honest limits.** Free-flow speeds (no traffic), no turn costs, and the candidate pool
is still the 16 nearest by straight line. A driver 3 km away on a highway can be
missed. Production systems use live traffic and contraction hierarchies to make
city-wide queries fast.

### 7.9 Batch where it's busy, greedy where it's quiet (`"matching_mode": "auto"`, `core/matching/zone_modes.h`)

Batch matching shortens pickups only where drivers are scarce, and it always costs
1–2 s of waiting. A real city is both at once: downtown at 6 pm is scarce, the suburbs
aren't. So every batch window (2 s), each H3 res-7 zone (~5 km²) decides for itself:

    demand   = trips that needed a driver in this window (new ones + any still unassigned)
    pressure = demand / free drivers in the zone and its 6 neighbours (~35 km²)

    greedy -> batch   when demand >= 3 and pressure >= 0.2
    batch  -> greedy  when demand == 0 or pressure < 0.05

- **Why demand, not "trips waiting"?** My first version used waiting trips, and it never
  switched once. Greedy gives every trip to SOME driver immediately, even one 5 km
  away, so scarcity shows up as *long pickups*, not as a queue. Measuring before
  choosing the signal caught that.
- **Two thresholds (hysteresis)** stop a zone at the boundary from flipping every 2 s.
- **Thresholds were measured, not guessed.** With switching disabled, busy zones had a
  pressure of p50 0.10 and p90 0.51 (metric `zone_pressure_x100`).
- **Handover is explicit.** When a zone goes back to greedy, its unassigned trips were
  never parked in the waiting index (batch held them), so each is handed to greedy
  matching at once. Without that they would wait for the 10 s safety net.
- **Result, honestly: it rarely triggers.** In the Utrecht hotspot runs a zone switched
  to batch once, switched straight back, and made no batch offers. Free drivers in the
  6 neighbouring zones keep the pressure low even while downtown pickups are long.
  It's off by default (greedy is). The better signal is probably the *predicted pickup
  time* of the trips, which the road graph now provides.
- The set of batching zones is a copy-on-write `std::atomic<std::shared_ptr<const set>>`:
  read lock-free on every new trip, replaced once per window.

---

## 8. Database design (`migrations/001_schema.sql`, `src/server/trip_repo.cpp`)

### 8.1 Schema highlights

- `trips.state` is TEXT with a CHECK constraint, readable in psql.
- **Money is BIGINT cents**; surge is INT ×100.
- **`one_active_trip_per_driver`**: a *partial* unique index on `driver_id` over
  active states only. It means "a driver can appear in at most one active trip". It's
  the last line of defense: even if every C++ check failed, Postgres would refuse the
  second assignment. **`one_active_trip_per_rider`** does the same for riders.
- `trip_events`: an append-only audit log, with primary key `(trip_id, seq)`.
- GiST indexes on geography columns for PostGIS queries.

### 8.2 Optimistic transitions (`transition()`)

```sql
WITH u AS (
  UPDATE trips SET state = $to, version = version + 1, ...
  WHERE id = $1 AND state = $from            -- ← the optimistic lock
  RETURNING id, version)
INSERT INTO trip_events (...) SELECT id, version, $from, $to, ... FROM u
```

- **One statement, one round trip, atomic:** the state change and its audit row
  either both happen or neither does.
- **`WHERE state = $from`** is a compare-and-swap in SQL. If two events race (the
  rider cancels as the driver accepts), only one UPDATE matches a row; the other gets
  0 rows and handles it.
- **Why not `SELECT ... FOR UPDATE`?** That's pessimistic locking: it holds a row
  lock across round trips. Conflicts are rare here, so optimistic is faster and can't
  deadlock.
- `version` doubles as the event sequence number, so the invariant "events are
  exactly 1..version" can be checked in SQL (check #3).

### 8.3 Idempotent booking (`create_trip()`)

Phones retry when the network hiccups. Without protection, one tap could create two
trips.
- The client sends `Idempotency-Key: <random>`. The trip row stores it, with a UNIQUE
  constraint.
- `INSERT ... ON CONFLICT (idempotency_key) DO NOTHING`: a repeat inserts nothing,
  and we return the original trip with `200` + `Idempotent-Replay: true`.
- **Race between two identical retries:** the loser may hit the *rider* unique index
  first, so that case is also checked against the idempotency key before answering
  "rider busy".
- Measured: **115/115** retries returned the same trip.

### 8.4 Error classification by SQLSTATE

Drogon 1.8's Postgres driver throws a generic `SqlError`, not the typed
`UniqueViolation`, so `sql_state()` reads the standard code: `23505` = unique
violation, `22xxx` = bad input. That's robust across driver versions.

### 8.5 Coroutines, and why `spawn()` exists

Every DB call is `co_await db->execSqlCoro(...)`: the thread is freed while Postgres
works, and Drogon resumes the function when the answer arrives, so there are no
callback pyramids. **Gotcha found by reading Drogon's source:** an exception escaping
a fire-and-forget coroutine calls `std::terminate()`, so one DB timeout would kill the
server. `spawn()` wraps every background coroutine in try/catch.

---

## 9. Pricing (`src/core/pricing/`)

- **Fare** = max(min_fare, base + per_km × km + per_min × min) × surge + booking fee,
  in **integer cents** with explicit rounding (`div_round`). Floating-point money
  drifts (0.1 + 0.2 ≠ 0.3).
- **Surge per resolution-7 zone**, recomputed every 5 s by its own thread:
  - demand = quote requests in the last 5 minutes; supply = idle drivers in the zone.
  - raw = 1 + 0.5 × (demand/supply − 1), clamped to 1.0×–3.0×.
  - **EWMA smoothing** (`new = old + 0.4 × (raw − old)`) means the price moves
    gradually, not in jumps.
  - **Hysteresis:** publish only if the change is at least 0.1×. Without it, the price
    would flicker 1.4×→1.5×→1.4× every 5 s.
- **Versioned immutable snapshots (pillar 7):** each recompute builds a *new* table
  with `version + 1` and swaps the pointer (EBR, §5.4). A quote records
  `surge_version`, so you can always explain which price table it came from.

---

## 10. Durability: the GPS trace archive (`src/core/storage/`)

**Why have it?** It answers "show me the route of disputed trip 4812." Storing every
ping in Postgres would cost a row plus index entries per ping, about 5,000 rows/s, so
pings go to compact files written by one background thread.

**Format (`trace_format.h`):**
- A file is a sequence of **64 KiB blocks**, each starting on a 4096-byte boundary.
- Each block has a 40-byte header (magic, record count, lengths, base timestamp,
  flags) and a **CRC32C checksum** over header plus payload. A torn write or flipped
  bit is detected on read.
- **Compression, step 1: delta + zigzag + varint.** Each point is stored as the
  *difference* from the same driver's previous point (moving ~10 m gives a delta of
  ~90 µ°). Zigzag maps small negatives to small positives (−1→1, 1→2), and varint
  stores small numbers in 1–2 bytes. A 32-byte point becomes ~7 bytes.
- **Step 2: LZ4** on the whole block, used only if it actually shrinks it.
- **Keyframes every 16 blocks:** deltas chain points together, so one corrupt block
  would break everything after it. Every 16th block resets the chain, so damage stays
  inside one group of 16. *Tested:* corrupting block 5 loses blocks 5–15, and blocks
  16+ decode fine.
- Measured: **4.7× compression** (6.9 bytes/point) and 0 bad blocks after `kill -9`.

**I/O (`trace_archiver.cpp`):**
- **io_uring:** the thread submits writes to a kernel ring buffer and keeps going; up
  to 8 blocks can be in flight. Completions are collected later. There's no thread
  per write and no blocking call.
- **O_DIRECT:** bypasses the page cache. Data isn't copied twice, and latency doesn't
  depend on memory pressure. It requires 4096-aligned buffers, offsets and sizes,
  hence `posix_memalign` and padding.
- **Group commit:** one `fdatasync` per second covers every block written in that
  second, issued through io_uring with `IOSQE_IO_DRAIN` so it runs after all earlier
  writes. That bounds loss to about one second of GPS history.
- **Fallback:** if io_uring is blocked (old kernel, Docker seccomp), it uses
  `pwrite`. `/health` reports which one is active.

**Honest note:** the archiver writes only ~1 block per second at this load, where
`pwrite` would perform the same. io_uring pays off when many writes are in flight. It
is here to demonstrate the technique; don't claim it speeds up this workload.

---

## 11. Recovery and lifecycle (`recovery.cpp`, `app.cpp`, `main.cpp`)

**Principle:** Postgres is the truth; memory is a cache of it.

On startup, before accepting trips:
1. Load active trips from Postgres. MATCHED / ARRIVED / IN_PROGRESS trips put their
   driver back into **ON_TRIP** (so a reconnecting driver can't get a second trip).
   REQUESTED trips are re-queued for matching after 3 s, giving drivers time to
   reconnect.
2. Load last positions from Redis (written every second by the flush thread), so the
   map is warm immediately.
3. Set `ready = true`. Until then, HTTP booking returns 503 and **driver WebSockets
   are refused**.

**Why refuse drivers during recovery?** The crash test found this: a driver connecting
during the 78 ms recovery window was told "you're IDLE", then recovery restored them
to ON_TRIP. The driver believed they were free while the server believed they were
busy, so their trip got stuck. Refusing makes the client retry a second later and
receive the correct state.

**Shutdown order (found by AddressSanitizer):** stop our threads (flush, surge,
matchers) **first**, then let Drogon destroy its DB and Redis clients. The reverse
order used the Redis client after it was freed.

**Resuming after reconnect:** the `welcome` message carries `trip_id` and
`trip_state` (MATCHED / DRIVER_ARRIVED / IN_PROGRESS), kept in memory in
`Driver::trip_state` and restored from Postgres during recovery. Without the step, a
client has to guess, and guessing caused a stuck trip (§7.4, bug 3).

**Measured:** `kill -9` with ~260 trips in flight → ready again in under 250 ms; every
trip finished; all 7 invariants clean; 0 drivers left mid-trip.

**Limit:** this tests a **process** crash. A power cut (machine crash) wasn't tested.

---

## 12. Observability and testing

**Histogram (`histogram.h`):** HDR-style buckets. Each power of two is split into 16
linear sub-buckets, so any percentile is within ~6% of the true value, using ~650
buckets regardless of range. `record()` is one relaxed atomic increment, safe on any
hot path. Reported values are bucket upper bounds, which explains round numbers like
33,554,432 µs.

**Metrics:** `/metrics` (Prometheus text) and `/v1/stats` (JSON). Counters marked
"must be 0" are correctness invariants, not just performance numbers.

**Simulator (`sim/simulator.cpp`):** thousands of WebSocket drivers and riders with
Poisson arrivals, random accept/decline, retries (idempotency check), cancellations,
bursts, reconnect after a server crash with resume of restored trips, and end-of-run
reconciliation (riders who missed a push ask `GET /v1/trips/{id}`). Its own
correctness check: **an offer received while the driver thinks it's busy** is counted
as a violation. That check found the ordering bug in §7.4.

**Soak test (`scripts/soak_test.sh`):** hours at steady load, sampling memory, CPU and
per-minute latency (via `POST /v1/stats/reset`). Its verdict separates real leaks from
**bounded** growth: the idempotency cache legitimately grows to 100,000 entries, then stops.

**Flame graph (`scripts/flamegraph.sh`):** `perf record -e cpu-clock` on the server under
load, rendered with Brendan Gregg's FlameGraph, plus CPU **by thread** (threads are named
`ul-shard-N`, `ul-match-N`, `ul-archiver`, …) and **by component** (kernel / Drogon / our
code / libc). The first profile found the shard polling problem (§6). After the fix, the
biggest remaining cost is the kernel network path: one syscall per WebSocket frame.

**Live map (`web/map.html` + `GET /v1/map/snapshot`):** a demo view, not part of the
system's design. The snapshot is built by hand with `snprintf` (~1 ms for 2,500 drivers)
and the page draws thousands of dots on one `<canvas>`, interpolating positions between
snapshots so cars glide. Static files are served only from `web/` (`document_root`),
because Drogon's default would serve files from the working directory.

**Test layers:**

| Layer | What it proves |
|---|---|
| 74 unit tests (`tests/`) | logic of each component, including race tests |
| ThreadSanitizer | no data races in the lock-free code |
| AddressSanitizer + UBSan | no use-after-free, overflow or UB (also the live server under load) |
| `check_invariants.sql` | 7 database-level properties of every trip ever written |
| `chaos_test.sh` | correctness survives `kill -9` mid-load |
| simulator counters | client-visible correctness (double offers, idempotency) |

---

## 12.5 Authentication (`src/core/auth/jwt.*`, `src/server/auth.*`)

**Token format:** a standard JWT, `base64url(header).base64url(payload).base64url(signature)`,
signed with **HMAC-SHA256** (OpenSSL). The payload is
`{"sub":"42","role":"rider","iat":…,"exp":…,"iss":"uber-lite"}`.

**Verification order** (`ul::auth::verify`), cheapest and safest first:
1. Shape: three parts, valid base64url, at most 4 KiB (a huge header can't cost us).
2. Header: `alg` must be exactly `HS256`. This blocks the classic **`alg:none`**
   attack and algorithm confusion.
3. Signature: recomputed and compared with **`CRYPTO_memcmp`** (constant time), so
   response timing doesn't reveal how many bytes matched.
4. Claims, only after the signature is good: `iss`, a known `role`, a numeric `sub`
   (non-admins > 0), `iat` not in the future, `exp` not passed (30 s leeway for clock
   skew). JSON is parsed strictly, and **duplicate keys are rejected**, so a token
   can't carry two different `role` fields that two parsers read differently.

**Where identity comes from:** only the token. A rider token acts as that rider; a
`rider_id` in the body is optional and must match (403 otherwise). An admin token
can act for anyone but must say who. WebSockets take the token as `?token=` (browsers
can't set headers on a WebSocket handshake) and check the role: a rider token can't
open a driver socket. Reading someone else's trip, or cancelling it, answers **404,
not 403**, so you can't probe which trip IDs exist.

**Operational details:** the secret can come from `UL_JWT_SECRET` so it never sits in
a config file, and the server warns at start-up when it's the default or shorter than
32 bytes. `/v1/auth/dev-token` issues tokens in development; a real system would get
them from a login service. Failures increment `auth_failures`.

**Why HS256 and not RS256?** One service both issues and checks the tokens, so a
shared secret is simplest and fastest (~1 µs per check). With separate services you'd
use RS256/EdDSA so verifiers only hold a public key, plus a `kid` for key rotation.

**Tests:** 10 unit tests (round trip, wrong secret, tampered payload, `alg:none`,
one flipped signature bit, expiry with leeway, malformed inputs, bad claims even when
correctly signed, duplicate keys) and 17 end-to-end checks with curl and WebSockets.

### 12.6 Token lifecycle: refresh, logout, revocation (`src/core/auth/revocation.*`, `src/server/auth_api.cpp`)

**The trade-off JWTs make.** A JWT is checked with no database or network call, which
is why it's fast. The price: you can't log it out. A stolen token stays valid until it
expires. The standard answer has three parts, and all three are here.

**1. Short-lived access tokens (15 min) + long-lived refresh tokens (30 days).**
- A refresh token is an opaque random 256-bit string (`RAND_bytes`), not a JWT. Postgres
  stores only its **SHA-256 hash** (`refresh_tokens.token_hash`), so a leaked table can't
  be used to log in.
- `POST /v1/auth/refresh` trades it for a new access token AND a new refresh token in
  **one SQL statement** (a CTE: mark the old one used, insert the new one). Two
  concurrent refreshes can't both succeed.

**2. Rotation with reuse detection.** Every refresh token works once. If a used one
comes back, two parties hold it (the real app and a thief), and the server can't tell
which. So it revokes the whole session family (every token descended from that login)
and all of that user's access tokens, and the user logs in again. This is the
OAuth 2.0 security best-practice behaviour. Cost: a client that retries a refresh after
a timeout logs itself out. Some systems allow a few seconds' grace for that.

**3. A revocation list, checked on every request with no I/O.**
- Revoke one token by its `jti` (random token id) until its `exp`. After `exp` the entry
  is pointless and is pruned, so the list never grows without bound.
- Revoke a whole user: "tokens of rider 42 issued before T are void" (ban, password
  change, stolen refresh token).
- Readers load an immutable snapshot through `std::atomic<std::shared_ptr>` and look up
  in a hash map. Writers copy, modify and swap. Revocations are rare and checks are
  constant, so copy-on-write is the right trade.
  (`atomic<shared_ptr>` in libstdc++ uses a tiny internal lock; this is not the
  lock-free EBR path, and doesn't need to be.)
- **Across servers:** changes go to Redis (`ul:revoked_jti` sorted set scored by exp,
  `ul:revoked_sub` hash), *then* `INCR ul:revocation_version`. Every node polls the
  version each second and reloads only when it moved. Measured: a revocation on node A
  was enforced on node B within 1.6 s, and immediately on A.
- **Live WebSockets too.** A token is checked when a socket opens, but sockets live for
  hours. After every reload, and every 10 s, the server closes any socket whose token is
  revoked or expired. Measured: an admin revoking a driver closed their live socket
  immediately, and they couldn't reconnect.

**Tests.** 5 more unit tests (unique jti, per-token vs per-user revocation, pruning, 4
readers under churn, random tokens and SHA-256 test vectors), and 21 end-to-end checks
on two servers (`scripts/auth_lifecycle_check.py`, needs `pip install websockets` and two nodes on 8080/8081): rotation, reuse detection, logout only
ending that session, admin-only revoke, cross-node enforcement, sockets closed.

### 12.7 TLS (`scripts/tls_proxy.sh`, `scripts/gen_dev_cert.sh`)

**What I found first.** Ubuntu's Drogon/trantor packages are built with **no TLS backend**
(`trantor::utils::tlsBackend()` returns "None"). Worse, with `"https": true` in the
config, Drogon logs an error and then **serves plain HTTP on that port**. The server
now refuses to start in that case.

**What I did: terminate TLS at a proxy.** That's the usual production setup anyway (a
load balancer, Envoy or nginx). `tls_proxy.sh` runs nginx as your user:
- HTTPS and **secure WebSockets** (`wss://`) on 8443, forwarded to the app on
  127.0.0.1:8080. `config/config.proxied.json` binds the app to loopback only, so
  nothing reaches it without going through TLS.
- TLS 1.2 and 1.3 only (1.1 is refused), HSTS header, a session cache (resumed
  handshakes are cheap), WebSocket upgrade headers, 1 h idle timeout for long-lived sockets.
- `gen_dev_cert.sh` makes a private CA plus a server certificate for localhost and
  127.0.0.1 (ECDSA P-256). Clients **verify** it with `--cacert certs/ca.crt`. Without
  the CA, curl refuses (verify error 20). In production you'd use a real certificate.
- One TLS port per node in cluster mode (`NODES="8080 8081" ./scripts/tls_proxy.sh start`).

**Measuring what TLS costs.** The simulator uses the same TLS-less client library, so
`BENCH=1` adds local tunnels where nginx opens TLS for it. Two paths with the same
number of proxy hops, so the difference is TLS itself:

    plain: sim -> :9080 -> :8088 -> server        TLS: sim -> :9443 (TLS) -> :8443 (TLS ends) -> server

Measured: booking p50 1.73 → 2.43 ms, p99 8.7 → 23.6 ms on a 2-core machine where nginx,
the server, Postgres and the simulator share the cores; the proxies used 12.5 s more CPU
over 75 s for encrypting both ends. Server-side ping latency is unchanged.

---

## 15. Several servers (`src/core/cluster/shard_map.h`, `src/server/cluster.*`)

**Goal.** Run N nodes that together act as one system. Each node owns part of the city.
Postgres and Redis are shared.

**Who owns what: rendezvous hashing on H3 cells.** The map is cut into H3 res-6
hexagons (~36 km², edge ~3.7 km). For each cell, every node computes
`score = hash(cell, node)`, and the highest score owns the cell.
- No coordination: every node, and any client, computes the same answer from the cell
  and the node list.
- Adding a node moves only the cells the new node now wins, about 1/N of them. The test
  checks that a point only ever moves *to* the new node. With `hash % N`, almost
  everything would move.
- The shard cells are coarser than the res-7 matching and surge zones, so a zone never
  straddles two nodes (the config refuses resolution > 7).

**Riders.** `POST /v1/quotes` and `/v1/trips` must reach the owner of the pickup (it
holds the drivers there, the surge for that zone, and will match the trip).
- A node that gets one for another area answers **307 Temporary Redirect** with the
  owner's URL. 307 (not 302) means the client repeats the same POST with the same body.
- `GET /v1/cluster/owner?lat=&lng=` lets a smart client route directly. The simulator
  does that, using the same `ShardMap` code.
- Booking checks the quote's pickup in the database first (one indexed lookup), so a
  trip can only be created on its owner.

**Drivers.** They connect to the owner of where they are.
- A **free** driver who drives into another node's area gets
  `{"type":"handoff","node":k,"url":…}`, is taken out of this node's map (IDLE →
  OFFLINE, removed from the geo index), and reconnects to node k.
- A driver **on a trip** stays with the trip's node until it ends, even if the ride
  crosses into another area. After `release_driver`, the next ping re-checks ownership.
- On connect, a node asks Postgres whether the driver has an active trip that another
  node owns (e.g. they reconnected to the wrong node after a crash). If so it hands them
  over. Until that answer arrives the driver stays OFFLINE, so nobody can match them.

**Pushes to riders on any node: Redis pub/sub.** A rider's socket may be on node 2
while the trip is on node 0.
- Each node records `HSET ul:rider_node <rider> <node>` when a rider connects, and
  removes it on disconnect only if it still points to itself (a small Lua script, so a
  quick reconnect elsewhere isn't erased).
- The trip's node sends locally if it can; otherwise it looks up the rider's node and
  `PUBLISH`es to `ul:node:<k>`. Every node subscribes to its own channel and relays the
  message to the socket.
- Live car positions (1 per second per trip) use a 5-second cache of that lookup. Trip
  state changes always look it up fresh.

**Trips and recovery.** `trips.node_id` records the owner. A restarted node recovers
only its own trips (`WHERE node_id = $self`). Cancelling another node's trip redirects
there.

**Why this is still safe if routing goes wrong.** Every decision that matters is
re-checked by the database: `one_active_trip_per_driver` refuses a second active trip
for one driver no matter which node tried, and optimistic transitions
(`WHERE state = $from`) serialise state changes.

**Measured** (2 nodes, 1,500 drivers, 15 trips/s): same matches and pickup distance as one
node (685 vs 665 matched, 218 vs 217 m), 105 driver handoffs, 5,755 pushes relayed, 0 double
bookings, invariants clean. `kill -9` of node 1 for 15 s: node 0 kept booking (184 trips);
node 1 recovered its 47 active trips in 84 ms and all finished. The 2-core machine can't show
throughput scaling.

**Known costs.**
- **Borders:** a trip near a border only sees its own node's drivers, even if a closer
  one is just across the line.
- **Failover:** if a node dies, its area can't book until it restarts (other areas are
  unaffected). Real systems add a lease per shard (etcd/ZooKeeper) so a standby node
  takes over.
- **Static membership:** the node list is in the config. Changing it means restarting
  nodes.

---

## 16. Web apps and real routes (`web/`, `RoadGraph::route`)

**What's there.** Three static pages served by the same server, no build step:
`rider.html`, `driver.html` and the operations map, sharing `web/app/common.js` and
`app.css`. The street map is Leaflet with OpenStreetMap data drawn by CARTO.

**The driver app is a real driver client.** It opens the same `/ws/driver` socket as a
phone, sends the same 32-byte binary GPS pings once a second (`DataView`,
little-endian), and answers offers with the same JSON commands. Nothing in the server
knows it's a browser. That's why the end-to-end browser test exercises the real
protocol, not a mock.

**Routes that follow the streets.** The first road graph kept only intersections, so a
route drawn between them would cut corners through buildings on every curve. The
graph file (format v2) now also stores each road's shape: the OSM points between two
intersections, per directed edge (reversed for the opposite direction).
`RoadGraph::route(from, to)` is a forward Dijkstra from the start with a parent-edge
array, stopping when the destination is settled, then walks back and emits every shape
point. `GET /v1/route` returns that line. Measured: simulated cars stay a median 1.4 m
from the road geometry (99%: 3.2 m), and routes never more than 4.4 m.
- The apps snap pickups and destinations to the street the route starts and ends on,
  so a pin dropped on a rooftop moves to the curb.
- Simulated cars (`--roads`) drive the same routes, including idle cruising, so the
  operations map shows traffic moving along streets.
- Without a road graph, the apps fall back to dashed straight lines and say so.

**Tokens in the browser.** The apps use the dev login, keep the access token in memory
(and in sessionStorage, so a reload keeps you signed in and two tabs can be two
different users), and refresh it a minute before it expires. A WebSocket can't send
headers, so it uses `?token=`, and reconnects after each refresh. Production would move
the refresh token into an `HttpOnly` cookie (see §13).

**Testing it.** `tests/browser/e2e.mjs` drives two Chrome tabs with Puppeteer: the rider
books, the driver accepts, drives to the pickup and the destination at 10× speed, and
both screens are checked at every step. Three things broke the first runs, all test
harness issues rather than app bugs: Chrome freezes background tabs, ignores simulated
mouse clicks on tabs that aren't in front, and pauses `requestAnimationFrame` there. One
real bug it found: the rider app read the trip's ID as `id`, but the API returns
`trip_id`, so the rider never saw updates.

### 16.1 The React version (`frontend/`)

The same two apps, rebuilt in React 18 + TypeScript with Vite. The plain pages stay as the
zero-build option; `npm run build` writes the React app into `web/react/`, which the C++ server
serves as static files (`/app`). The browser test runs the same ride against both versions.

| File | What it does |
|---|---|
| `src/lib/auth.ts` | `Auth` class: dev sign-in, token refresh a minute before expiry, `api()` that retries once after a 401, WebSocket URL. Exposed to React with **`useSyncExternalStore`**. |
| `src/lib/geo.ts` | Pure functions: distance, `fetchRoute`, `PathMover` (drive along a route), `encodePing` (the 32-byte GPS frame), formatting. Unit-tested with Vitest. |
| `src/lib/hooks.ts` | `useLatest` and `useInterval`: timers and socket handlers that always see the current state. |
| `src/components/Map.tsx` | `useLeafletMap`, plus `<Marker>` and `<RoutePath>`: components that render nothing and keep one Leaflet layer in sync with their props. |
| `src/components/Panel.tsx` | The floating panel, sign-in form, speed picker. |
| `src/pages/Rider.tsx`, `Driver.tsx` | The two apps: screen state, map clicks, the WebSocket. |
| `src/main.tsx` | Hash routes `#/rider`, `#/driver`. |

**Design choices worth explaining:**
- **Leaflet stays imperative, wrapped in components.** React doesn't render the map; one effect
  creates it. `<Marker at={car} glide />` adds a Leaflet marker on mount, moves it when `at`
  changes, removes it on unmount. The pages then *describe* the map from state. (react-leaflet
  does the same; doing it by hand is ~100 lines and one dependency fewer.)
- **Stale closures.** A WebSocket's `onmessage` is set once, but must see the latest trip and
  pickup. Recreating the socket on every render would drop it constantly. So the handler is
  read through a ref that always points at the latest function (`useLatest`), and the socket
  effect depends only on `[online, token, reconnects]`.
- **Reconnect after a token refresh for free.** The socket effect depends on the token. When
  `Auth` refreshes it, `useSyncExternalStore` re-renders, React closes the old socket in the
  effect's cleanup and opens a new one with the new token.
- **What goes in state and what doesn't.** The car's position is state (the marker and screen
  depend on it). The `PathMover` and the ping sequence number are refs: they change every
  second and nothing renders from them directly.
- **Refresh is shared.** Refresh tokens work once (the server rotates them and treats reuse as
  theft), so two requests that both get a 401 share one refresh call instead of logging the user
  out.
- **Uncontrolled inputs** for the sign-in ID: the value is read when you press the button.
- **Hash routes** (`#/rider`), so the server serves one `index.html` and needs no fallback rule.
- **StrictMode** is on: in development React runs every effect twice, which proves each
  cleanup really closes its socket, timer and map layer.

**Results:** the full browser ride (book, offer, accept, drive, arrive, start, end) passes against
the React apps with no page errors; 6 Vitest unit tests; the production bundle is 97 KB gzipped
(React + Leaflet + the app).

---

## 13. Weaknesses an interviewer will probe (and honest answers)

| They ask | Answer |
|---|---|
| "Where does it break?" | Not reached on a laptop: 100,000 pings/s (10,000 drivers at 10 Hz) with 0 dropped. The first thing to degrade is booking tail latency (p99 4.9 → 18 ms), because pings and API requests share Drogon's 4 IO threads. Fix: separate thread pools, or more IO threads. |
| "Is it distributed?" | Yes: N nodes, each owning H3 cells by rendezvous hashing, with driver handoff and pub/sub push relay (§15). Missing: automatic failover (needs a lease per shard), cross-border candidate sharing, measured throughput scaling (only 2 cores here). |
| "Authentication?" | 15-min JWTs, rotating refresh tokens with reuse detection, revocation enforced cluster-wide in < 2 s, TLS via nginx. Missing: asymmetric keys (RS256/EdDSA) for other services, rate limiting, TLS inside the app process. |
| "Why io_uring for 1 write/second?" | It demonstrates the technique; at this rate `pwrite` is equivalent. It pays off with many concurrent writes. |
| "Why EBR for one table?" | It's the general mechanism; `atomic<shared_ptr>` would also do here. |
| "Is matching optimal?" | Greedy (the default) isn't. Batch mode is optimal *for one 2 s window* on straight-line distance (Hungarian, checked against brute force), not across windows and not on road ETA. Under scarce supply it cut pickup distance 34%; with plenty of drivers only 3%, so greedy stays the default. |
| "ETA?" | Road travel time on an OpenStreetMap graph, free-flow speeds (no traffic, no turn costs). Matching uses it: −31% pickup drive time. |
| "Did you test contention?" | Unit tests prove the CAS with 8 threads. Live contention stayed low on the 2-core test machine; report your laptop's `reservation_conflicts`. |
| "Anything still unexplained?" | Yes: after a crash, ~200 simulated drivers reconnect twice (the trip is resumed again). It's harmless (every trip finishes), but the simulator's reconnect logic has a race not yet diagnosed. |
| "Is the front end production-ready?" | No: it's a demo client. The dev login hands out tokens to anyone, the refresh token sits in sessionStorage instead of an HttpOnly cookie, and there's no payment or rating flow. The driver app is a faithful protocol client, though. |
| "Who wrote it?" | Be honest that you built it with an AI assistant, then show that you understand every decision. That's what this document is for. |

---

## 14. Likely interview questions (short answers)

1. **How do you prevent a driver from getting two trips?** A CAS from IDLE to
   RESERVED (one winner), plus an ownership token so only one party releases, plus a
   partial unique index in Postgres. It's verified by tests, invariant SQL and the
   crash test.
2. **Why is the geo index in memory?** Positions are hot (thousands/s) and
   short-lived (stale in a second). The database is for durable facts.
3. **Why shard by driver?** One writer per driver means a lock-free position update
   and in-order pings.
4. **What is a seqlock, and when does it fail?** One writer bumps a counter
   odd/even; readers retry if it changed. It needs a single writer, and readers can
   spin under constant writes.
5. **What happens when a shard falls behind?** The bounded queue fills and new pings
   are dropped and counted (load shedding). The next ping replaces the lost one.
6. **What's a lost wake-up, and how did you avoid it?** §7.3: park, fence, re-check
   on both sides, plus the safety net.
7. **Optimistic vs pessimistic locking?** We use `WHERE state = from`, because
   conflicts are rare: no held locks and no deadlocks.
8. **How is booking idempotent?** A unique idempotency key with
   `ON CONFLICT DO NOTHING`, an in-memory cache as a fast path, and the race between
   two retries handled.
9. **What happens on crash?** Postgres is the truth. Recovery rebuilds driver states
   and re-queues requested trips; driver connections are refused until it's ready.
   Measured under 250 ms.
10. **Why integer cents?** Floating-point rounding error compounds; integers are exact.
11. **Why EWMA and hysteresis on surge?** Smooth, stable prices: no jumps, no flicker.
12. **What do `acquire` and `release` mean?** Writes before a release are visible to a
    thread that acquire-reads the same atomic. Used in the queue cells and driver state.
13. **Why does the queue put the cursors on different cache lines?** To avoid false
    sharing: producers and consumers would otherwise bounce one cache line between cores.
14. **What does io_uring buy you over pwrite?** Asynchronous submission and completion
    with many I/Os in flight from one thread, plus batched fsync.
15. **Why keyframes in the trace format?** Delta chains spread corruption; keyframes
    bound the damage to 16 blocks.
16. **How would you scale to 10 cities?** Region sharding, cross-node pub/sub, a
    Postgres per region or Citus, and Redis cluster.
17. **What did your tests catch?** Shutdown use-after-free (ASan), stuck trips after a
    crash (chaos test), offer-before-completion ordering (simulator), a terminate on
    coroutine exception (reading Drogon's source), and the SQLSTATE classification.
18. **Hardest bug?** Message ordering in event-driven matching: correct state, wrong
    order on the wire. Fixed by notifying before re-matching.
19. **What would you do next?** Shard failover with leases, live traffic speeds on the
    road graph, a per-zone batch switch driven by predicted pickup time, and measuring
    cluster throughput on real multi-core machines.
20. **What dominated ping latency, and how did you find it?** A 200 µs idle nap in the
    shard threads. The flame graph showed the polling burned most of the CPU in the kernel.
    Replacing it with spin-then-futex sleep cut ping p50 from 135 µs to 23 µs and idle CPU 10×.
    Now the kernel network path (one syscall per WebSocket frame) is the biggest cost.
21. **How does a driver app recover after a server restart?** It reconnects (refused
    until recovery finishes), receives `welcome` with its trip and the trip's exact step,
    and continues from there. Duplicate commands are rejected by the state machine and
    ignored by the app.
22. **Explain the Hungarian algorithm in one minute.** Keep a "price" per trip and
    per driver so that cost − prices ≥ 0 everywhere, and equals 0 on chosen pairs.
    Add trips one by one; for each, grow an augmenting path over zero-slack pairs,
    and when stuck, shift prices by the smallest slack so a new pair becomes tight.
    O(n²·m). Prices are a certificate: they prove no other assignment is cheaper.
23. **Why not run the Hungarian algorithm on the whole city?** O(n³) on thousands
    of trips is too slow for a 2 s window. Trips that share no candidate drivers are
    independent, so union-find splits them into small components; huge ones fall
    back to greedy.
24. **How does the server know who is calling?** A signed JWT; identity is never
    taken from the body. Verified in a fixed order: shape, `alg` must be HS256,
    constant-time signature check, then claims (issuer, role, subject, expiry).
25. **How do you log out a JWT?** You can't un-sign it, so: short access tokens (15 min),
    rotating refresh tokens stored hashed (reuse = theft, revoke the session), and a
    revocation list by jti or by user, held in memory (copy-on-write snapshot) and synced
    from Redis every second. Live sockets are closed when their token is revoked.
26. **Why one Dijkstra from the pickup over reversed edges?** We want driver → pickup times
    for 16 drivers. Searching backwards from the pickup answers all 16 in one search,
    and stops once they're all settled.
27. **Why rendezvous hashing for shards?** Every node and client computes the owner with
    no coordination, and adding a node moves only ~1/N of the cells (to the new node).
28. **What happens to a rider whose socket is on a different node than their trip?** The
    trip's node looks up the rider's node in Redis and publishes to that node's channel;
    that node writes to the socket.
29. **Why did you put TLS in nginx?** The Ubuntu Drogon build has no TLS backend, and
    terminating TLS at a proxy is normal in production. The app then binds to loopback
    only, and the server refuses to start if a config asks it for HTTPS it can't provide.
30. **How do your routes avoid going through buildings?** The road graph stores each
    road's real shape between intersections (from OpenStreetMap), and routes are built
    by Dijkstra over the graph, then expanded to every shape point. Measured: cars stay
    within ~3 m of the road geometry.
31. **Why does the driver web app use binary WebSocket frames?** It's the same protocol
    as the phones: 32-byte pings (seq, lat, lng, timestamp), parsed with `memcpy` on the
    server. The browser builds them with a `DataView`.
32. **In React, how does a WebSocket handler see the current state without reconnecting on
    every render?** The socket is created in an effect that depends only on the token and the
    online flag; its handler calls a ref that always holds the latest function (`useLatest`).
    Depending on the handler itself would close and reopen the socket on every render.
33. **Why wrap Leaflet instead of rendering the map with React?** Leaflet owns its DOM and is
    fast at moving thousands of points; React re-rendering it would fight it. Components like
    `<Marker>` render nothing and sync one layer in effects (create on mount, update on prop
    change, remove on unmount), so the page code stays declarative.
