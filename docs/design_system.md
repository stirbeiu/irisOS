# irisOS Design System — Light Metro

## 1. Philosophy: Content Before Chrome
irisOS adopts a **Light Metro** visual language grounded in **KISS** and **content before chrome**:
- **Typography is the interface.** Hierarchy comes from scale, weight, and whitespace—never from boxes, bevels, or drop shadows.
- **Flat, honest surfaces.** Crisp 1px hairlines separate regions; no fake glass blur, no gradients, no rounded pill bloat.
- **Zero fake UI.** Every icon, badge, and control on screen must reflect live system state and perform a real action.

---

## 2. Design Tokens (`<ui/theme.h>`)

### 2.1 Color Palette (Light Metro)
| Token | Hex (ARGB) | Usage |
| :--- | :--- | :--- |
| `UI_COLOR_BG_CANVAS` | `0xFFFFFFFF` | Primary window & document background |
| `UI_COLOR_BG_SURFACE` | `0xFFF5F6F8` | Secondary panels, taskbar, sidebars, subtle cards |
| `UI_COLOR_BG_HOVER` | `0xFFE8EBEF` | Hover state for flat interactive rows & icon buttons |
| `UI_COLOR_BG_ACTIVE` | `0xFFDCE2E8` | Pressed / selected item fill |
| `UI_COLOR_BORDER` | `0xFFD4D9E0` | Crisp 1px structural hairline border |
| `UI_COLOR_BORDER_FOCUS` | `0xFF0067C0` | Focused window border & active input underline |
| `UI_COLOR_TEXT_PRIMARY` | `0xFF111318` | Primary body copy, titles, active labels |
| `UI_COLOR_TEXT_SECONDARY` | `0xFF525A66` | Subtitles, metadata, inactive captions |
| `UI_COLOR_TEXT_MUTED` | `0xFF8A93A0` | Disabled labels, placeholders, timestamps |
| `UI_COLOR_ACCENT` | `0xFF0067C0` | Single primary Metro accent (Cobalt Blue) |
| `UI_COLOR_ACCENT_TEXT` | `0xFFFFFFFF` | Text/icons rendered on `UI_COLOR_ACCENT` |
| `UI_COLOR_DANGER` | `0xFFC42B1C` | Destructive actions (Force Quit, Delete, Panic strip) |
| `UI_COLOR_SUCCESS` | `0xFF0F7B0F` | Connected / healthy live status |
| `UI_COLOR_WARNING` | `0xFFC86A00` | Low-memory & attention indicators |
| `UI_COLOR_TERM_BG` | `0xFF121418` | Dark canvas reserved strictly for Terminal |
| `UI_COLOR_TERM_FG` | `0xFFE8ECF2` | Terminal primary text |

### 2.2 Typography Scale
All fonts are bundled in `/System/Resources/Fonts/` (SIL OFL 1.1 / Apache 2.0):

| Role | Font Family | Size | Variable Weight (`wght`) | Header Token (`<ui/theme.h>`) |
| :--- | :--- | :--- | :--- | :--- |
| **Display / Hero Title** | **Open Sans (Variable)** | `32–56px` | Light (`300`) | `UI_FONT_PATH_SANS` + `UI_FONT_WEIGHT_LIGHT` |
| **Section / Sign-In Header** | **Open Sans (Variable)** | `24–28px` | Light (`300`) | `UI_FONT_PATH_SANS` + `UI_FONT_WEIGHT_LIGHT` |
| **Body / UI Control** | **Open Sans (Variable)** | `13px` | Light (`300`) / Regular (`400`) | `UI_FONT_PATH_SANS` / `UI_FONT_PATH_SANS_ITALIC` |
| **Emphasis / Clock** | **Open Sans (Variable)** | `12–13px` | SemiBold (`600`) | `UI_FONT_PATH_SANS` + `UI_FONT_WEIGHT_SEMIBOLD` |
| **Code / Terminal / Paths** | **Source Code Pro (Variable)** | `13px` | Regular (`400`) / Bold (`700`) | `UI_FONT_PATH_MONO` / `UI_FONT_PATH_MONO_ITALIC` |
| **System Icons** | **Material Icons** | `16–24px` | Regular | `UI_FONT_PATH_ICONS` |

### 2.3 Spacing & Geometry (8px Grid)
| Token | Value | Usage |
| :--- | :--- | :--- |
| `UI_GRID_UNIT` | `8px` | Base spacing quantum (`4px` half-step allowed for micro-gaps) |
| `UI_PAD_COMPACT` | `8px` | Dense controls, list rows, toolbar buttons |
| `UI_PAD_DEFAULT` | `16px` | Standard panel & dialog padding |
| `UI_PAD_SECTION` | `24px` | Separation between major layout groups |
| `UI_BORDER_PX` | `1px` | Structural borders & window frames |
| `UI_RADIUS_NONE` | `0px` | Sharp Metro geometry (windows, panels, buttons, inputs) |
| `UI_TITLEBAR_H` | `32px` | Minimal content-first window title bar |
| `UI_TASKBAR_H` | `44px` | Standalone `shell` bottom taskbar height |

---

## 3. Components
- **Window Chrome:** `1px` flat border (`UI_COLOR_BORDER_FOCUS` when active, `UI_COLOR_BORDER` inactive), `32px` flat white/surface title bar, left-aligned `Fira Sans` title, minimal right-aligned Material Icons (`minimize`, `crop_square`, `close`)—no traffic-light circles or glossy gradients.
- **Taskbar (`shell`):** Standalone `44px` flat `UI_COLOR_BG_SURFACE` bar with `1px` top hairline. Left: launcher trigger; Center: active/pinned apps with `2px` bottom accent bar when running; Right: live Network icon, Clock/Date.
- **Buttons:** Flat sharp rectangles (`0px` radius), `32px` height, `16px` horizontal padding. Primary uses `UI_COLOR_ACCENT` fill; secondary uses `UI_COLOR_BG_SURFACE` + `1px` `UI_COLOR_BORDER`.
- **Dialogs & Transitions:** Flat `UI_COLOR_BG_CANVAS` surface, `Instrument Serif` headline (`24px`), plain-English `Fira Sans` body copy (never raw error codes), sharp primary/secondary actions.

---

## 4. Do / Don't Guidelines

| Do | Don't |
| :--- | :--- |
| Use **Open Sans Variable** (`UI_FONT_WEIGHT_LIGHT` / `300` primary) for headings, UI copy, menus, and dialogs. | Don't mix arbitrary third-party fonts or fall back to raw 8×8 bitmap text in polished UI. |
| Use **Source Code Pro Variable** for terminal output, file paths, and monospace data. | Don't use proportional sans fonts for terminal grids or tabular numeric counters. |
| Separate content with **8px/16px/24px whitespace** and crisp **1px flat borders** (`0px` radius). | Don't add drop shadows, blur effects, glass gradients, or `12px` rounded pills. |
| Use **Material Icons** at crisp `16px`, `18px`, or `24px` grid sizes. | Don't draw ad-hoc pixel-art icons or mix different icon packs. |
| Pull the active user's **unified Cosmo accent color** via `ui_theme_get_accent()` (`<home>/.theme.conf`). | Don't hardcode a rainbow of per-app accent colors on the taskbar or Start tiles. |
| Show **only real, live indicators** backed by actual services (`netd`, RTC, `init`). | Don't add fake Bluetooth, Battery, Volume, or placeholder app entries. |
| Write **plain-English messages** in every error, OOM, and system dialog. | Don't expose raw `-24`, `ZX_ERR_*`, or cryptic hex codes to the user. |
| Keep chrome minimal so **user content fills ≥90%** of every window. | Don't waste vertical space on nested toolbars, banners, or decorative headers. |

---

## 5. Acknowledgements & Licensing

- **Bootswatch Cosmo** by Thomas Park ([bootswatch.com/cosmo](https://bootswatch.com/cosmo/), [github.com/thomaspark/bootswatch](https://github.com/thomaspark/bootswatch/tree/v5/dist/cosmo)) — **MIT License**. irisOS's `libui` Metro color palette (`UI_COSMO_*` accent swatches, `#FFFFFF` / `#F8F9FA` / `#222222` / `#DEE2E6` surfaces), `0px` sharp geometry, and flat button/badge/progress bar styling are adapted from Bootswatch Cosmo.
- **Open Sans** & **Source Code Pro** — **SIL Open Font License 1.1 (OFL-1.1)**.
- **Material Icons** — **Apache License 2.0**.
