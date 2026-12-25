-- Uber-lite schema. PostgreSQL 14+ with PostGIS 3.
CREATE EXTENSION IF NOT EXISTS postgis;
CREATE EXTENSION IF NOT EXISTS pgcrypto;  -- gen_random_uuid() on PG < 13

CREATE TABLE IF NOT EXISTS riders (
    id          BIGINT PRIMARY KEY,
    name        TEXT NOT NULL,
    created_at  TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE TABLE IF NOT EXISTS drivers (
    id          BIGINT PRIMARY KEY,
    name        TEXT NOT NULL,
    vehicle     TEXT NOT NULL DEFAULT 'sedan',
    rating      NUMERIC(3, 2) NOT NULL DEFAULT 5.00,
    created_at  TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- Where we operate. Quotes outside every polygon are refused (ST_Covers).
CREATE TABLE IF NOT EXISTS service_areas (
    id    SERIAL PRIMARY KEY,
    name  TEXT NOT NULL UNIQUE,
    area  GEOGRAPHY(POLYGON, 4326) NOT NULL
);
CREATE INDEX IF NOT EXISTS service_areas_gix ON service_areas USING GIST (area);

-- A price promise: valid until expires_at; a trip must reference one.
CREATE TABLE IF NOT EXISTS fare_quotes (
    id             UUID PRIMARY KEY DEFAULT gen_random_uuid(),
    rider_id       BIGINT NOT NULL REFERENCES riders(id),
    pickup         GEOGRAPHY(POINT, 4326) NOT NULL,
    dropoff        GEOGRAPHY(POINT, 4326) NOT NULL,
    distance_m     INT NOT NULL,
    duration_s     INT NOT NULL,
    fare_cents     BIGINT NOT NULL CHECK (fare_cents > 0),   -- money as integer cents
    surge_x100     INT NOT NULL CHECK (surge_x100 >= 100),   -- 150 = 1.5x
    surge_version  BIGINT NOT NULL,                          -- which surge snapshot priced it
    created_at     TIMESTAMPTZ NOT NULL DEFAULT now(),
    expires_at     TIMESTAMPTZ NOT NULL
);
CREATE INDEX IF NOT EXISTS fare_quotes_expires_idx ON fare_quotes (expires_at);

CREATE TABLE IF NOT EXISTS trips (
    id               BIGSERIAL PRIMARY KEY,
    rider_id         BIGINT NOT NULL REFERENCES riders(id),
    driver_id        BIGINT REFERENCES drivers(id),
    state            TEXT NOT NULL CHECK (state IN ('REQUESTED', 'MATCHED', 'DRIVER_ARRIVED', 'IN_PROGRESS',
                                                     'COMPLETED', 'CANCELLED', 'EXPIRED')),
    version          INT NOT NULL DEFAULT 1,          -- optimistic concurrency + event sequence
    pickup           GEOGRAPHY(POINT, 4326) NOT NULL,
    dropoff          GEOGRAPHY(POINT, 4326) NOT NULL,
    quote_id         UUID NOT NULL REFERENCES fare_quotes(id),
    fare_cents       BIGINT NOT NULL,
    surge_x100       INT NOT NULL,
    idempotency_key  TEXT NOT NULL UNIQUE,            -- retried POSTs return the same trip
    created_at       TIMESTAMPTZ NOT NULL DEFAULT now(),
    updated_at       TIMESTAMPTZ NOT NULL DEFAULT now(),
    matched_at       TIMESTAMPTZ,
    started_at       TIMESTAMPTZ,
    ended_at         TIMESTAMPTZ,
    CHECK (state IN ('REQUESTED', 'EXPIRED') OR driver_id IS NOT NULL OR state = 'CANCELLED')
);

-- Defense in depth: even if application code had a bug, the database refuses to
-- give a driver two active trips, or a rider two open requests.
CREATE UNIQUE INDEX IF NOT EXISTS one_active_trip_per_driver
    ON trips (driver_id) WHERE state IN ('MATCHED', 'DRIVER_ARRIVED', 'IN_PROGRESS');
CREATE UNIQUE INDEX IF NOT EXISTS one_active_trip_per_rider
    ON trips (rider_id) WHERE state IN ('REQUESTED', 'MATCHED', 'DRIVER_ARRIVED', 'IN_PROGRESS');

CREATE INDEX IF NOT EXISTS trips_active_idx ON trips (state)
    WHERE state IN ('REQUESTED', 'MATCHED', 'DRIVER_ARRIVED', 'IN_PROGRESS');
CREATE INDEX IF NOT EXISTS trips_pickup_gix ON trips USING GIST (pickup);
CREATE INDEX IF NOT EXISTS trips_rider_idx ON trips (rider_id, created_at DESC);

-- Append-only audit log of every state change (event sourcing / outbox).
-- seq = trips.version after the change, so (trip_id, seq) is unique and ordered.
CREATE TABLE IF NOT EXISTS trip_events (
    trip_id     BIGINT NOT NULL REFERENCES trips(id),
    seq         INT NOT NULL,
    from_state  TEXT,
    to_state    TEXT NOT NULL,
    actor       TEXT NOT NULL CHECK (actor IN ('rider', 'driver', 'system')),
    payload     JSONB NOT NULL DEFAULT '{}',
    created_at  TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (trip_id, seq)
);
