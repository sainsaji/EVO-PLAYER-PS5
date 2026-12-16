#!/bin/bash
# tools/build_rec_probe.sh - build the screen-recording probe payload as
# output/rec_probe.elf. Not embedded in EVO: send it to elfldr (:9021) with EVO
# closed; it logs to /data/evo_rec_probe.log.
# Runs inside the container (docker compose run --rm ps5-dev ./tools/build_rec_probe.sh).
set -euo pipefail
cd "$(dirname "$0")/.."
SDK="${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}"
mkdir -p output
"${SDK}/bin/prospero-clang" -O2 -Wall -Werror \
    -o output/rec_probe.elf projects/evoplayer/helpers/rec_probe.c -lpthread
echo "  ok rec probe payload: $(wc -c < output/rec_probe.elf) bytes -> output/rec_probe.elf"
