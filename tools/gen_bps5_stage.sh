#!/usr/bin/env bash
# Builds the Web section's BrowserPS5 stager payload (helpers/bps5_stage.c)
# into assets/bps5/stage.elf, next to the files it copies. Runs in the
# ps5-dev container (package-app.sh calls it). Nothing to do when
# tools/fetch_browserps5.py has not been run (no assets/bps5).
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=projects/evoplayer/assets/bps5
[[ -d "${OUT}" ]] || { echo "  -- no ${OUT}: the Web section's browser is left out (tools/fetch_browserps5.py)"; exit 0; }
SDK="${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}"
"${SDK}/bin/prospero-clang" -O2 -Wall -Werror -o "${OUT}/stage.elf" projects/evoplayer/helpers/bps5_stage.c
echo "  ok bps5 stager payload: $(wc -c < "${OUT}/stage.elf") bytes -> ${OUT}/stage.elf"
