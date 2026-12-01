#!/usr/bin/env bash
# ==============================================================================
# irisOS - Pinned lwIP TCP/IP Stack Fetch Script
# ==============================================================================
# Fetches lwIP (STABLE-2_2_0_RELEASE) into vendor/lwip/ for the Ring 3
# microkernel TCP/IP network stack server (iris_netstack).
#
# Primary Mirror:    https://github.com/lwip-tcpip/lwip.git
# Upstream Fallback: https://git.savannah.nongnu.org/git/lwip.git
# License:           BSD 3-Clause (Zone 1 Permissive)
# ==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
TARGET_DIR="${REPO_ROOT}/vendor/lwip"

PRIMARY_URL="https://github.com/lwip-tcpip/lwip.git"
FALLBACK_URL="https://git.savannah.nongnu.org/git/lwip.git"
PINNED_TAG="STABLE-2_2_0_RELEASE"

# Support --clean flag to force re-fetch
if [[ "${1:-}" == "--clean" ]]; then
    echo "==> Cleaning existing lwip tree in ${TARGET_DIR}..."
    if [[ -d "${TARGET_DIR}" ]]; then
        find "${TARGET_DIR}" -mindepth 1 -maxdepth 1 ! -name ".gitkeep" -exec rm -rf {} +
    fi
fi

echo "==> irisOS: Checking lwIP sources in ${TARGET_DIR}..."

if [[ -f "${TARGET_DIR}/src/include/lwip/init.h" && -f "${TARGET_DIR}/src/core/init.c" ]]; then
    echo "==> lwIP source tree already present."
    exit 0
fi

TEMP_DIR="$(mktemp -d /tmp/iris_lwip_fetch.XXXXXX)"
cleanup() {
    rm -rf "${TEMP_DIR}"
}
trap cleanup EXIT

echo "==> Fetching lwIP (${PINNED_TAG})..."

CLONED=0
echo "--> Trying primary mirror: ${PRIMARY_URL}..."
if git clone --depth 1 -b "${PINNED_TAG}" "${PRIMARY_URL}" "${TEMP_DIR}/lwip" 2>/dev/null; then
    echo "    [OK] Successfully cloned lwIP (${PINNED_TAG}) from primary GitHub mirror."
    CLONED=1
else
    echo "    [WARN] Primary mirror failed. Trying upstream fallback: ${FALLBACK_URL}..."
    if git clone --depth 1 -b "${PINNED_TAG}" "${FALLBACK_URL}" "${TEMP_DIR}/lwip"; then
        echo "    [OK] Successfully cloned lwIP (${PINNED_TAG}) from upstream fallback."
        CLONED=1
    fi
fi

if [[ "${CLONED}" -ne 1 ]]; then
    echo "ERROR: Failed to fetch lwIP from both primary mirror and upstream fallback." >&2
    exit 1
fi

rm -rf "${TEMP_DIR}/lwip/.git"
mkdir -p "${TARGET_DIR}"
cp -R "${TEMP_DIR}/lwip/." "${TARGET_DIR}/"

echo "==> lwIP (${PINNED_TAG}) fetch complete."
