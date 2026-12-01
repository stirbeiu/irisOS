/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libui/include/ui/theme.h
 * Purpose: 1:1 C design tokens mirroring docs/design_system.md (Light Metro).
 *
 * Licensing: MIT License. Permissive Zone 1 SDK header.
 */

#ifndef UI_THEME_H_
#define UI_THEME_H_

#include <stdint.h>

/* ==============================================================================
 * Color Palette — Light Metro (ARGB 0xAARRGGBB)
 * ============================================================================== */

#define UI_COLOR_BG_CANVAS       0xFFFFFFFFu /* Primary window & document background */
#define UI_COLOR_BG_SURFACE      0xFFF5F6F8u /* Secondary panels, taskbar, sidebars */
#define UI_COLOR_BG_HOVER        0xFFE8EBEFu /* Hover state for flat rows & buttons */
#define UI_COLOR_BG_ACTIVE       0xFFDCE2E8u /* Pressed / selected fill */

#define UI_COLOR_BORDER          0xFFD4D9E0u /* Crisp 1px structural hairline */
#define UI_COLOR_BORDER_FOCUS    0xFF0067C0u /* Focused window & input accent border */

#define UI_COLOR_TEXT_PRIMARY    0xFF111318u /* Primary copy, titles, active labels */
#define UI_COLOR_TEXT_SECONDARY  0xFF525A66u /* Subtitles, metadata, inactive captions */
#define UI_COLOR_TEXT_MUTED      0xFF8A93A0u /* Disabled labels, placeholders */

#define UI_COLOR_ACCENT          0xFF0067C0u /* Primary Metro Cobalt accent */
#define UI_COLOR_ACCENT_HOVER    0xFF005A9Eu /* Accent hover state */
#define UI_COLOR_ACCENT_TEXT     0xFFFFFFFFu /* Foreground on accent fill */

#define UI_COLOR_DANGER          0xFFC42B1Cu /* Force Quit, Delete, Panic accent */
#define UI_COLOR_SUCCESS         0xFF0F7B0Fu /* Live connected / healthy status */
#define UI_COLOR_WARNING         0xFFC86A00u /* Low memory & attention alerts */

#define UI_COLOR_TERM_BG         0xFF121418u /* Dark canvas reserved for Terminal */
#define UI_COLOR_TERM_FG         0xFFE8ECF2u /* Terminal primary text */

#define UI_COLOR_CURTAIN_DIM     0xB8000000u /* Semi-transparent panic/transition dim */
#define UI_COLOR_PANIC_BG        0xFF0A0A0Eu /* Solid dark center box for fatal panic */

/* ==============================================================================
 * System Typography Scale & Asset Paths (Single Source of Truth)
 * Apps pull system fonts and icons from here unless they bundle custom assets.
 * ============================================================================== */

#define UI_FONT_DIR                     "/System/Resources/Fonts"

#define UI_FONT_PATH_DISPLAY            UI_FONT_DIR "/InstrumentSerif-Regular.ttf"
#define UI_FONT_PATH_DISPLAY_ITALIC     UI_FONT_DIR "/InstrumentSerif-Italic.ttf"
#define UI_FONT_PATH_SANS               UI_FONT_DIR "/FiraSans-Regular.ttf"
#define UI_FONT_PATH_SANS_ITALIC        UI_FONT_DIR "/FiraSans-Italic.ttf"
#define UI_FONT_PATH_SANS_BOLD          UI_FONT_DIR "/FiraSans-SemiBold.ttf"
#define UI_FONT_PATH_SANS_BOLD_ITALIC   UI_FONT_DIR "/FiraSans-SemiBoldItalic.ttf"
#define UI_FONT_PATH_CONDENSED          UI_FONT_DIR "/FiraSansCondensed-Medium.ttf"
#define UI_FONT_PATH_CONDENSED_ITALIC   UI_FONT_DIR "/FiraSansCondensed-MediumItalic.ttf"
#define UI_FONT_PATH_MONO               UI_FONT_DIR "/FiraMono-Regular.ttf"
#define UI_FONT_PATH_MONO_BOLD          UI_FONT_DIR "/FiraMono-Bold.ttf"
#define UI_FONT_PATH_ICONS              UI_FONT_DIR "/MaterialIcons-Regular.ttf"

#define UI_FONT_SIZE_DISPLAY     32u /* Instrument Serif hero/launcher titles */
#define UI_FONT_SIZE_HEADING     24u /* Instrument Serif dialog/section headers */
#define UI_FONT_SIZE_SUBHEAD     15u /* Fira Sans SemiBold window/panel titles */
#define UI_FONT_SIZE_BODY        13u /* Fira Sans Regular body & controls */
#define UI_FONT_SIZE_CAPTION     12u /* Fira Sans Condensed dense tray/tabs */
#define UI_FONT_SIZE_MONO        13u /* Fira Mono terminal & paths */

/* ==============================================================================
 * Spacing & Geometry (8px Metro Grid, Sharp 0px Radius)
 * ============================================================================== */

#define UI_GRID_UNIT             8u
#define UI_PAD_MICRO             4u
#define UI_PAD_COMPACT           8u
#define UI_PAD_DEFAULT           16u
#define UI_PAD_SECTION           24u

#define UI_BORDER_PX             1u
#define UI_RADIUS_NONE           0u
#define UI_TITLEBAR_H            32u
#define UI_TASKBAR_H             44u
#define UI_BUTTON_H              32u
#define UI_ACCENT_BAR_H          2u

#endif /* UI_THEME_H_ */
