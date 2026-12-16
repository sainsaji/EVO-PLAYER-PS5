#!/usr/bin/env bash
# =============================================================================
# scripts/setup-pkgkit.sh - fetch ps5-pkgkit into .deps/ and print a runner path.
#
# ps5-pkgkit (github.com/BlackBearRevived/ps5-pkgkit, GPL-3.0-or-later) builds a
# fake-signed PS5 package (.pkg) from the app folder in pure Python; no Sony
# tooling. It is what ProsperoLight's CI uses for its PPSA99002.pkg. The wheel
# is pinned by version AND sha256 (from the release's SHA256SUMS.txt) and
# installed with --no-index --no-deps into an isolated venv: the runtime uses
# only the standard library. Needs Python 3.11 or newer.
#
# Used by scripts/package-app.sh --pkg. Prints the runner path on stdout;
# everything else goes to stderr.
# =============================================================================
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VERSION="0.3.0"
WHEEL="ps5_pkgkit-${VERSION}-py3-none-any.whl"
SHA256="71e087cb516503c3c47d255d7be665dfa4f9c858c8f47d78ad41b41f08c49759"
URL="https://github.com/BlackBearRevived/ps5-pkgkit/releases/download/v${VERSION}/${WHEEL}"
DIR="${ROOT}/.deps/ps5-pkgkit"

for cmd in curl python3 sha256sum; do
    command -v "$cmd" >/dev/null || { echo "missing required command: $cmd" >&2; exit 2; }
done
python3 -c 'import sys; sys.exit(0 if sys.version_info >= (3, 11) else 1)' \
    || { echo "ps5-pkgkit needs Python 3.11 or newer" >&2; exit 2; }

mkdir -p "${DIR}"
if [[ ! -f "${DIR}/${WHEEL}" ]] || ! echo "${SHA256}  ${DIR}/${WHEEL}" | sha256sum -c --status; then
    rm -f -- "${DIR}/${WHEEL}"
    curl -fsSL --retry 3 -o "${DIR}/${WHEEL}.part" "${URL}" >&2
    echo "${SHA256}  ${DIR}/${WHEEL}.part" | sha256sum -c --status \
        || { rm -f -- "${DIR}/${WHEEL}.part"; echo "ps5-pkgkit wheel sha256 mismatch" >&2; exit 2; }
    mv -- "${DIR}/${WHEEL}.part" "${DIR}/${WHEEL}"
fi

VENV="${DIR}/.venv-linux"
PY="${VENV}/bin/python"
STAMP="${VENV}/.evo-version"
if [[ ! -x "${PY}" ]]; then
    rm -rf -- "${VENV}"
    python3 -m venv "${VENV}" || { echo "python3-venv is required" >&2; exit 2; }
fi
if [[ ! -f "${STAMP}" || "$(<"${STAMP}")" != "${VERSION}" ]]; then
    "${PY}" -m pip install --disable-pip-version-check --quiet --no-index --no-deps \
        --force-reinstall "${DIR}/${WHEEL}" >&2
    printf '%s\n' "${VERSION}" > "${STAMP}"
fi

RUNNER="${DIR}/.pkgkit-run"
printf '#!/bin/sh\nexec "%s" -m ps5_pkgkit "$@"\n' "${PY}" > "${RUNNER}"
chmod +x "${RUNNER}"
"${RUNNER}" --version >/dev/null

printf '%s\n' "${RUNNER}"
