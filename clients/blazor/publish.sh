#!/usr/bin/env bash
# builds the C# app and copies it to web/blazor/ (open http://localhost:8080/blazor/index.html)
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
