#!/usr/bin/env bash
# ==============================================================================
# irisOS - Typography & Material Icons Fetch Script
# ==============================================================================
# Downloads permissive SIL OFL-1.1 fonts (Mozilla Fira Sans, Fira Sans Condensed,
# Fira Mono, Instrument Serif) and Apache-2.0 Material Icons into resources/fonts/.
# ==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
FONTS_DIR="${REPO_ROOT}/resources/fonts"

mkdir -p "${FONTS_DIR}"

FIRA_SANS_REG_URL="https://raw.githubusercontent.com/google/fonts/main/ofl/firasans/FiraSans-Regular.ttf"
FIRA_SANS_IT_URL="https://raw.githubusercontent.com/google/fonts/main/ofl/firasans/FiraSans-Italic.ttf"
FIRA_SANS_BOLD_URL="https://raw.githubusercontent.com/google/fonts/main/ofl/firasans/FiraSans-SemiBold.ttf"
FIRA_SANS_BOLD_IT_URL="https://raw.githubusercontent.com/google/fonts/main/ofl/firasans/FiraSans-SemiBoldItalic.ttf"
FIRA_COND_MED_URL="https://raw.githubusercontent.com/google/fonts/main/ofl/firasanscondensed/FiraSansCondensed-Medium.ttf"
FIRA_COND_MED_IT_URL="https://raw.githubusercontent.com/google/fonts/main/ofl/firasanscondensed/FiraSansCondensed-MediumItalic.ttf"
FIRA_MONO_REG_URL="https://raw.githubusercontent.com/google/fonts/main/ofl/firamono/FiraMono-Regular.ttf"
FIRA_MONO_BOLD_URL="https://raw.githubusercontent.com/google/fonts/main/ofl/firamono/FiraMono-Bold.ttf"
INSTRUMENT_SERIF_REG_URL="https://raw.githubusercontent.com/google/fonts/main/ofl/instrumentserif/InstrumentSerif-Regular.ttf"
INSTRUMENT_SERIF_IT_URL="https://raw.githubusercontent.com/google/fonts/main/ofl/instrumentserif/InstrumentSerif-Italic.ttf"
MATERIAL_ICONS_URL="https://raw.githubusercontent.com/google/material-design-icons/master/font/MaterialIcons-Regular.ttf"

if [[ "${1:-}" == "--clean" ]]; then
    rm -f "${FONTS_DIR}"/*.ttf
fi

fetch_font() {
    local name="$1"
    local url="$2"
    if [[ ! -f "${FONTS_DIR}/${name}" ]]; then
        echo "==> Downloading ${name}..."
        curl -fsSL -o "${FONTS_DIR}/${name}" "${url}"
    fi
}

fetch_font "FiraSans-Regular.ttf"                 "${FIRA_SANS_REG_URL}"
fetch_font "FiraSans-Italic.ttf"                  "${FIRA_SANS_IT_URL}"
fetch_font "FiraSans-SemiBold.ttf"                "${FIRA_SANS_BOLD_URL}"
fetch_font "FiraSans-SemiBoldItalic.ttf"          "${FIRA_SANS_BOLD_IT_URL}"
fetch_font "FiraSansCondensed-Medium.ttf"         "${FIRA_COND_MED_URL}"
fetch_font "FiraSansCondensed-MediumItalic.ttf"   "${FIRA_COND_MED_IT_URL}"
fetch_font "FiraMono-Regular.ttf"                 "${FIRA_MONO_REG_URL}"
fetch_font "FiraMono-Bold.ttf"                    "${FIRA_MONO_BOLD_URL}"
fetch_font "InstrumentSerif-Regular.ttf"          "${INSTRUMENT_SERIF_REG_URL}"
fetch_font "InstrumentSerif-Italic.ttf"           "${INSTRUMENT_SERIF_IT_URL}"
fetch_font "MaterialIcons-Regular.ttf"            "${MATERIAL_ICONS_URL}"

echo "==> Light Metro font assets ready in ${FONTS_DIR}."
