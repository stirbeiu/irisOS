/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libui/include/ui/ui.h
 * Purpose: Native Wayland Modern UI Toolkit (libui) — double-buffered wl_shm
 *          windows, Open Sans / Source Code Pro variable typography, Material
 *          Icons, ui_image blitting, and press-hold-release hit testing.
 *
 * Licensing: MIT License. Permissive Zone 1 SDK header.
 */

#ifndef UI_UI_H_
#define UI_UI_H_

#include <ui/theme.h>
#include <ui/image.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ui_window ui_window_t;

typedef struct ui_callbacks {
    void (*on_draw)(ui_window_t* win, void* user);
    void (*on_pointer)(ui_window_t* win, int32_t x, int32_t y, bool pressed, bool released, void* user);
    void (*on_key)(ui_window_t* win, uint32_t keycode, bool pressed, uint32_t mods, char ch, void* user);
    void (*on_tick)(ui_window_t* win, void* user);
    bool (*on_close)(ui_window_t* win, void* user);
} ui_callbacks_t;

/* Window capability flags (matches WL_WIN_CAP_*) */
#define UI_WIN_RESIZABLE         (1u << 0)
#define UI_WIN_MINIMIZABLE       (1u << 1)
#define UI_WIN_MAXIMIZABLE       (1u << 2)
#define UI_WIN_CLOSABLE          (1u << 3)
#define UI_WIN_ALL               (UI_WIN_RESIZABLE | UI_WIN_MINIMIZABLE | UI_WIN_MAXIMIZABLE | UI_WIN_CLOSABLE)

/* Cursor shapes (matches WL_CURSOR_*) */
#define UI_CURSOR_ARROW          0u
#define UI_CURSOR_HAND           1u
#define UI_CURSOR_RESIZE_EW      2u
#define UI_CURSOR_RESIZE_NS      3u
#define UI_CURSOR_RESIZE_NWSE    4u
#define UI_CURSOR_RESIZE_NESW    5u
#define UI_CURSOR_IBEAM          6u
#define UI_CURSOR_WAIT           7u

/**
 * @brief Connect to Wayland display and create a double-buffered xdg_toplevel window.
 */
ui_window_t* ui_window_create(const char* title, uint32_t width, uint32_t height);

/**
 * @brief Declare window capabilities (resizable, minimizable, maximizable, closable).
 */
void ui_window_set_caps(ui_window_t* win, uint32_t caps);

/**
 * @brief Declare stable application identifier (e.g. "files", "settings", "sysmon") for taskbar grouping.
 */
void ui_window_set_app_id(ui_window_t* win, const char* app_id);

/**
 * @brief Set the cursor shape displayed when hovering over this window.
 */
void ui_window_set_cursor(ui_window_t* win, uint32_t cursor_shape);

/**
 * @brief Destroy window, unmap SHM buffer, and disconnect Wayland display.
 */
void ui_window_destroy(ui_window_t* win);

/**
 * @brief Request the event loop to exit cleanly.
 */
void ui_window_quit(ui_window_t* win);

/**
 * @brief Mark window dirty so it re-renders on the next cycle.
 */
void ui_window_invalidate(ui_window_t* win);

uint32_t ui_window_width(const ui_window_t* win);
uint32_t ui_window_height(const ui_window_t* win);

/* Flat Modern UI drawing primitives (write into double-buffered backbuffer) */
void ui_draw_rect(ui_window_t* win, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t argb);
void ui_draw_rect_alpha(ui_window_t* win, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t argb);
void ui_draw_border(ui_window_t* win, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t argb);
void ui_draw_line(ui_window_t* win, int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t argb);
void ui_draw_text(ui_window_t* win, int32_t x, int32_t y, uint32_t px_size,
                  uint32_t weight, bool italic, bool mono, const char* text, uint32_t argb);
int32_t ui_measure_text(ui_window_t* win, uint32_t px_size, uint32_t weight,
                        bool italic, bool mono, const char* text);
void ui_draw_icon(ui_window_t* win, int32_t x, int32_t y, uint32_t px_size,
                  uint32_t codepoint, uint32_t argb);
void ui_draw_image(ui_window_t* win, int32_t x, int32_t y, const ui_image_t* img);
void ui_draw_tooltip(ui_window_t* win, int32_t anchor_x, int32_t anchor_y, const char* text);

/* Bootswatch Cosmo Metro Widgets */
void ui_draw_button(ui_window_t* win, int32_t x, int32_t y, uint32_t w, uint32_t h,
                    const char* label, uint32_t bg, uint32_t fg, bool hovered, bool pressed);
void ui_draw_progress_bar(ui_window_t* win, int32_t x, int32_t y, uint32_t w, uint32_t h,
                          uint32_t pct, uint32_t fill_col);
void ui_draw_badge(ui_window_t* win, int32_t x, int32_t y, const char* text,
                   uint32_t bg, uint32_t fg);

/* Per-User Dynamic Theme & Accent API (stored in <user.home_dir>/.theme.conf) */
uint32_t ui_theme_darken(uint32_t argb, uint32_t pct);
uint32_t ui_theme_get_accent(void);
uint32_t ui_theme_get_accent_hover(void);
uint32_t ui_theme_get_accent_active(void);
bool     ui_theme_refresh(void);
bool     ui_theme_set_accent(uint32_t argb);
const char* ui_theme_user_home(void);

/**
 * @brief Run the blocking Wayland poll() event loop until ui_window_quit() or disconnect.
 */
int ui_window_run(ui_window_t* win, const ui_callbacks_t* cb, void* user, int tick_ms);

#ifdef __cplusplus
}
#endif

#endif /* UI_UI_H_ */
