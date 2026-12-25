#!/usr/bin/env bash
# Builds the C# apps and copies them to web/blazor/, where uberlite_server serves them
# at http://localhost:8080/blazor/index.html. Run from anywhere.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"          # the project root folder
out="$here/.publish"
dest="$root/web/blazor"

dotnet publish "$here/src/UberLite.Blazor/UberLite.Blazor.csproj" -c Release -o "$out" --nologo

rm -rf "$dest"
mkdir -p "$dest"
cp -r "$out/wwwroot/." "$dest/"
echo "Copied to $dest"
echo "Open http://localhost:8080/blazor/index.html (server running with the Blazor file types in config.json)"
