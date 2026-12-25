#!/usr/bin/env bash
# adds or replaces a rectangular service area: name min_lat min_lng max_lat max_lng
set -euo pipefail
[[ $# -eq 5 ]] || { echo "usage: $0 name min_lat min_lng max_lat max_lng" >&2; exit 2; }
name=$1; a=$2; b=$3; c=$4; d=$5
PGPASSWORD=${PGPASSWORD:-uberlite} psql -h 127.0.0.1 -U uberlite -d uberlite -v ON_ERROR_STOP=1 -q -c "
  INSERT INTO service_areas (name, area) VALUES ('$name',
    ST_MakeEnvelope($b, $a, $d, $c, 4326)::geography)
  ON CONFLICT (name) DO UPDATE SET area = EXCLUDED.area;"
echo "service area '$name' = lat $a..$c, lng $b..$d"
