#!/usr/bin/env bash
# irisOS - Fetch upstream TinyCC (Zone 2 standalone C compiler + assembler + linker)
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TINYCC_DIR="${ROOT_DIR}/vendor/tinycc"

echo "==> irisOS: Checking TinyCC sources in ${TINYCC_DIR}..."
if [[ -f "${TINYCC_DIR}/tcc.c" ]]; then
    echo "==> TinyCC source tree already present."
    exit 0
fi

mkdir -p "$(dirname "${TINYCC_DIR}")"
git clone --depth 1 --branch mob https://github.com/TinyCC/tinycc.git "${TINYCC_DIR}"
echo "==> TinyCC source tree fetched cleanly."
