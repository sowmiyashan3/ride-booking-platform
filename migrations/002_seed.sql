-- Seed data: 100k riders, 100k drivers and a Dallas–Fort Worth service area.
INSERT INTO riders (id, name)
SELECT g, 'rider_' || g FROM generate_series(1, 100000) g
ON CONFLICT (id) DO NOTHING;

INSERT INTO drivers (id, name, vehicle)
SELECT g, 'driver_' || g, (ARRAY['sedan', 'suv', 'xl'])[1 + g % 3] FROM generate_series(1, 100000) g
ON CONFLICT (id) DO NOTHING;

-- Rough box around Dallas–Fort Worth (lng lat order in WKT).
INSERT INTO service_areas (name, area) VALUES (
    'dfw',
    ST_GeogFromText('POLYGON((-97.55 32.45, -96.45 32.45, -96.45 33.25, -97.55 33.25, -97.55 32.45))')
) ON CONFLICT (name) DO NOTHING;
