-- Multi-node: which server owns each trip (see src/server/cluster.h).
-- A restarted node recovers only its own trips; a node asked about another
-- node's trip redirects to the owner.
ALTER TABLE trips ADD COLUMN IF NOT EXISTS node_id SMALLINT NOT NULL DEFAULT 0;
CREATE INDEX IF NOT EXISTS trips_active_by_node ON trips (node_id)
    WHERE state IN ('REQUESTED', 'MATCHED', 'DRIVER_ARRIVED', 'IN_PROGRESS');
