-- Correctness invariants. Every query should return 0 rows / 0.
-- Run:  psql -h 127.0.0.1 -U uberlite -d uberlite -f scripts/check_invariants.sql
\pset footer off
\echo '1. drivers with more than one active trip (double booking):'
SELECT driver_id, count(*) FROM trips
WHERE state IN ('MATCHED', 'DRIVER_ARRIVED', 'IN_PROGRESS')
GROUP BY driver_id HAVING count(*) > 1;

\echo '2. riders with more than one open trip:'
SELECT rider_id, count(*) FROM trips
WHERE state IN ('REQUESTED', 'MATCHED', 'DRIVER_ARRIVED', 'IN_PROGRESS')
GROUP BY rider_id HAVING count(*) > 1;

\echo '3. trips whose audit log has gaps (events must be seq 1..version):'
SELECT t.id, t.version, count(e.seq) AS events, max(e.seq) AS max_seq
FROM trips t LEFT JOIN trip_events e ON e.trip_id = t.id
GROUP BY t.id, t.version
HAVING count(e.seq) <> t.version OR max(e.seq) <> t.version;

\echo '4. trips whose state differs from their last audit event:'
SELECT t.id, t.state, e.to_state FROM trips t
JOIN LATERAL (SELECT to_state FROM trip_events WHERE trip_id = t.id ORDER BY seq DESC LIMIT 1) e ON true
WHERE e.to_state <> t.state;

\echo '5. COMPLETED trips missing timestamps or a driver:'
SELECT id FROM trips
WHERE state = 'COMPLETED' AND (driver_id IS NULL OR matched_at IS NULL OR started_at IS NULL OR ended_at IS NULL);

\echo '6. illegal transitions in the audit log:'
SELECT trip_id, seq, from_state, to_state, actor FROM trip_events
WHERE (from_state, to_state) NOT IN (
    ('REQUESTED', 'MATCHED'), ('REQUESTED', 'CANCELLED'), ('REQUESTED', 'EXPIRED'),
    ('MATCHED', 'DRIVER_ARRIVED'), ('MATCHED', 'CANCELLED'),
    ('DRIVER_ARRIVED', 'IN_PROGRESS'), ('DRIVER_ARRIVED', 'CANCELLED'),
    ('IN_PROGRESS', 'COMPLETED'), ('IN_PROGRESS', 'CANCELLED'))
  AND from_state IS NOT NULL;

\echo '7. trips stuck in a non-final state for more than 3 minutes:'
SELECT id, state, now() - updated_at AS stuck_for FROM trips
WHERE state IN ('REQUESTED', 'MATCHED', 'DRIVER_ARRIVED', 'IN_PROGRESS')
  AND updated_at < now() - interval '3 minutes';

\echo 'summary:'
SELECT state, count(*) FROM trips GROUP BY state ORDER BY state;
