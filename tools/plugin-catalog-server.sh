#!/usr/bin/env bash
# Serve a local plugin catalog for the Marketplace (#400), from a checkout of
# sainsaji/evo-plugins, without publishing anything. Runs on the HOST (not in
# the container): the console must reach this PC over the LAN.
#
#   ./tools/plugin-catalog-server.sh [--repo ../evo-plugins] [--host <lan ip>] [--port 8098]
#
# It copies the repo's plugins/ and tools/ to output/catalog-server/, builds
# the zips and index.json there with URLs pointing at http://<host>:<port>/,
# and serves that folder. The checkout itself is never written.
#
# Point EVO at it: put one line in /data/evoplayer/plugins/.market.conf
#   url=http://<host>:<port>/index.json
# (output/test-plugins/push.py --file <local> /data/evoplayer/plugins/.market.conf).
# Delete that file to go back to the public catalog.
set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)/evo-plugins"
HOST=""
PORT=8098
while [[ $# -gt 0 ]]; do
    case "$1" in
        --repo) REPO="$2"; shift 2 ;;
        --host) HOST="$2"; shift 2 ;;
        --port) PORT="$2"; shift 2 ;;
        *) echo "usage: $0 [--repo DIR] [--host IP] [--port N]" >&2; exit 2 ;;
    esac
done
[[ -d "$REPO/plugins" ]] || { echo "no plugins/ in $REPO" >&2; exit 1; }
if [[ -z "$HOST" ]]; then
    # the first private 192.168.x.x address (Windows ipconfig, else ip/hostname)
    HOST="$( (ipconfig 2>/dev/null || ip -4 addr 2>/dev/null || hostname -I 2>/dev/null) \
             | grep -aoE '192\.168\.[0-9]+\.[0-9]+' | grep -v '\.255$' | head -1 || true)"
fi
[[ -n "$HOST" ]] || { echo "could not find a LAN address; pass --host" >&2; exit 1; }

OUT="$(cd "$(dirname "$0")/.." && pwd)/output/catalog-server"
rm -rf "$OUT"
mkdir -p "$OUT"
cp -r "$REPO/plugins" "$REPO/tools" "$OUT/"
PY="$(command -v python3 || command -v python)"
( cd "$OUT" && ZIP_BASE="http://$HOST:$PORT/dist" ICON_BASE="http://$HOST:$PORT/plugins" \
    "$PY" tools/build_index.py )
echo
echo "catalog: http://$HOST:$PORT/index.json"
echo "on the console: url=http://$HOST:$PORT/index.json in /data/evoplayer/plugins/.market.conf"
exec "$PY" -m http.server "$PORT" --bind 0.0.0.0 --directory "$OUT"
