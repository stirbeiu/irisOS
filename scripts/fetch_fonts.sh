#!/usr/bin/env bash
# ==============================================================================
# irisOS - Variable Typography & Material Icons Fetch Script
# ==============================================================================
# Downloads permissive SIL OFL-1.1 variable fonts (Open Sans, Source Code Pro)
# and Apache-2.0 Material Icons into resources/fonts/.
# ==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
FONTS_DIR="${REPO_ROOT}/resources/fonts"

mkdir -p "${FONTS_DIR}"

OPEN_SANS_VAR_URL="https://raw.githubusercontent.com/google/fonts/main/ofl/opensans/OpenSans%5Bwdth%2Cwght%5D.ttf"
OPEN_SANS_IT_VAR_URL="https://raw.githubusercontent.com/google/fonts/main/ofl/opensans/OpenSans-Italic%5Bwdth%2Cwght%5D.ttf"
SOURCE_CODE_VAR_URL="https://raw.githubusercontent.com/google/fonts/main/ofl/sourcecodepro/SourceCodePro%5Bwght%5D.ttf"
SOURCE_CODE_IT_VAR_URL="https://raw.githubusercontent.com/google/fonts/main/ofl/sourcecodepro/SourceCodePro-Italic%5Bwght%5D.ttf"
MATERIAL_ICONS_URL="https://raw.githubusercontent.com/google/material-design-icons/master/font/MaterialIcons-Regular.ttf"

if [[ "${1:-}" == "--clean" ]]; then
    rm -f "${FONTS_DIR}"/*.ttf "${FONTS_DIR}"/*.otf
fi

fetch_font() {
    local name="$1"
    local url="$2"
    if [[ ! -f "${FONTS_DIR}/${name}" ]]; then
        echo "==> Downloading ${name}..."
        curl -fsSL -o "${FONTS_DIR}/${name}" "${url}"
    fi
}

fetch_font "OpenSans-Variable.ttf"            "${OPEN_SANS_VAR_URL}"
fetch_font "OpenSans-Italic-Variable.ttf"     "${OPEN_SANS_IT_VAR_URL}"
fetch_font "SourceCodePro-Variable.ttf"       "${SOURCE_CODE_VAR_URL}"
fetch_font "SourceCodePro-Italic-Variable.ttf" "${SOURCE_CODE_IT_VAR_URL}"
fetch_font "MaterialIcons-Regular.ttf"        "${MATERIAL_ICONS_URL}"

echo "==> Variable font assets ready in ${FONTS_DIR}."
