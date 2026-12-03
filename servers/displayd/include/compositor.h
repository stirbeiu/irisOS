/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: servers/displayd/include/compositor.h
 * Purpose: Shared definitions, structures, and function declarations for displayd.
 *
 * Licensing: MIT License. Permissive Zone 1 / Ring 3 system server.
 */

#ifndef IRIS_COMPOSITOR_H
#define IRIS_COMPOSITOR_H

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>

#include <zircon/types.h>
#include <zircon/process.h>
#include <zircon/processargs.h>
#include <zircon/syscalls.h>
#include <zircon/time.h>

#include <pixman.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include <iris/ipc.h>
#include <iris/channel.h>
#include <iris/init.h>
#include <iris/pci.h>
#include <iris/log.h>
#include <ui/theme.h>
#include <ui/image.h>
#include <wayland-server.h>
#include <servers/drivers/pci/pci.h>
#include <servers/drivers/virtio_input/include/virtio_input.h>

#ifndef ZX_MSEC
#define ZX_MSEC(n) ((zx_duration_t)(n) * 1000000ULL)
#endif

#define COMP_PAGE_SIZE          4096ULL
#define COMP_PAGE_MASK          (~(COMP_PAGE_SIZE - 1ULL))
#define MAX_INPUT_DEVS          4
#define CURSOR_SPRITE_W         24
#define CURSOR_SPRITE_H         24
#define CURSOR_HOTSPOT_X        2
#define CURSOR_HOTSPOT_Y        2

/* Window frame & taskbar constants (single source of truth from <ui/theme.h>) */
#define IRIS_WIN_BORDER_PX      ((int32_t)UI_BORDER_PX)
#define IRIS_WIN_TITLEBAR_H     ((int32_t)UI_TITLEBAR_H)
#define IRIS_TOPBAR_H           0
#define IRIS_TASKBAR_H          ((int32_t)UI_TASKBAR_H)

/* Wallpaper & Brand Asset Paths */
#define WALLPAPER_PATH            "/System/Resources/wallpaper.png"
#define EYE_LIGHT_SVG_PATH        "/System/Resources/eye_light.svg"
#define EYE_DARK_SVG_PATH         "/System/Resources/eye_dark.svg"

typedef enum {
    FONT_FAMILY_SANS  = 0,
    FONT_FAMILY_MONO  = 1,
    FONT_FAMILY_COUNT = 2
} font_family_t;

typedef enum {
    FONT_WEIGHT_THIN       = 100,
    FONT_WEIGHT_EXTRALIGHT = 200,
    FONT_WEIGHT_LIGHT      = 300,
    FONT_WEIGHT_REGULAR    = 400,
    FONT_WEIGHT_MEDIUM     = 500,
    FONT_WEIGHT_SEMIBOLD   = 600,
    FONT_WEIGHT_BOLD       = 700,
    FONT_WEIGHT_EXTRABOLD  = 800,
    FONT_WEIGHT_BLACK      = 900
} font_weight_t;

typedef enum {
    FONT_STYLE_REGULAR    = 0,
    FONT_STYLE_BOLD       = 1,
    FONT_STYLE_ITALIC     = 2,
    FONT_STYLE_THIN       = 3,
    FONT_STYLE_LIGHT      = 4,
    FONT_STYLE_MEDIUM     = 5,
    FONT_STYLE_SEMIBOLD   = 6,
    FONT_STYLE_EXTRABOLD  = 7,
    FONT_STYLE_BLACK      = 8,
    FONT_STYLE_COUNT      = 9
} font_style_t;

/* Material Icons (Google MaterialIcons-Regular.ttf) Codepoints */
#define MAT_ICON_VOLUME_UP        0xE050u
#define MAT_ICON_VOLUME_OFF       0xE04Fu
#define MAT_ICON_BLUETOOTH        0xE1A7u
#define MAT_ICON_DESKTOP_WINDOWS  0xE30Cu
#define MAT_ICON_WIFI             0xE63Eu
#define MAT_ICON_BATTERY_CHARGING 0xE1A3u
#define MAT_ICON_BATTERY_FULL     0xE1A4u
#define MAT_ICON_NOTIFICATIONS    0xE7F4u
#define MAT_ICON_EXPAND_LESS      0xE5CEu
#define MAT_ICON_CLOSE            0xE5CDu
#define MAT_ICON_CROP_SQUARE      0xE3C6u
#define MAT_ICON_FILTER_NONE      0xE3E0u
#define MAT_ICON_REMOVE           0xE15Bu
#define MAT_ICON_POWER            0xE8ACu
#define MAT_ICON_RESTART          0xE5D5u
#define MAT_ICON_BEDTIME          0xE51Cu
#define MAT_ICON_LOGOUT           0xE9BAu
#define MAT_ICON_SWITCH_ACCOUNT   0xE7FBu
#define MAT_ICON_TERMINAL         0xEB8Eu
#define MAT_ICON_FOLDER           0xE2C7u
#define MAT_ICON_INFO             0xE88Eu
#define MAT_ICON_MIC              0xE029u
#define MAT_ICON_VIDEOCAM         0xE04Bu
#define MAT_ICON_LOCATION_ON      0xE0C8u
#define MAT_ICON_PERSON           0xE7FDu
#define MAT_ICON_DELETE_SWEEP     0xE16Cu

/**
 * @brief Compositor Wayland window entry in Z-order (index 0 = bottom, g_num_windows - 1 = top).
 */
typedef struct comp_window {
    uint32_t        window_id;      /**< Unique window ID (> 0) */
    int32_t         x;              /**< Desktop X coordinate of outer window frame */
    int32_t         y;              /**< Desktop Y coordinate of outer window frame */
    uint32_t        client_w;       /**< Client surface width in pixels */
    uint32_t        client_h;       /**< Client surface height in pixels */
    bool            is_minimized;   /**< True when minimized to taskbar */
    bool            is_maximized;   /**< True when maximized to work area */
    int32_t         saved_x;        /**< Pre-maximize X coordinate */
    int32_t         saved_y;        /**< Pre-maximize Y coordinate */
    uint32_t        saved_w;        /**< Pre-maximize client width */
    uint32_t        saved_h;        /**< Pre-maximize client height */
    uint32_t        win_caps;       /**< WL_WIN_CAP_* */
    uint32_t        cursor_shape;   /**< Per-window client cursor shape (WL_CURSOR_*) */

    /* Metro window animation state */
    uint32_t        anim_kind;      /**< 0=none, 1=open, 2=close, 3=geom, 4=minimize */
    uint64_t        anim_start_ns;
    int32_t         anim_from_x;
    int32_t         anim_from_y;
    bool            pending_close;

    /* Unresponsive app ping/pong + fade overlay state */
    uint32_t        ping_serial;
    uint64_t        ping_sent_ns;
    uint64_t        last_pong_ns;
    bool            is_unresponsive;
    bool            unresp_dialog_shown;
    uint32_t        unresp_overlay_alpha; /* 0..130 animated dark client scrim */
    uint32_t        unresp_fade_from;
    uint32_t        unresp_fade_target;
    uint64_t        unresp_fade_start_ns;

    pixman_image_t* client_surface; /**< Pixman wrapper around Wayland SHM pool pixels */
    char            app_id[32];     /**< Stable app identifier (e.g. "terminal", "files") */
    char            title[64];      /**< Window title string */

    /* Wayland client identity */
    bool            is_wayland;
    int             wl_client_fd;
    uint32_t        wl_surface_id;
    uint32_t        session_id;     /**< Owning concurrent user session ID */
} comp_window_t;

typedef struct comp_dirty_rect {
    int32_t  x;
    int32_t  y;
    uint32_t w;
    uint32_t h;
} comp_dirty_rect_t;

/* Global Compositor State (defined in main.c) */
extern zx_handle_t       g_server_channel;
extern zx_handle_t       g_gpu_channel;
extern zx_handle_t       g_root_resource;
extern uint32_t          g_gpu_txid;

extern uint32_t          g_fb_width;
extern uint32_t          g_fb_height;
extern uint32_t          g_fb_pitch;
extern uint64_t          g_fb_size;
extern zx_handle_t       g_fb_vmo;
extern zx_vaddr_t        g_fb_vaddr;

extern uint32_t*         g_backbuf_pixels;
extern pixman_image_t*   g_backbuf_surface;
extern pixman_image_t*   g_scanout_surface;
extern pixman_image_t*   g_wallpaper_surface;

/* Software Cursor State & Drag/Resize Tracking */
extern uint32_t*         g_cursor_pixels;
extern pixman_image_t*   g_cursor_surface;
extern int32_t           g_cursor_x;
extern int32_t           g_cursor_y;
extern int32_t           g_last_cursor_x;
extern int32_t           g_last_cursor_y;
extern bool              g_cursor_visible;
extern bool              g_cursor_dirty;
extern bool              g_btn_left_down;
extern uint32_t          g_drag_window_id;
extern bool              g_drag_crash;
extern int32_t           g_drag_off_x;
extern int32_t           g_drag_off_y;

extern uint32_t          g_resize_window_id;
extern uint32_t          g_resize_edges;      /* bitmask: 1=L, 2=R, 4=T, 8=B */
extern int32_t           g_resize_start_mx;
extern int32_t           g_resize_start_my;
extern int32_t           g_resize_orig_x;
extern int32_t           g_resize_orig_y;
extern uint32_t          g_resize_orig_w;
extern uint32_t          g_resize_orig_h;
extern int32_t           g_resize_preview_x;
extern int32_t           g_resize_preview_y;
extern uint32_t          g_resize_preview_w;
extern uint32_t          g_resize_preview_h;

extern uint32_t          g_cursor_shape;
extern int32_t           g_cursor_hx;
extern int32_t           g_cursor_hy;
void compositor_set_cursor_shape(uint32_t shape);
bool compositor_tick_window_animations(void);

extern zx_handle_t       g_net_channel;

/* Modal Crash / Error / OOM / Unresponsive Dialog */
extern bool              g_crash_dialog_active;
extern bool              g_oom_dialog_active;
extern bool              g_unresp_dialog_active;
extern uint32_t          g_unresp_window_id;
extern comp_window_t     g_crash_win;
extern uint32_t*         g_crash_pixels;
extern pixman_image_t*   g_crash_surface;
extern char              g_crash_details[512];

/* VirtIO Input & UART Serial State */
extern virtio_input_dev_t g_input_devs[MAX_INPUT_DEVS];
extern size_t            g_num_input_devs;
extern volatile bool     g_shutdown;
extern volatile uint8_t  g_uart_lock;
extern char              g_uart_fifo[256];
extern uint32_t          g_uart_head;
extern uint32_t          g_uart_tail;
extern uint32_t          g_uart_count;

typedef struct wl_layer_entry {
    int             client_fd;
    uint32_t        surface_id;
    uint32_t        session_id;
    uint64_t        seq;
    int32_t         x;
    int32_t         y;
    uint32_t        w;
    uint32_t        h;
    uint32_t        layer;
    uint32_t        anchor;
    int32_t         exclusive_zone;
    pixman_image_t* surface;
} wl_layer_entry_t;

extern wl_server_t*      g_wl_server;
extern wl_layer_entry_t* g_wl_layers;
extern size_t            g_num_wl_layers;
extern uint32_t          g_active_session_id;

void wl_compositor_try_init(void);
bool wl_compositor_handle_pointer(int32_t mx, int32_t my, bool is_click, bool pressed);
bool wl_compositor_handle_right_click(int32_t mx, int32_t my, bool pressed);
void wl_compositor_send_window_pointer(comp_window_t* win, int32_t lx, int32_t ly, bool is_click, bool pressed);
void wl_compositor_send_window_leave(comp_window_t* win);
void wl_compositor_send_key_ex(comp_window_t* win, uint32_t keycode, uint32_t state, uint32_t mods, uint32_t ch);
void wl_compositor_ping_window(comp_window_t* win, bool force_now);
void wl_compositor_reset_pointer_state(void);

extern comp_window_t*    g_windows;
extern size_t            g_windows_cap;
extern size_t            g_num_windows;
extern uint32_t          g_next_window_id;

extern comp_dirty_rect_t g_dirty_rect;
extern comp_dirty_rect_t g_active_clip;
extern bool              g_dirty_active;
extern bool              g_boot_splash_active;
extern uint32_t          g_boot_stage;

/* font.c */
zx_status_t init_font_subsystem(void);
zx_status_t init_material_icons_from_memory(const uint8_t* ttf_bytes, size_t len);
zx_status_t init_ui_font_from_memory(const uint8_t* otf_bytes, size_t len);
zx_status_t init_display_font_from_memory(const uint8_t* ttf_bytes, size_t len);
void font_flush_glyph_cache(void);
void cleanup_font_subsystem(void);
void draw_string_8x8(uint32_t* pixels, uint32_t buf_w, uint32_t buf_h,
                     int32_t x, int32_t y, const char* str, uint32_t color);
void draw_text_ft(uint32_t* pixels, uint32_t buf_w, uint32_t buf_h,
                  int32_t x, int32_t y, uint32_t pixel_size,
                  const char* str, uint32_t argb_color);
void draw_text_ft_styled(uint32_t* pixels, uint32_t buf_w, uint32_t buf_h,
                         int32_t x, int32_t y, uint32_t pixel_size,
                         font_style_t style, const char* str, uint32_t argb_color);
void draw_text_ft_ex(uint32_t* pixels, uint32_t buf_w, uint32_t buf_h,
                     int32_t x, int32_t y, uint32_t pixel_size,
                     font_family_t family, uint16_t weight, bool italic,
                     const char* str, uint32_t argb_color);
int32_t measure_text_ft_ex(font_family_t family, uint16_t weight, bool italic,
                           uint32_t pixel_size, const char* str);
bool draw_material_icon(uint32_t* pixels, uint32_t buf_w, uint32_t buf_h,
                        int32_t x, int32_t y, uint32_t pixel_size,
                        uint32_t codepoint, uint32_t argb_color);

/* render.c */
pixman_color_t argb_to_pixman_color(uint32_t argb);
void fill_rect_pixman(pixman_image_t* dst, int32_t x, int32_t y,
                      uint32_t w, uint32_t h, uint32_t argb);
void fill_rect_pixman_over(pixman_image_t* dst, int32_t x, int32_t y,
                           uint32_t w, uint32_t h, uint32_t argb);
void fill_rect_vgradient_over(uint32_t* dst_pixels, uint32_t buf_w, uint32_t buf_h,
                              int32_t x, int32_t y, uint32_t w, uint32_t h,
                              uint32_t top_argb, uint32_t bot_argb);
void fill_rounded_rect_over(uint32_t* dst_pixels, uint32_t buf_w, uint32_t buf_h,
                            int32_t x, int32_t y, uint32_t w, uint32_t h,
                            uint32_t radius, uint32_t argb);
void fill_circle_over(uint32_t* dst_pixels, uint32_t buf_w, uint32_t buf_h,
                      int32_t cx, int32_t cy, int32_t radius, uint32_t argb);
void blit_surface_clamped(pixman_image_t* src, int32_t src_w, int32_t src_h,
                          pixman_image_t* dst, int32_t dst_w, int32_t dst_h,
                          int32_t dst_x, int32_t dst_y, pixman_op_t op);
zx_status_t connect_to_virtio_gpu(void);
zx_status_t flush_gpu_scanout(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
zx_status_t init_cursor_sprite(void);
zx_status_t init_desktop_wallpaper(void);
bool load_qoi_wallpaper_aspect_fill(const char* path, pixman_image_t* dst_surface,
                                    uint32_t fb_w, uint32_t fb_h);
void compositor_start_wallpaper_crossfade(const char* new_wallpaper_path);
void compositor_capture_boot_splash_frame(void);
void compositor_begin_boot_to_login_crossfade(void);
void compositor_invalidate_crossfade_target(void);
void compositor_tick_wallpaper_crossfade(void);
void set_boot_splash_eye_svg(const char* data, size_t len);
void render_boot_splash(uint32_t stage);
void render_boot_splash_ex(uint32_t stage, uint32_t stage_alpha);
void render_eye_svg(uint32_t* dst_pixels, uint32_t fb_w, uint32_t fb_h,
                    int32_t dst_x, int32_t dst_y, uint32_t dst_w, uint32_t dst_h,
                    bool dark_mode);
void render_eye_light_svg(uint32_t* dst_pixels, uint32_t fb_w, uint32_t fb_h,
                          int32_t dst_x, int32_t dst_y, uint32_t dst_w, uint32_t dst_h);
void init_crash_dialog(const char* details);
void compositor_show_error_dialog(const char* title, const char* headline, const char* details);
void compositor_show_oom_dialog(void);
void compositor_check_memory_pressure(void);
void compositor_show_unresponsive_dialog(const comp_window_t* win);
void compositor_show_panic_overlay(const iris_compositor_panic_req_t* req);
bool oom_dialog_handle_click(int32_t local_x, int32_t local_y);
bool unresp_dialog_handle_click(int32_t local_x, int32_t local_y);
void render_crash_dialog_contents(void);
void close_crash_dialog(void);
void composite_window(const comp_window_t* win, bool is_focused);
void update_screen(int32_t dmg_x, int32_t dmg_y, uint32_t dmg_w, uint32_t dmg_h);
void composite_and_flush(int32_t dmg_x, int32_t dmg_y, uint32_t dmg_w, uint32_t dmg_h);
void dirty_rect_union(int32_t x, int32_t y, uint32_t w, uint32_t h);
void dirty_rect_union_window(const comp_window_t* win);

/* input.c */
void init_input_subsystems(void);
void poll_input_devices(void);
void route_key_to_focused_window(uint32_t keycode, uint32_t state, uint32_t mods, char ch);
void handle_mouse_button(bool pressed);
void input_reset_window_state(uint32_t removed_window_id);

/* main.c */
zx_handle_t compositor_create_local_client_channel(void);
comp_window_t* find_window(uint32_t window_id, size_t* out_idx);
void release_window_resources(comp_window_t* win);

#endif /* IRIS_COMPOSITOR_H */
