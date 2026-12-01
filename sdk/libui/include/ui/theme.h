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
 * Color Palette — Bootswatch Cosmo Metro (MIT, ARGB 0xAARRGGBB)
 * Sharp 0px radius, crisp 1px borders, clean light canvas + user accent color.
 * ============================================================================== */

#define UI_COLOR_BG_CANVAS       0xFFFFFFFFu /* Primary window & document background */
#define UI_COLOR_BG_SURFACE      0xFFF8F9FAu /* Cosmo light surface (panels, sidebars) */
#define UI_COLOR_BG_HOVER        0xFFE9ECEFu /* Hover state for flat rows & buttons */
#define UI_COLOR_BG_ACTIVE       0xFFDEE2E6u /* Pressed / selected fill */

#define UI_COLOR_BORDER          0xFFDEE2E6u /* Crisp 1px Cosmo structural hairline */
#define UI_COLOR_BORDER_FOCUS    0xFF2780E3u /* Default focused window & input border */

#define UI_COLOR_TEXT_PRIMARY    0xFF222222u /* Primary copy, titles, active labels */
#define UI_COLOR_TEXT_SECONDARY  0xFF55595Cu /* Subtitles, metadata, inactive captions */
#define UI_COLOR_TEXT_MUTED      0xFF868E96u /* Disabled labels, placeholders */

/* Bootswatch Cosmo Metro Accent Swatches */
#define UI_COSMO_BLUE            0xFF2780E3u /* Cosmo Primary Blue (default accent) */
#define UI_COSMO_TEAL            0xFF008272u /* Metro Teal */
#define UI_COSMO_GREEN           0xFF3FB618u /* Cosmo Success Green */
#define UI_COSMO_PURPLE          0xFF9954BBu /* Cosmo Info Purple */
#define UI_COSMO_ORANGE          0xFFFF7518u /* Cosmo Warning Orange */
#define UI_COSMO_RED             0xFFFF0039u /* Cosmo Danger Crimson */
#define UI_COSMO_SLATE           0xFF373A3Cu /* Cosmo Dark Slate */

#define UI_COLOR_ACCENT          UI_COSMO_BLUE /* Default Cosmo Primary accent */
#define UI_COLOR_ACCENT_HOVER    0xFF1D6BC2u   /* Default accent hover state */
#define UI_COLOR_ACCENT_TEXT     0xFFFFFFFFu   /* Foreground on accent fill */

#define UI_COLOR_DANGER          0xFFFF0039u /* Cosmo Danger (Force Quit, Delete, Shut down) */
#define UI_COLOR_SUCCESS         0xFF3FB618u /* Cosmo Success (Connected / Healthy) */
#define UI_COLOR_WARNING         0xFFFF7518u /* Cosmo Warning (Low memory & alerts) */
#define UI_COLOR_INFO            0xFF9954BBu /* Cosmo Info */
#define UI_COLOR_DARK            0xFF222222u /* Cosmo Dark bar / chrome */

#define UI_COLOR_TERM_BG         0xFF121418u /* Dark canvas reserved for Terminal */
#define UI_COLOR_TERM_FG         0xFFE8ECF2u /* Terminal primary text */

#define UI_COLOR_CURTAIN_DIM     0xB8000000u /* Semi-transparent panic/transition dim */
#define UI_COLOR_PANIC_BG        0xFF0A0A0Eu /* Solid dark center box for fatal panic */

/* ==============================================================================
 * System Variable Typography & Asset Paths (Single Source of Truth)
 * Apps pull Open Sans (variable wght 300..800), Source Code Pro (variable wght
 * 200..900), and Material Icons from here unless they bundle custom assets.
 * ============================================================================== */

#define UI_FONT_DIR                     "/System/Resources/Fonts"

#define UI_FONT_PATH_SANS               UI_FONT_DIR "/OpenSans-Variable.ttf"
#define UI_FONT_PATH_SANS_ITALIC        UI_FONT_DIR "/OpenSans-Italic-Variable.ttf"
#define UI_FONT_PATH_MONO               UI_FONT_DIR "/SourceCodePro-Variable.ttf"
#define UI_FONT_PATH_MONO_ITALIC        UI_FONT_DIR "/SourceCodePro-Italic-Variable.ttf"
#define UI_FONT_PATH_ICONS              UI_FONT_DIR "/MaterialIcons-Regular.ttf"

/* Variable Font Weight Axis (wght) Tokens — Light (300) is primary Metro weight */
#define UI_FONT_WEIGHT_LIGHT            300u
#define UI_FONT_WEIGHT_REGULAR          400u
#define UI_FONT_WEIGHT_MEDIUM           500u
#define UI_FONT_WEIGHT_SEMIBOLD         600u
#define UI_FONT_WEIGHT_BOLD             700u

#define UI_FONT_SIZE_DISPLAY            32u /* Open Sans Light hero/transition titles */
#define UI_FONT_SIZE_HEADING            24u /* Open Sans Light dialog/section headers */
#define UI_FONT_SIZE_SUBHEAD            15u /* Open Sans Light/Regular panel titles */
#define UI_FONT_SIZE_BODY               13u /* Open Sans Light body & controls */
#define UI_FONT_SIZE_CAPTION            12u /* Open Sans Regular/SemiBold tray & labels */
#define UI_FONT_SIZE_MONO               13u /* Source Code Pro terminal & paths */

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
