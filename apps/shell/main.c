/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: apps/shell/main.c
 * Purpose: Standalone, restartable Desktop Shell (Light Metro taskbar, app launcher,
 *          live network/clock indicators, and shutdown/restart/logoff screens).
 *          Connects to displayd over standard Wayland (AF_UNIX + wl_shm + zwlr_layer_shell_v1).
 *
 * Licensing: MIT License. Permissive Zone 1 system application.
 */

#include <wayland-client.h>
#include <ui/theme.h>
#include <iris/ipc.h>
#include <iris/log.h>

#include <pixman.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H

#include <sys/mman.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

#include <zircon/types.h>
#include <zircon/syscalls.h>

extern zx_handle_t iris_get_system_channel(void) __attribute__((weak));
extern zx_handle_t iris_get_net_channel(void) __attribute__((weak));

/* Material Icons codepoints */
#define ICON_APPS       0xE5C3u
#define ICON_TERMINAL   0xEB8Eu
#define ICON_FOLDER     0xE2C7u
#define ICON_MONITOR    0xE8E5u
#define ICON_NETWORK    0xE30Cu
#define ICON_POWER      0xE8ACu
#define ICON_RESTART    0xE5D5u
#define ICON_LOGOUT     0xE9BAu

typedef struct shm_surface {
    uint32_t  surface_id;
    uint32_t  layer_id;
    uint32_t  pool_id;
    uint32_t  buf_id;
    int       shm_fd;
    uint32_t  w, h, stride, size;
    uint32_t* pixels;
    uint32_t* backbuf;
    pixman_image_t* img;
} shm_surface_t;

static wl_display_t* g_dpy         = NULL;
static uint32_t      g_comp_id     = 0;
static uint32_t      g_shm_id      = 0;
static uint32_t      g_lshell_id   = 0;
static uint32_t      g_out_w       = 1024u;
static uint32_t      g_out_h       = 768u;
static bool          g_running     = true;

static shm_surface_t g_bar         = {0};
static shm_surface_t g_launcher    = {0};
static bool          g_launcher_open = false;

static int           g_bar_hover_zone  = 0; /* 0 = none, 1 = Start, 2 = Terminal */
static int           g_bar_pressed_zone = 0;
static int           g_menu_hover_id   = 0; /* 0 = none, 1 = list term, 2 = tile term, 3 = logoff, 4 = restart, 5 = shutdown */
static int           g_menu_pressed_id = 0;
static bool          g_net_online  = false;
static char          g_time_str[16] = "00:00";
static char          g_date_str[24] = "";

static FT_Library    g_ft          = NULL;
static FT_Face       g_face_sans   = NULL; /* Open Sans Variable (wght 300..800) */
static FT_Face       g_face_italic = NULL; /* Open Sans Italic Variable */
static FT_Face       g_face_icons  = NULL; /* Material Icons */

/* ==============================================================================
 * FreeType Variable Font & Flat Metro Drawing Helpers
 * ============================================================================== */

static void set_var_weight(FT_Face face, uint32_t weight) {
    if (!face || !g_ft) return;
    FT_MM_Var* mm = NULL;
    if (FT_Get_MM_Var(face, &mm) != 0 || !mm) return;
    FT_Fixed coords[4];
    FT_UInt count = (mm->num_axis < 4u) ? mm->num_axis : 4u;
    for (FT_UInt i = 0; i < count; ++i) {
        FT_Fixed v = mm->axis[i].def;
        if (mm->axis[i].tag == FT_MAKE_TAG('w', 'g', 'h', 't')) {
            FT_Fixed req = (FT_Fixed)((FT_Long)weight << 16);
            if (req < mm->axis[i].minimum) req = mm->axis[i].minimum;
            if (req > mm->axis[i].maximum) req = mm->axis[i].maximum;
            v = req;
        }
        coords[i] = v;
    }
    FT_Set_Var_Design_Coordinates(face, count, coords);
    FT_Done_MM_Var(g_ft, mm);
}

static void init_fonts(void) {
    if (FT_Init_FreeType(&g_ft) != 0) return;
    FT_New_Face(g_ft, UI_FONT_PATH_SANS,        0, &g_face_sans);
    FT_New_Face(g_ft, UI_FONT_PATH_SANS_ITALIC, 0, &g_face_italic);
    FT_New_Face(g_ft, UI_FONT_PATH_ICONS,       0, &g_face_icons);
    if (g_face_sans)   set_var_weight(g_face_sans, UI_FONT_WEIGHT_LIGHT);
    if (g_face_italic) set_var_weight(g_face_italic, UI_FONT_WEIGHT_LIGHT);
}

static void fill_rect(uint32_t* dst, uint32_t bw, uint32_t bh,
                      int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t argb) {
    if (!dst || w == 0 || h == 0) return;
    int32_t x0 = (x < 0) ? 0 : x;
    int32_t y0 = (y < 0) ? 0 : y;
    int32_t x1 = x + (int32_t)w; if (x1 > (int32_t)bw) x1 = (int32_t)bw;
    int32_t y1 = y + (int32_t)h; if (y1 > (int32_t)bh) y1 = (int32_t)bh;
    for (int32_t row = y0; row < y1; ++row) {
        uint32_t* p = dst + (size_t)row * bw;
        for (int32_t col = x0; col < x1; ++col) {
            p[col] = argb;
        }
    }
}

static void blend_glyph(uint32_t* dst, uint32_t bw, uint32_t bh,
                        int32_t gx, int32_t gy, const FT_Bitmap* bm, uint32_t argb) {
    uint32_t sr = (argb >> 16) & 0xFFu;
    uint32_t sg = (argb >> 8)  & 0xFFu;
    uint32_t sb = argb & 0xFFu;
    for (uint32_t r = 0; r < bm->rows; ++r) {
        int32_t py = gy + (int32_t)r;
        if (py < 0 || py >= (int32_t)bh) continue;
        const uint8_t* srow = bm->buffer + r * (uint32_t)bm->pitch;
        uint32_t* drow = dst + (size_t)py * bw;
        for (uint32_t c = 0; c < bm->width; ++c) {
            int32_t px = gx + (int32_t)c;
            if (px < 0 || px >= (int32_t)bw) continue;
            uint32_t a = srow[c];
            if (a == 0) continue;
            if (a == 255) {
                drow[px] = 0xFF000000u | (sr << 16) | (sg << 8) | sb;
            } else {
                uint32_t d = drow[px];
                uint32_t ia = 255u - a;
                uint32_t dr = ((sr * a) + (((d >> 16) & 0xFFu) * ia)) / 255u;
                uint32_t dg = ((sg * a) + (((d >> 8)  & 0xFFu) * ia)) / 255u;
                uint32_t db = ((sb * a) + ((d & 0xFFu) * ia)) / 255u;
                drow[px] = 0xFF000000u | (dr << 16) | (dg << 8) | db;
            }
        }
    }
}

static void draw_text_w(uint32_t* dst, uint32_t bw, uint32_t bh,
                        FT_Face face, uint32_t px_size, uint32_t weight, int32_t x, int32_t y,
                        const char* text, uint32_t argb) {
    if (!dst || !face || !text) return;
    set_var_weight(face, weight);
    FT_Set_Pixel_Sizes(face, 0, px_size);
    int32_t pen_x = x;
    int32_t baseline = y + (int32_t)px_size;
    for (const char* p = text; *p != '\0'; ++p) {
        if (FT_Load_Char(face, (FT_ULong)(uint8_t)*p, FT_LOAD_RENDER) != 0) continue;
        FT_GlyphSlot g = face->glyph;
        blend_glyph(dst, bw, bh, pen_x + g->bitmap_left, baseline - g->bitmap_top, &g->bitmap, argb);
        pen_x += (int32_t)(g->advance.x >> 6);
    }
}

static void draw_text(uint32_t* dst, uint32_t bw, uint32_t bh,
                      FT_Face face, uint32_t px_size, int32_t x, int32_t y,
                      const char* text, uint32_t argb) {
    draw_text_w(dst, bw, bh, face, px_size, UI_FONT_WEIGHT_LIGHT, x, y, text, argb);
}

static void draw_icon(uint32_t* dst, uint32_t bw, uint32_t bh,
                      uint32_t codepoint, uint32_t px_size, int32_t x, int32_t y, uint32_t argb) {
    if (!dst || !g_face_icons) return;
    FT_Set_Pixel_Sizes(g_face_icons, 0, px_size);
    if (FT_Load_Char(g_face_icons, codepoint, FT_LOAD_RENDER) != 0) return;
    FT_GlyphSlot g = g_face_icons->glyph;
    blend_glyph(dst, bw, bh, x + g->bitmap_left, y + (int32_t)px_size - g->bitmap_top, &g->bitmap, argb);
}

/* ==============================================================================
 * Wayland SHM Layer Surface Management
 * ============================================================================== */

static bool shm_surface_create(shm_surface_t* s, uint32_t w, uint32_t h,
                               uint32_t layer, uint32_t anchor, int32_t excl, const char* ns) {
    memset(s, 0, sizeof(*s));
    s->shm_fd = -1;
    s->w      = w;
    s->h      = h;
    s->stride = w * 4u;
    s->size   = s->stride * h;

    static uint32_t s_shm_seq = 0;
    char shm_name[64];
    snprintf(shm_name, sizeof(shm_name), "/shell-%s-%u", ns ? ns : "buf", ++s_shm_seq);
    s->shm_fd = shm_open(shm_name, O_RDWR | O_CREAT, 0600);
    if (s->shm_fd < 0) return false;
    if (ftruncate(s->shm_fd, (off_t)s->size) != 0) {
        close(s->shm_fd);
        s->shm_fd = -1;
        return false;
    }
    void* mem = mmap(NULL, s->size, PROT_READ | PROT_WRITE, MAP_SHARED, s->shm_fd, 0);
    if (mem == MAP_FAILED) {
        close(s->shm_fd);
        s->shm_fd = -1;
        return false;
    }
    s->pixels     = (uint32_t*)mem;
    s->backbuf    = (uint32_t*)malloc(s->size);
    if (!s->backbuf) {
        munmap(s->pixels, s->size);
        close(s->shm_fd);
        s->pixels = NULL;
        s->shm_fd = -1;
        return false;
    }
    s->surface_id = wl_compositor_create_surface(g_dpy, g_comp_id);
    s->layer_id   = zwlr_layer_shell_create_surface(g_dpy, g_lshell_id, s->surface_id,
                                                    layer, anchor, w, h, excl, ns);
    s->pool_id    = wl_shm_create_pool(g_dpy, g_shm_id, s->shm_fd, s->size);
    s->buf_id     = wl_shm_pool_create_buffer(g_dpy, s->pool_id, 0, w, h, s->stride, WL_SHM_FORMAT_ARGB8888);
    return true;
}

static void shm_surface_destroy(shm_surface_t* s) {
    if (!s || s->surface_id == 0) return;
    wl_surface_destroy(g_dpy, s->surface_id);
    wl_buffer_destroy(g_dpy, s->buf_id);
    wl_shm_pool_destroy(g_dpy, s->pool_id);
    if (s->backbuf) free(s->backbuf);
    if (s->pixels && s->size > 0) munmap(s->pixels, s->size);
    if (s->shm_fd >= 0) close(s->shm_fd);
    memset(s, 0, sizeof(*s));
    s->shm_fd = -1;
}

static void shm_surface_commit(shm_surface_t* s) {
    if (!s || s->surface_id == 0) return;
    if (s->backbuf && s->pixels && s->size > 0) {
        memcpy(s->pixels, s->backbuf, s->size);
    }
    wl_surface_attach(g_dpy, s->surface_id, s->buf_id, 0, 0);
    wl_surface_damage(g_dpy, s->surface_id, 0, 0, (int32_t)s->w, (int32_t)s->h);
    wl_surface_commit(g_dpy, s->surface_id);
}

/* ==============================================================================
 * Live System Status (Clock, netd, init actions)
 * ============================================================================== */

static bool update_clock_and_net(void) {
    char prev_time[16];
    char prev_date[24];
    bool prev_net = g_net_online;
    memcpy(prev_time, g_time_str, sizeof(prev_time));
    memcpy(prev_date, g_date_str, sizeof(prev_date));

    time_t now = time(NULL);
    if (now > 0) {
        struct tm* tm = gmtime(&now);
        if (tm) {
            static const char* k_mon[12] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
            snprintf(g_time_str, sizeof(g_time_str), "%02d:%02d", tm->tm_hour, tm->tm_min);
            snprintf(g_date_str, sizeof(g_date_str), "%d %s", tm->tm_mday, k_mon[tm->tm_mon % 12]);
        }
    }
    zx_handle_t nch = (iris_get_net_channel != NULL) ? iris_get_net_channel() : ZX_HANDLE_INVALID;
    if (nch != ZX_HANDLE_INVALID) {
        static uint32_t s_tx = 8100;
        iris_msg_hdr_t req;
        iris_msg_hdr_init(&req, IRIS_PROTO_NET, IRIS_NET_OP_GET_INFO, ++s_tx, 0);
        if (zx_channel_write(nch, 0, &req, sizeof(req), NULL, 0) == ZX_OK) {
            zx_signals_t obs = 0;
            if (zx_object_wait_one(nch, ZX_CHANNEL_READABLE, zx_deadline_after(100000000ULL), &obs) == ZX_OK) {
                uint8_t rb[sizeof(iris_msg_hdr_t) + sizeof(iris_net_info_t)] __attribute__((aligned(8)));
                uint32_t ab = 0, ah = 0;
                if (zx_channel_read(nch, 0, rb, NULL, sizeof(rb), 0, &ab, &ah) == ZX_OK && ab >= sizeof(rb)) {
                    const iris_net_info_t* info = (const iris_net_info_t*)(rb + sizeof(iris_msg_hdr_t));
                    g_net_online = (info->link_up != 0);
                }
            }
        }
    }
    return (prev_net != g_net_online) ||
           (strcmp(prev_time, g_time_str) != 0) ||
           (strcmp(prev_date, g_date_str) != 0);
}

static void draw_filled_circle(uint32_t* dst, uint32_t bw, uint32_t bh,
                               int32_t cx, int32_t cy, int32_t r, uint32_t argb) {
    int32_t r2 = r * r;
    for (int32_t dy = -r; dy <= r; ++dy) {
        int32_t py = cy + dy;
        if (py < 0 || py >= (int32_t)bh) continue;
        uint32_t* row = dst + (size_t)py * bw;
        for (int32_t dx = -r; dx <= r; ++dx) {
            if (dx * dx + dy * dy <= r2) {
                int32_t px = cx + dx;
                if (px >= 0 && px < (int32_t)bw) row[px] = argb;
            }
        }
    }
}

static int32_t measure_text(FT_Face face, uint32_t px_size, const char* text) {
    if (!face || !text) return 0;
    FT_Set_Pixel_Sizes(face, 0, px_size);
    int32_t w = 0;
    for (const char* p = text; *p != '\0'; ++p) {
        if (FT_Load_Char(face, (FT_ULong)(uint8_t)*p, FT_LOAD_DEFAULT) == 0) {
            w += (int32_t)(face->glyph->advance.x >> 6);
        }
    }
    return w;
}

static void show_transition_screen_and_send(const char* message, uint32_t sys_opcode) {
    if (g_launcher_open) {
        shm_surface_destroy(&g_launcher);
        g_launcher_open = false;
    }

    /* 12-position orbiting Light Metro spinner table (radius = 18px) */
    static const int32_t k_dx[12] = {  0,  9, 16, 18, 16,  9,  0, -9, -16, -18, -16, -9 };
    static const int32_t k_dy[12] = { -18, -16, -9, 0, 9, 16, 18, 16,  9,  0,  -9, -16 };

    shm_surface_t curtain;
    bool is_power_off = (sys_opcode == IRIS_SYS_OP_SHUTDOWN || sys_opcode == IRIS_SYS_OP_REBOOT);
    if (shm_surface_create(&curtain, g_out_w, g_out_h, ZWLR_LAYER_OVERLAY,
                           ZWLR_ANCHOR_TOP | ZWLR_ANCHOR_LEFT, 0, "transition")) {
        FT_Face title_face = g_face_sans;
        set_var_weight(title_face, UI_FONT_WEIGHT_LIGHT);
        int32_t tw = measure_text(title_face, UI_FONT_SIZE_DISPLAY, message);
        int32_t cx = (int32_t)curtain.w / 2;
        int32_t cy = (int32_t)curtain.h / 2;

        /* Spin Metro loading circle on full-screen Metro Cobalt for 1.5s (power) or 1.0s (log off) */
        int frames = is_power_off ? 38 : 25;
        for (int f = 0; f < frames; ++f) {
            fill_rect(curtain.backbuf, curtain.w, curtain.h, 0, 0, curtain.w, curtain.h, UI_COLOR_ACCENT);
            /* Draw 5 trailing white dots orbiting around (cx, cy - 34) */
            for (int d = 0; d < 5; ++d) {
                int idx = (f - d + 120) % 12;
                int32_t rad = (d == 0) ? 4 : ((d < 3) ? 3 : 2);
                uint32_t col = (d == 0) ? 0xFFFFFFFFu :
                               (d == 1) ? 0xFFD9EBFAu :
                               (d == 2) ? 0xFFB3D6F5u :
                               (d == 3) ? 0xFF80BCEEu : 0xFF4DA3E8u;
                draw_filled_circle(curtain.backbuf, curtain.w, curtain.h,
                                   cx + k_dx[idx], (cy - 34) + k_dy[idx], rad, col);
            }
            draw_text(curtain.backbuf, curtain.w, curtain.h, title_face,
                      UI_FONT_SIZE_DISPLAY, cx - tw / 2, cy + 8,
                      message, 0xFFFFFFFFu);
            shm_surface_commit(&curtain);
            wl_display_roundtrip(g_dpy);
            zx_nanosleep(zx_deadline_after(40000000ULL)); /* 40ms */
        }

        /* For Shut down / Restart, visually power off the display to solid black first */
        if (is_power_off) {
            fill_rect(curtain.backbuf, curtain.w, curtain.h, 0, 0, curtain.w, curtain.h, 0xFF000000u);
            shm_surface_commit(&curtain);
            wl_display_roundtrip(g_dpy);
            zx_nanosleep(zx_deadline_after(350000000ULL)); /* 350ms black screen before ACPI off */
        }
    }

    zx_handle_t sch = (iris_get_system_channel != NULL) ? iris_get_system_channel() : ZX_HANDLE_INVALID;
    if (sch != ZX_HANDLE_INVALID) {
        iris_msg_hdr_t req;
        iris_msg_hdr_init(&req, IRIS_PROTO_SYSTEM, sys_opcode, 9901u, 0);
        zx_channel_write(sch, 0, &req, sizeof(req), NULL, 0);
    }
    g_running = false;
}

static void request_spawn_app(const char* app_id, const char* bin_path) {
    zx_handle_t sch = (iris_get_system_channel != NULL) ? iris_get_system_channel() : ZX_HANDLE_INVALID;
    if (sch == ZX_HANDLE_INVALID) return;
    uint8_t buf[sizeof(iris_msg_hdr_t) + sizeof(iris_sys_spawn_app_req_t)] __attribute__((aligned(8)));
    iris_sys_spawn_app_req_t* req = (iris_sys_spawn_app_req_t*)(buf + sizeof(iris_msg_hdr_t));
    memset(req, 0, sizeof(*req));
    snprintf(req->app_id, sizeof(req->app_id), "%s", app_id);
    snprintf(req->bin_path, sizeof(req->bin_path), "%s", bin_path);
    iris_msg_hdr_init((iris_msg_hdr_t*)buf, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_SPAWN_APP, 9201u, sizeof(*req));
    zx_channel_write(sch, 0, buf, sizeof(buf), NULL, 0);
}

/* ==============================================================================
 * Modern UI (Metro) Taskbar & Start Menu Rendering
 * ============================================================================== */

#define METRO_BAR_BG          0xFF101216u
#define METRO_BAR_HOVER       0xFF232832u
#define METRO_MENU_BG         0xFF171B22u
#define METRO_MENU_BORDER     0xFF2B313Cu
#define METRO_TILE_COBALT     0xFF0078D7u
#define METRO_TILE_TEAL       0xFF008272u
#define METRO_TILE_PURPLE     0xFF5C2D91u

static void render_bar(void) {
    if (!g_bar.backbuf) return;
    uint32_t w = g_bar.w;
    uint32_t h = g_bar.h;
    uint32_t* buf = g_bar.backbuf;

    /* Authentic Modern UI flat dark taskbar */
    fill_rect(buf, w, h, 0, 0, w, h, METRO_BAR_BG);

    /* Left: 48px Start button with Hover & Active (pressed) states */
    bool hover_start = (g_bar_hover_zone == 1);
    bool act_start   = (g_bar_pressed_zone == 1 && hover_start);
    if (g_launcher_open || hover_start) {
        uint32_t bg = act_start ? 0xFF005A9Eu : (g_launcher_open ? METRO_TILE_COBALT : METRO_BAR_HOVER);
        fill_rect(buf, w, h, 0, 0, 48, h, bg);
    }
    draw_icon(buf, w, h, ICON_APPS, 20, 14, act_start ? 13 : 12, 0xFFFFFFFFu);

    /* Pinned Terminal (x = 52..100) */
    bool hover_term = (g_bar_hover_zone == 2);
    bool act_term   = (g_bar_pressed_zone == 2 && hover_term);
    if (hover_term) fill_rect(buf, w, h, 52, 0, 48, h, act_term ? 0xFF333B48u : METRO_BAR_HOVER);
    draw_icon(buf, w, h, ICON_TERMINAL, 20, 66, act_term ? 13 : 12, 0xFFFFFFFFu);
    fill_rect(buf, w, h, 56, (int32_t)h - 2, 40, 2, METRO_TILE_COBALT);

    /* Pinned Files (x = 104..152) */
    bool hover_files = (g_bar_hover_zone == 3);
    bool act_files   = (g_bar_pressed_zone == 3 && hover_files);
    if (hover_files) fill_rect(buf, w, h, 104, 0, 48, h, act_files ? 0xFF333B48u : METRO_BAR_HOVER);
    draw_icon(buf, w, h, ICON_FOLDER, 20, 118, act_files ? 13 : 12, 0xFFFFFFFFu);
    fill_rect(buf, w, h, 108, (int32_t)h - 2, 40, 2, METRO_TILE_TEAL);

    /* Pinned System Monitor (x = 156..204) */
    bool hover_mon = (g_bar_hover_zone == 4);
    bool act_mon   = (g_bar_pressed_zone == 4 && hover_mon);
    if (hover_mon) fill_rect(buf, w, h, 156, 0, 48, h, act_mon ? 0xFF333B48u : METRO_BAR_HOVER);
    draw_icon(buf, w, h, ICON_MONITOR, 20, 170, act_mon ? 13 : 12, 0xFFFFFFFFu);
    fill_rect(buf, w, h, 160, (int32_t)h - 2, 40, 2, METRO_TILE_PURPLE);

    /* Right: Live Network indicator + crisp 2-line white Clock & Date */
    int32_t net_x = (int32_t)w - 114;
    draw_icon(buf, w, h, ICON_NETWORK, 18, net_x, 13, 0xFFFFFFFFu);
    fill_rect(buf, w, h, net_x + 15, 11, 5, 5,
              g_net_online ? UI_COLOR_SUCCESS : UI_COLOR_DANGER);

    int32_t clk_x = (int32_t)w - 82;
    draw_text_w(buf, w, h, g_face_sans, UI_FONT_SIZE_CAPTION, UI_FONT_WEIGHT_SEMIBOLD,
                clk_x, 8, g_time_str, 0xFFFFFFFFu);
    draw_text_w(buf, w, h, g_face_sans, 11, UI_FONT_WEIGHT_LIGHT,
                clk_x, 23, g_date_str, 0xFFB8C0CCu);

    shm_surface_commit(&g_bar);
}

static void render_metro_tile(uint32_t* buf, uint32_t w, uint32_t h,
                              int32_t tx, int32_t ty, uint32_t color, uint32_t press_color,
                              uint32_t icon, const char* label, int id) {
    bool hov = (g_menu_hover_id == id);
    bool act = (g_menu_pressed_id == id && hov);
    int32_t inset = act ? 3 : 0;
    if (hov && !act) {
        fill_rect(buf, w, h, tx - 2, ty - 2, 104, 104, 0xFFFFFFFFu);
    }
    fill_rect(buf, w, h, tx + inset, ty + inset, (uint32_t)(100 - inset * 2), (uint32_t)(100 - inset * 2),
              act ? press_color : color);
    draw_icon(buf, w, h, icon, 34, tx + 33, ty + 26, 0xFFFFFFFFu);
    draw_text(buf, w, h, g_face_sans, 12, tx + 8, ty + 78, label, 0xFFFFFFFFu);
}

static void render_launcher(void) {
    if (!g_launcher_open || !g_launcher.backbuf) return;
    uint32_t w = g_launcher.w;
    uint32_t h = g_launcher.h;
    uint32_t* buf = g_launcher.backbuf;

    /* Modern UI Start Menu (560x340) sitting cleanly ABOVE the taskbar */
    fill_rect(buf, w, h, 0, 0, w, h, METRO_MENU_BG);
    fill_rect(buf, w, h, 0, 0, w, 1, METRO_MENU_BORDER);
    fill_rect(buf, w, h, (int32_t)w - 1, 0, 1, h, METRO_MENU_BORDER);

    /* Left Rail (x = 0..210): Most used + Power actions */
    draw_text(buf, w, h, g_face_sans, 12, 16, 18, "Most used", 0xFF9AA3B2u);

    /* Terminal list row (y = 42..82) */
    if (g_menu_hover_id == 1) fill_rect(buf, w, h, 0, 42, 210, 40, (g_menu_pressed_id == 1) ? 0xFF303846u : METRO_BAR_HOVER);
    fill_rect(buf, w, h, 16, 48, 28, 28, METRO_TILE_COBALT);
    draw_icon(buf, w, h, ICON_TERMINAL, 16, 22, 54, 0xFFFFFFFFu);
    draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 54, 55, "Terminal", 0xFFFFFFFFu);

    /* Files list row (y = 82..122) */
    if (g_menu_hover_id == 6) fill_rect(buf, w, h, 0, 82, 210, 40, (g_menu_pressed_id == 6) ? 0xFF303846u : METRO_BAR_HOVER);
    fill_rect(buf, w, h, 16, 88, 28, 28, METRO_TILE_TEAL);
    draw_icon(buf, w, h, ICON_FOLDER, 16, 22, 94, 0xFFFFFFFFu);
    draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 54, 95, "Files", 0xFFFFFFFFu);

    /* System Monitor list row (y = 122..162) */
    if (g_menu_hover_id == 7) fill_rect(buf, w, h, 0, 122, 210, 40, (g_menu_pressed_id == 7) ? 0xFF303846u : METRO_BAR_HOVER);
    fill_rect(buf, w, h, 16, 128, 28, 28, METRO_TILE_PURPLE);
    draw_icon(buf, w, h, ICON_MONITOR, 16, 22, 134, 0xFFFFFFFFu);
    draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 54, 135, "System Monitor", 0xFFFFFFFFu);

    /* Bottom Left Rail Power Actions */
    fill_rect(buf, w, h, 16, (int32_t)h - 124, 178, 1, METRO_MENU_BORDER);

    if (g_menu_hover_id == 3) fill_rect(buf, w, h, 0, (int32_t)h - 116, 210, 36, (g_menu_pressed_id == 3) ? 0xFF303846u : METRO_BAR_HOVER);
    draw_icon(buf, w, h, ICON_LOGOUT, 18, 16, (int32_t)h - 108, 0xFFFFFFFFu);
    draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 46, (int32_t)h - 106, "Log off", 0xFFFFFFFFu);

    if (g_menu_hover_id == 4) fill_rect(buf, w, h, 0, (int32_t)h - 80, 210, 36, (g_menu_pressed_id == 4) ? 0xFF303846u : METRO_BAR_HOVER);
    draw_icon(buf, w, h, ICON_RESTART, 18, 16, (int32_t)h - 72, 0xFFFFFFFFu);
    draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 46, (int32_t)h - 70, "Restart", 0xFFFFFFFFu);

    if (g_menu_hover_id == 5) fill_rect(buf, w, h, 0, (int32_t)h - 44, 210, 36, (g_menu_pressed_id == 5) ? 0xFF991B1Bu : UI_COLOR_DANGER);
    draw_icon(buf, w, h, ICON_POWER, 18, 16, (int32_t)h - 36, 0xFFFFFFFFu);
    draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 46, (int32_t)h - 34, "Shut down", 0xFFFFFFFFu);

    /* Right Tile Grid (x = 228..w): Authentic Flat Metro Live Tiles */
    draw_text(buf, w, h, g_face_sans, 13, 228, 18, "Applications", 0xFFFFFFFFu);
    render_metro_tile(buf, w, h, 228, 48, METRO_TILE_COBALT, 0xFF005A9Eu, ICON_TERMINAL, "Terminal", 2);
    render_metro_tile(buf, w, h, 336, 48, METRO_TILE_TEAL,   0xFF006155u, ICON_FOLDER,   "Files",    8);
    render_metro_tile(buf, w, h, 444, 48, METRO_TILE_PURPLE, 0xFF421F69u, ICON_MONITOR,  "Monitor",  9);

    shm_surface_commit(&g_launcher);
}

static void toggle_launcher(void) {
    if (g_launcher_open) {
        shm_surface_destroy(&g_launcher);
        g_launcher_open = false;
    } else {
        if (shm_surface_create(&g_launcher, 560u, 340u, ZWLR_LAYER_OVERLAY,
                               ZWLR_ANCHOR_LEFT | ZWLR_ANCHOR_BOTTOM, 0, "launcher")) {
            g_launcher_open = true;
            render_launcher();
        }
    }
    render_bar();
}

/* ==============================================================================
 * Wayland Client Callbacks
 * ============================================================================== */

static void on_output_mode(void* user, uint32_t w, uint32_t h) {
    (void)user;
    if (w > 0 && h > 0) {
        g_out_w = w;
        g_out_h = h;
    }
}

static int bar_hit_test(int32_t x, int32_t y) {
    if (y < 0 || y >= (int32_t)g_bar.h) return 0;
    if (x >= 0   && x < 48)  return 1; /* Start */
    if (x >= 52  && x < 100) return 2; /* Terminal */
    if (x >= 104 && x < 152) return 3; /* Files */
    if (x >= 156 && x < 204) return 4; /* System Monitor */
    return 0;
}

static int menu_hit_test(int32_t x, int32_t y) {
    if (x < 0 || x >= (int32_t)g_launcher.w || y < 0 || y >= (int32_t)g_launcher.h) return 0;
    int32_t h = (int32_t)g_launcher.h;
    if (x < 210) {
        if (y >= 42  && y < 82)  return 1; /* Terminal */
        if (y >= 82  && y < 122) return 6; /* Files */
        if (y >= 122 && y < 162) return 7; /* System Monitor */
        if (y >= h - 116 && y < h - 80) return 3; /* Log off */
        if (y >= h - 80  && y < h - 44) return 4; /* Restart */
        if (y >= h - 44  && y < h - 8)  return 5; /* Shut down */
    } else if (y >= 48 && y < 148) {
        if (x >= 228 && x < 328) return 2; /* Terminal tile */
        if (x >= 336 && x < 436) return 8; /* Files tile */
        if (x >= 444 && x < 544) return 9; /* System Monitor tile */
    }
    return 0;
}

static void on_pointer_motion(void* user, uint32_t sid, int32_t x, int32_t y) {
    (void)user;
    if (sid == g_bar.surface_id) {
        int nz = bar_hit_test(x, y);
        if (nz != g_bar_hover_zone) {
            g_bar_hover_zone = nz;
            render_bar();
        }
    } else if (g_launcher_open && sid == g_launcher.surface_id) {
        int nh = menu_hit_test(x, y);
        if (nh != g_menu_hover_id) {
            g_menu_hover_id = nh;
            render_launcher();
        }
    }
}

static void on_pointer_button(void* user, uint32_t sid, uint32_t button, uint32_t state,
                              int32_t x, int32_t y) {
    (void)user; (void)button;

    if (sid == g_bar.surface_id) {
        int hit = bar_hit_test(x, y);
        g_bar_hover_zone = hit;
        if (state == 1u) {
            g_bar_pressed_zone = hit;
            render_bar();
        } else {
            int pressed = g_bar_pressed_zone;
            g_bar_pressed_zone = 0;
            render_bar();
            /* Only execute if released on the SAME button that was pressed */
            if (pressed != 0 && hit == pressed) {
                if (hit == 1) {
                    toggle_launcher();
                } else if (hit == 2) {
                    if (g_launcher_open) toggle_launcher();
                    request_spawn_app("terminal", "/System/Bin/terminal");
                } else if (hit == 3) {
                    if (g_launcher_open) toggle_launcher();
                    request_spawn_app("files", "/System/Bin/files");
                } else if (hit == 4) {
                    if (g_launcher_open) toggle_launcher();
                    request_spawn_app("sysmon", "/System/Bin/sysmon");
                }
            }
        }
    } else if (g_launcher_open && sid == g_launcher.surface_id) {
        int hit = menu_hit_test(x, y);
        g_menu_hover_id = hit;
        if (state == 1u) {
            g_menu_pressed_id = hit;
            render_launcher();
        } else {
            int pressed = g_menu_pressed_id;
            g_menu_pressed_id = 0;
            render_launcher();
            if (pressed != 0 && hit == pressed) {
                if (hit == 1 || hit == 2) {
                    toggle_launcher();
                    request_spawn_app("terminal", "/System/Bin/terminal");
                } else if (hit == 6 || hit == 8) {
                    toggle_launcher();
                    request_spawn_app("files", "/System/Bin/files");
                } else if (hit == 7 || hit == 9) {
                    toggle_launcher();
                    request_spawn_app("sysmon", "/System/Bin/sysmon");
                } else if (hit == 3) {
                    show_transition_screen_and_send("Logging off...", IRIS_SYS_OP_SESSION_LOGOUT);
                } else if (hit == 4) {
                    show_transition_screen_and_send("Restarting...", IRIS_SYS_OP_REBOOT);
                } else if (hit == 5) {
                    show_transition_screen_and_send("Shutting down...", IRIS_SYS_OP_SHUTDOWN);
                }
            }
        }
    }
}

int main(void) {
    g_dpy = wl_display_connect("wayland-0");
    if (!g_dpy) {
        log_status(STATUS_FAIL, "shell", "Unable to connect to Wayland display (/tmp/wayland-0).");
        return 1;
    }

    wl_client_callbacks_t cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_output_mode    = on_output_mode;
    cb.on_pointer_motion = on_pointer_motion;
    cb.on_pointer_button = on_pointer_button;
    wl_display_set_callbacks(g_dpy, &cb, NULL);

    g_comp_id   = wl_display_bind_global(g_dpy, WL_GLOBAL_COMPOSITOR);
    g_shm_id    = wl_display_bind_global(g_dpy, WL_GLOBAL_SHM);
    g_lshell_id = wl_display_bind_global(g_dpy, WL_GLOBAL_LAYER_SHELL);
    wl_display_roundtrip(g_dpy);

    init_fonts();
    update_clock_and_net();

    if (!shm_surface_create(&g_bar, g_out_w, UI_TASKBAR_H, ZWLR_LAYER_TOP,
                            ZWLR_ANCHOR_BOTTOM | ZWLR_ANCHOR_LEFT | ZWLR_ANCHOR_RIGHT,
                            (int32_t)UI_TASKBAR_H, "shell-taskbar")) {
        log_status(STATUS_FAIL, "shell", "Failed to create Wayland layer-shell taskbar surface.");
        wl_display_disconnect(g_dpy);
        return 1;
    }
    render_bar();
    log_status(STATUS_OKAY, "shell", "Standalone Light Metro shell active (%ux%u).", g_out_w, g_out_h);

    struct pollfd pfd;
    pfd.fd     = wl_display_get_fd(g_dpy);
    pfd.events = POLLIN;

    while (g_running) {
        pfd.revents = 0;
        int rc = poll(&pfd, 1, 1000);
        if (rc < 0) break;
        if (rc > 0) {
            if (pfd.revents & POLLHUP) break;
            if (wl_display_dispatch_nonblock(g_dpy) < 0) break;
        } else {
            if (update_clock_and_net()) {
                render_bar();
            }
        }
    }

    if (g_launcher_open) shm_surface_destroy(&g_launcher);
    shm_surface_destroy(&g_bar);
    wl_display_disconnect(g_dpy);
    return 0;
}
