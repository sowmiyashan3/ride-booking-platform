-- which node owns each trip, a restarted node only recovers its own trips
ALTER TABLE trips ADD COLUMN IF NOT EXISTS node_id SMALLINT NOT NULL DEFAULT 0;
CREATE INDEX IF NOT EXISTS trips_active_by_node ON trips (node_id)
    WHERE state IN ('REQUESTED', 'MATCHED', 'DRIVER_ARRIVED', 'IN_PROGRESS');
