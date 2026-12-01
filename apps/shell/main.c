/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: apps/shell/main.c
 * Purpose: Standalone, restartable Modern UI Desktop Shell (/System/Bin/shell).
 *          - Dynamic taskbar synced with init running apps (running indicator only
 *            when genuinely open), drag-to-reorder, right-click Pin/Unpin/Close menu,
 *            and hover tooltips.
 *          - Modern UI Start Menu with left rail + flat Metro Live Tiles.
 *          - Full-screen Metro Cobalt Shutting down / Restarting / Logging off spinner.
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

#define ICON_APPS       0xE5C3u
#define ICON_TERMINAL   0xEB8Eu
#define ICON_FOLDER     0xE2C7u
#define ICON_MONITOR    0xE8E5u
#define ICON_NETWORK    0xE30Cu
#define ICON_POWER      0xE8ACu
#define ICON_RESTART    0xE5D5u
#define ICON_LOGOUT     0xE9BAu

#define METRO_BAR_BG      0xFF101216u
#define METRO_BAR_HOVER   0xFF232832u
#define METRO_MENU_BG     0xFF171B22u
#define METRO_MENU_BORDER 0xFF2B313Cu
#define METRO_TILE_COBALT 0xFF0078D7u
#define METRO_TILE_TEAL   0xFF008272u
#define METRO_TILE_PURPLE 0xFF5C2D91u

typedef struct shm_surface {
    uint32_t  surface_id;
    uint32_t  layer_id;
    uint32_t  pool_id;
    uint32_t  buf_id;
    int       shm_fd;
    uint32_t  w, h, stride, size;
    uint32_t* pixels;
    uint32_t* backbuf;
} shm_surface_t;

typedef struct taskbar_item {
    char     app_id[32];
    char     name[32];
    char     bin_path[128];
    uint32_t icon;
    uint32_t accent;
    bool     pinned;
    bool     running;
    uint64_t running_pid;
} taskbar_item_t;

static wl_display_t* g_dpy         = NULL;
static uint32_t      g_comp_id     = 0;
static uint32_t      g_shm_id      = 0;
static uint32_t      g_lshell_id   = 0;
static uint32_t      g_out_w       = 1024u;
static uint32_t      g_out_h       = 768u;
static bool          g_running     = true;

static shm_surface_t g_bar         = {0};
static shm_surface_t g_launcher    = {0};
static shm_surface_t g_ctx_menu    = {0};
static shm_surface_t g_tooltip     = {0};
static bool          g_launcher_open = false;
static bool          g_ctx_open    = false;
static int           g_ctx_item_idx = -1;
static int           g_ctx_hover   = 0;
static int           g_ctx_pressed = 0;

static taskbar_item_t g_tb_items[16];
static size_t         g_tb_count   = 0;

/* Bar hover/press/drag state:
 *   0 = none, 1 = Start, 10+i = taskbar item i, 50 = Network, 51 = Clock */
static int           g_bar_hover   = 0;
static int           g_bar_pressed = 0;
static int           g_drag_idx    = -1;
static int32_t       g_drag_start_x = 0;
static bool          g_drag_moved  = false;

static int           g_menu_hover_id   = 0;
static int           g_menu_pressed_id = 0;
static char          g_tooltip_text[64] = "";

static bool          g_net_online  = false;
static char          g_time_str[16] = "00:00";
static char          g_date_str[24] = "";

static FT_Library    g_ft          = NULL;
static FT_Face       g_face_sans   = NULL;
static FT_Face       g_face_icons  = NULL;
static FT_Face       g_last_var_face = NULL;
static uint32_t      g_last_var_w  = 0;
static FT_Face       g_last_px_face = NULL;
static uint32_t      g_last_px_sz  = 0;

/* ==============================================================================
 * Cached FreeType Variable Font & Flat Metro Drawing Helpers
 * ============================================================================== */

static void set_var_weight(FT_Face face, uint32_t weight) {
    if (!face || !g_ft) return;
    if (g_last_var_face == face && g_last_var_w == weight) return;
    g_last_var_face = face;
    g_last_var_w    = weight;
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

static void set_px_size(FT_Face face, uint32_t px) {
    if (!face || px == 0) return;
    if (g_last_px_face == face && g_last_px_sz == px) return;
    g_last_px_face = face;
    g_last_px_sz   = px;
    FT_Set_Pixel_Sizes(face, 0, px);
}

static void init_fonts(void) {
    if (FT_Init_FreeType(&g_ft) != 0) return;
    FT_New_Face(g_ft, UI_FONT_PATH_SANS,  0, &g_face_sans);
    FT_New_Face(g_ft, UI_FONT_PATH_ICONS, 0, &g_face_icons);
    if (g_face_sans) set_var_weight(g_face_sans, UI_FONT_WEIGHT_LIGHT);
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
        for (int32_t col = x0; col < x1; ++col) p[col] = argb;
    }
}

static void blend_glyph(uint32_t* dst, uint32_t bw, uint32_t bh,
                        int32_t gx, int32_t gy, const FT_Bitmap* bm, uint32_t argb) {
    uint32_t sr = (argb >> 16) & 0xFFu;
    uint32_t sg = (argb >> 8)  & 0xFFu;
    uint32_t sb = (argb)       & 0xFFu;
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
    set_px_size(face, px_size);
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

static int32_t measure_text(FT_Face face, uint32_t px_size, uint32_t weight, const char* text) {
    if (!face || !text) return 0;
    set_var_weight(face, weight);
    set_px_size(face, px_size);
    int32_t w = 0;
    for (const char* p = text; *p != '\0'; ++p) {
        if (FT_Load_Char(face, (FT_ULong)(uint8_t)*p, FT_LOAD_DEFAULT) == 0) {
            w += (int32_t)(face->glyph->advance.x >> 6);
        }
    }
    return w;
}

static void draw_icon(uint32_t* dst, uint32_t bw, uint32_t bh,
                      uint32_t codepoint, uint32_t px_size, int32_t x, int32_t y, uint32_t argb) {
    if (!dst || !g_face_icons) return;
    set_px_size(g_face_icons, px_size);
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
        close(s->shm_fd); s->shm_fd = -1; return false;
    }
    void* mem = mmap(NULL, s->size, PROT_READ | PROT_WRITE, MAP_SHARED, s->shm_fd, 0);
    if (mem == MAP_FAILED) {
        close(s->shm_fd); s->shm_fd = -1; return false;
    }
    s->pixels  = (uint32_t*)mem;
    s->backbuf = (uint32_t*)malloc(s->size);
    if (!s->backbuf) {
        munmap(s->pixels, s->size); close(s->shm_fd);
        s->pixels = NULL; s->shm_fd = -1; return false;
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
 * Dynamic Taskbar Items & Live Sync with init
 * ============================================================================== */

static void init_default_taskbar_items(void) {
    g_tb_count = 0;
    /* Default pinned apps: Terminal & Files (Task Manager appears dynamically when open, or can be pinned) */
    taskbar_item_t* t = &g_tb_items[g_tb_count++];
    memset(t, 0, sizeof(*t));
    snprintf(t->app_id, sizeof(t->app_id), "terminal");
    snprintf(t->name, sizeof(t->name), "Terminal");
    snprintf(t->bin_path, sizeof(t->bin_path), "/System/Bin/terminal");
    t->icon = ICON_TERMINAL; t->accent = METRO_TILE_COBALT; t->pinned = true;

    taskbar_item_t* f = &g_tb_items[g_tb_count++];
    memset(f, 0, sizeof(*f));
    snprintf(f->app_id, sizeof(f->app_id), "files");
    snprintf(f->name, sizeof(f->name), "Files");
    snprintf(f->bin_path, sizeof(f->bin_path), "/System/Bin/files");
    f->icon = ICON_FOLDER; f->accent = METRO_TILE_TEAL; f->pinned = true;
}

static bool sync_running_apps(void) {
    zx_handle_t sch = (iris_get_system_channel != NULL) ? iris_get_system_channel() : ZX_HANDLE_INVALID;
    if (sch == ZX_HANDLE_INVALID) return false;

    static uint32_t s_tx = 7200u;
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_LIST_APPS, ++s_tx, 0);
    if (zx_channel_write(sch, 0, &req, sizeof(req), NULL, 0) != ZX_OK) return false;
    zx_signals_t obs = 0;
    if (zx_object_wait_one(sch, ZX_CHANNEL_READABLE, zx_deadline_after(100000000ULL), &obs) != ZX_OK) return false;

    uint8_t rb[sizeof(iris_msg_hdr_t) + 32 * sizeof(iris_sys_app_info_t)] __attribute__((aligned(8)));
    uint32_t ab = 0, ah = 0;
    if (zx_channel_read(sch, 0, rb, NULL, sizeof(rb), 0, &ab, &ah) != ZX_OK || ab < sizeof(iris_msg_hdr_t)) {
        return false;
    }

    size_t count = (ab - sizeof(iris_msg_hdr_t)) / sizeof(iris_sys_app_info_t);
    if (count > 32u) count = 32u;
    const iris_sys_app_info_t* list = (const iris_sys_app_info_t*)(rb + sizeof(iris_msg_hdr_t));

    bool changed = false;
    bool prev_run[16];
    for (size_t i = 0; i < g_tb_count; ++i) {
        prev_run[i] = g_tb_items[i].running;
        g_tb_items[i].running = false;
        g_tb_items[i].running_pid = 0;
    }

    for (size_t a = 0; a < count; ++a) {
        if (strcmp(list[a].path, "/System/Bin/shell") == 0) continue;
        int found = -1;
        for (size_t i = 0; i < g_tb_count; ++i) {
            if (strcmp(g_tb_items[i].bin_path, list[a].path) == 0) {
                found = (int)i;
                break;
            }
        }
        if (found >= 0) {
            g_tb_items[found].running = true;
            g_tb_items[found].running_pid = list[a].pid;
        } else if (g_tb_count < 16u) {
            taskbar_item_t* ni = &g_tb_items[g_tb_count++];
            memset(ni, 0, sizeof(*ni));
            snprintf(ni->bin_path, sizeof(ni->bin_path), "%s", list[a].path);
            if (strstr(list[a].path, "sysmon")) {
                snprintf(ni->app_id, sizeof(ni->app_id), "sysmon");
                snprintf(ni->name, sizeof(ni->name), "Task Manager");
                ni->icon = ICON_MONITOR; ni->accent = METRO_TILE_PURPLE;
            } else if (strstr(list[a].path, "terminal")) {
                snprintf(ni->app_id, sizeof(ni->app_id), "terminal");
                snprintf(ni->name, sizeof(ni->name), "Terminal");
                ni->icon = ICON_TERMINAL; ni->accent = METRO_TILE_COBALT;
            } else if (strstr(list[a].path, "files")) {
                snprintf(ni->app_id, sizeof(ni->app_id), "files");
                snprintf(ni->name, sizeof(ni->name), "Files");
                ni->icon = ICON_FOLDER; ni->accent = METRO_TILE_TEAL;
            } else {
                snprintf(ni->app_id, sizeof(ni->app_id), "%s", list[a].name);
                snprintf(ni->name, sizeof(ni->name), "%s", list[a].name);
                ni->icon = ICON_APPS; ni->accent = METRO_TILE_COBALT;
            }
            ni->pinned = false;
            ni->running = true;
            ni->running_pid = list[a].pid;
            changed = true;
        }
    }

    /* Remove unpinned apps that are no longer running */
    for (size_t i = 0; i < g_tb_count; ) {
        if (!g_tb_items[i].pinned && !g_tb_items[i].running) {
            for (size_t j = i; j + 1 < g_tb_count; ++j) g_tb_items[j] = g_tb_items[j + 1];
            g_tb_count--;
            changed = true;
        } else {
            if (i < 16u && prev_run[i] != g_tb_items[i].running) changed = true;
            ++i;
        }
    }
    return changed;
}

static bool update_clock_and_net(void) {
    char prev_time[16], prev_date[24];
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
    bool apps_changed = sync_running_apps();
    return apps_changed || (prev_net != g_net_online) ||
           (strcmp(prev_time, g_time_str) != 0) || (strcmp(prev_date, g_date_str) != 0);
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

static void request_kill_pid(uint64_t pid) {
    if (pid == 0) return;
    zx_handle_t sch = (iris_get_system_channel != NULL) ? iris_get_system_channel() : ZX_HANDLE_INVALID;
    if (sch == ZX_HANDLE_INVALID) return;
    uint8_t buf[sizeof(iris_msg_hdr_t) + sizeof(iris_sys_kill_app_req_t)] __attribute__((aligned(8)));
    iris_sys_kill_app_req_t* kreq = (iris_sys_kill_app_req_t*)(buf + sizeof(iris_msg_hdr_t));
    kreq->pid = pid;
    iris_msg_hdr_init((iris_msg_hdr_t*)buf, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_KILL_APP, 9202u, sizeof(*kreq));
    zx_channel_write(sch, 0, buf, sizeof(buf), NULL, 0);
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

static void close_tooltip(void) {
    if (g_tooltip.surface_id != 0) shm_surface_destroy(&g_tooltip);
    g_tooltip_text[0] = '\0';
}

static void show_tooltip(int32_t anchor_x, const char* text) {
    if (!text || text[0] == '\0') { close_tooltip(); return; }
    if (strcmp(g_tooltip_text, text) == 0 && g_tooltip.surface_id != 0) return;
    close_tooltip();
    snprintf(g_tooltip_text, sizeof(g_tooltip_text), "%s", text);
    int32_t tw = measure_text(g_face_sans, 11, UI_FONT_WEIGHT_REGULAR, text);
    uint32_t bw = (uint32_t)(tw + 16);
    uint32_t bh = 24u;
    int32_t tx = anchor_x;
    if (tx < 4) tx = 4;
    if (shm_surface_create(&g_tooltip, bw, bh, ZWLR_LAYER_OVERLAY,
                           ZWLR_ANCHOR_LEFT | ZWLR_ANCHOR_BOTTOM, -tx, "tooltip")) {
        fill_rect(g_tooltip.backbuf, bw, bh, 0, 0, bw, bh, 0xFF1F242Du);
        fill_rect(g_tooltip.backbuf, bw, bh, 0, 0, bw, 1, 0xFF3E4654u);
        fill_rect(g_tooltip.backbuf, bw, bh, 0, (int32_t)bh - 1, bw, 1, 0xFF3E4654u);
        fill_rect(g_tooltip.backbuf, bw, bh, 0, 0, 1, bh, 0xFF3E4654u);
        fill_rect(g_tooltip.backbuf, bw, bh, (int32_t)bw - 1, 0, 1, bh, 0xFF3E4654u);
        draw_text_w(g_tooltip.backbuf, bw, bh, g_face_sans, 11, UI_FONT_WEIGHT_REGULAR, 8, 5, text, 0xFFFFFFFFu);
        shm_surface_commit(&g_tooltip);
    }
}

static void close_ctx_menu(void) {
    if (g_ctx_open) {
        shm_surface_destroy(&g_ctx_menu);
        g_ctx_open = false;
        g_ctx_item_idx = -1;
        g_ctx_hover = 0;
        g_ctx_pressed = 0;
    }
}

static void show_transition_screen_and_send(const char* message, uint32_t sys_opcode) {
    close_tooltip();
    close_ctx_menu();
    if (g_launcher_open) {
        shm_surface_destroy(&g_launcher);
        g_launcher_open = false;
    }

    static const int32_t k_dx[12] = {  0,  9, 16, 18, 16,  9,  0, -9, -16, -18, -16, -9 };
    static const int32_t k_dy[12] = { -18, -16, -9, 0, 9, 16, 18, 16,  9,  0,  -9, -16 };

    shm_surface_t curtain;
    bool is_power_off = (sys_opcode == IRIS_SYS_OP_SHUTDOWN || sys_opcode == IRIS_SYS_OP_REBOOT);
    if (shm_surface_create(&curtain, g_out_w, g_out_h, ZWLR_LAYER_OVERLAY,
                           ZWLR_ANCHOR_TOP | ZWLR_ANCHOR_LEFT, 0, "transition")) {
        int32_t tw = measure_text(g_face_sans, UI_FONT_SIZE_DISPLAY, UI_FONT_WEIGHT_LIGHT, message);
        int32_t cx = (int32_t)curtain.w / 2;
        int32_t cy = (int32_t)curtain.h / 2;

        int frames = is_power_off ? 38 : 25;
        for (int f = 0; f < frames; ++f) {
            fill_rect(curtain.backbuf, curtain.w, curtain.h, 0, 0, curtain.w, curtain.h, UI_COLOR_ACCENT);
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
            draw_text(curtain.backbuf, curtain.w, curtain.h, g_face_sans,
                      UI_FONT_SIZE_DISPLAY, cx - tw / 2, cy + 8, message, 0xFFFFFFFFu);
            shm_surface_commit(&curtain);
            wl_display_roundtrip(g_dpy);
            zx_nanosleep(zx_deadline_after(40000000ULL));
        }

        if (is_power_off) {
            fill_rect(curtain.backbuf, curtain.w, curtain.h, 0, 0, curtain.w, curtain.h, 0xFF000000u);
            shm_surface_commit(&curtain);
            wl_display_roundtrip(g_dpy);
            zx_nanosleep(zx_deadline_after(350000000ULL));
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

/* ==============================================================================
 * Taskbar, Context Menu & Start Menu Rendering
 * ============================================================================== */

static void render_bar(void) {
    if (!g_bar.backbuf) return;
    uint32_t w = g_bar.w;
    uint32_t h = g_bar.h;
    uint32_t* buf = g_bar.backbuf;

    fill_rect(buf, w, h, 0, 0, w, h, METRO_BAR_BG);

    /* Left: 48px Start button */
    bool hover_start = (g_bar_hover == 1);
    bool act_start   = (g_bar_pressed == 1 && hover_start);
    if (g_launcher_open || hover_start) {
        uint32_t bg = act_start ? 0xFF005A9Eu : (g_launcher_open ? METRO_TILE_COBALT : METRO_BAR_HOVER);
        fill_rect(buf, w, h, 0, 0, 48, h, bg);
    }
    draw_icon(buf, w, h, ICON_APPS, 20, 14, act_start ? 13 : 12, 0xFFFFFFFFu);

    /* Dynamic taskbar items (pinned + running, with running underline ONLY when open!) */
    for (size_t i = 0; i < g_tb_count; ++i) {
        int32_t ix = 52 + (int32_t)(i * 50u);
        int id = 10 + (int)i;
        bool hov = (g_bar_hover == id);
        bool act = (g_bar_pressed == id && hov);
        if (act)                     fill_rect(buf, w, h, ix, 0, 48, h, 0xFF333B48u);
        else if (hov)                fill_rect(buf, w, h, ix, 0, 48, h, METRO_BAR_HOVER);
        else if (g_tb_items[i].running) fill_rect(buf, w, h, ix, 0, 48, h, 0xFF1A1F28u);

        draw_icon(buf, w, h, g_tb_items[i].icon, 20, ix + 14, act ? 13 : 12, 0xFFFFFFFFu);
        if (g_tb_items[i].running) {
            fill_rect(buf, w, h, ix + 4, (int32_t)h - 2, 40, 2, g_tb_items[i].accent);
        }
    }

    /* Right tray flushed cleanly to the right edge (no empty gap!) */
    int32_t clk_x = (int32_t)w - 54;
    if (g_bar_hover == 51) fill_rect(buf, w, h, clk_x - 6, 0, 60, h, METRO_BAR_HOVER);
    draw_text_w(buf, w, h, g_face_sans, UI_FONT_SIZE_CAPTION, UI_FONT_WEIGHT_SEMIBOLD,
                clk_x, 8, g_time_str, 0xFFFFFFFFu);
    draw_text_w(buf, w, h, g_face_sans, 11, UI_FONT_WEIGHT_LIGHT,
                clk_x, 23, g_date_str, 0xFFB8C0CCu);

    int32_t net_x = clk_x - 36;
    if (g_bar_hover == 50) fill_rect(buf, w, h, net_x - 6, 0, 30, h, METRO_BAR_HOVER);
    draw_icon(buf, w, h, ICON_NETWORK, 18, net_x, 13, 0xFFFFFFFFu);
    fill_rect(buf, w, h, net_x + 15, 11, 5, 5, g_net_online ? UI_COLOR_SUCCESS : UI_COLOR_DANGER);

    shm_surface_commit(&g_bar);
}

static void render_ctx_menu(void) {
    if (!g_ctx_open || !g_ctx_menu.backbuf || g_ctx_item_idx < 0 || (size_t)g_ctx_item_idx >= g_tb_count) return;
    uint32_t w = g_ctx_menu.w;
    uint32_t h = g_ctx_menu.h;
    uint32_t* buf = g_ctx_menu.backbuf;
    const taskbar_item_t* it = &g_tb_items[g_ctx_item_idx];

    fill_rect(buf, w, h, 0, 0, w, h, METRO_MENU_BG);
    fill_rect(buf, w, h, 0, 0, w, 1, METRO_MENU_BORDER);
    fill_rect(buf, w, h, 0, (int32_t)h - 1, w, 1, METRO_MENU_BORDER);
    fill_rect(buf, w, h, 0, 0, 1, h, METRO_MENU_BORDER);
    fill_rect(buf, w, h, (int32_t)w - 1, 0, 1, h, METRO_MENU_BORDER);

    /* Row 1 (y = 4..36): Pin / Unpin */
    if (g_ctx_hover == 1) fill_rect(buf, w, h, 1, 4, w - 2, 32, (g_ctx_pressed == 1) ? 0xFF303846u : METRO_BAR_HOVER);
    draw_text(buf, w, h, g_face_sans, 13, 14, 12, it->pinned ? "Unpin from taskbar" : "Pin to taskbar", 0xFFFFFFFFu);

    /* Row 2 (y = 36..68): Close window (if running) */
    if (it->running) {
        if (g_ctx_hover == 2) fill_rect(buf, w, h, 1, 36, w - 2, 32, (g_ctx_pressed == 2) ? 0xFF991B1Bu : UI_COLOR_DANGER);
        draw_text(buf, w, h, g_face_sans, 13, 14, 44, "Close window", 0xFFFFFFFFu);
    }
    shm_surface_commit(&g_ctx_menu);
}

static void open_ctx_menu(int item_idx) {
    close_tooltip();
    close_ctx_menu();
    if (item_idx < 0 || (size_t)item_idx >= g_tb_count) return;
    if (g_launcher_open) {
        shm_surface_destroy(&g_launcher);
        g_launcher_open = false;
        render_bar();
    }
    int32_t mx = 52 + item_idx * 50;
    uint32_t mh = g_tb_items[item_idx].running ? 72u : 40u;
    if (shm_surface_create(&g_ctx_menu, 170u, mh, ZWLR_LAYER_OVERLAY,
                           ZWLR_ANCHOR_LEFT | ZWLR_ANCHOR_BOTTOM, -mx, "ctxmenu")) {
        g_ctx_open = true;
        g_ctx_item_idx = item_idx;
        render_ctx_menu();
    }
}

static void render_metro_tile(uint32_t* buf, uint32_t w, uint32_t h,
                              int32_t tx, int32_t ty, uint32_t color, uint32_t press_color,
                              uint32_t icon, const char* label, int id) {
    bool hov = (g_menu_hover_id == id);
    bool act = (g_menu_pressed_id == id && hov);
    int32_t inset = act ? 3 : 0;
    if (hov && !act) fill_rect(buf, w, h, tx - 2, ty - 2, 104, 104, 0xFFFFFFFFu);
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

    fill_rect(buf, w, h, 0, 0, w, h, METRO_MENU_BG);
    fill_rect(buf, w, h, 0, 0, w, 1, METRO_MENU_BORDER);
    fill_rect(buf, w, h, (int32_t)w - 1, 0, 1, h, METRO_MENU_BORDER);

    draw_text(buf, w, h, g_face_sans, 12, 16, 18, "Most used", 0xFF9AA3B2u);

    if (g_menu_hover_id == 1) fill_rect(buf, w, h, 0, 42, 210, 40, (g_menu_pressed_id == 1) ? 0xFF303846u : METRO_BAR_HOVER);
    fill_rect(buf, w, h, 16, 48, 28, 28, METRO_TILE_COBALT);
    draw_icon(buf, w, h, ICON_TERMINAL, 16, 22, 54, 0xFFFFFFFFu);
    draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 54, 55, "Terminal", 0xFFFFFFFFu);

    if (g_menu_hover_id == 6) fill_rect(buf, w, h, 0, 82, 210, 40, (g_menu_pressed_id == 6) ? 0xFF303846u : METRO_BAR_HOVER);
    fill_rect(buf, w, h, 16, 88, 28, 28, METRO_TILE_TEAL);
    draw_icon(buf, w, h, ICON_FOLDER, 16, 22, 94, 0xFFFFFFFFu);
    draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 54, 95, "Files", 0xFFFFFFFFu);

    if (g_menu_hover_id == 7) fill_rect(buf, w, h, 0, 122, 210, 40, (g_menu_pressed_id == 7) ? 0xFF303846u : METRO_BAR_HOVER);
    fill_rect(buf, w, h, 16, 128, 28, 28, METRO_TILE_PURPLE);
    draw_icon(buf, w, h, ICON_MONITOR, 16, 22, 134, 0xFFFFFFFFu);
    draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 54, 135, "Task Manager", 0xFFFFFFFFu);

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

    draw_text(buf, w, h, g_face_sans, 13, 228, 18, "Applications", 0xFFFFFFFFu);
    render_metro_tile(buf, w, h, 228, 48, METRO_TILE_COBALT, 0xFF005A9Eu, ICON_TERMINAL, "Terminal",     2);
    render_metro_tile(buf, w, h, 336, 48, METRO_TILE_TEAL,   0xFF006155u, ICON_FOLDER,   "Files",        8);
    render_metro_tile(buf, w, h, 444, 48, METRO_TILE_PURPLE, 0xFF421F69u, ICON_MONITOR,  "Task Manager", 9);

    shm_surface_commit(&g_launcher);
}

static void toggle_launcher(void) {
    close_tooltip();
    close_ctx_menu();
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
 * Wayland Client Callbacks (Drag-to-Reorder, Right-Click Menu, Hover Tooltips)
 * ============================================================================== */

static void on_output_mode(void* user, uint32_t w, uint32_t h) {
    (void)user;
    if (w > 0 && h > 0) { g_out_w = w; g_out_h = h; }
}

static int bar_hit_test(int32_t x, int32_t y) {
    if (y < 0 || y >= (int32_t)g_bar.h || x < 0 || x >= (int32_t)g_bar.w) return 0;
    if (x < 48) return 1; /* Start */
    for (size_t i = 0; i < g_tb_count; ++i) {
        int32_t ix = 52 + (int32_t)(i * 50u);
        if (x >= ix && x < ix + 48) return 10 + (int)i;
    }
    int32_t clk_x = (int32_t)g_bar.w - 54;
    if (x >= clk_x - 6) return 51; /* Clock */
    if (x >= clk_x - 42 && x < clk_x - 12) return 50; /* Network */
    return 0;
}

static int menu_hit_test(int32_t x, int32_t y) {
    if (x < 0 || x >= (int32_t)g_launcher.w || y < 0 || y >= (int32_t)g_launcher.h) return 0;
    int32_t h = (int32_t)g_launcher.h;
    if (x < 210) {
        if (y >= 42  && y < 82)  return 1;
        if (y >= 82  && y < 122) return 6;
        if (y >= 122 && y < 162) return 7;
        if (y >= h - 116 && y < h - 80) return 3;
        if (y >= h - 80  && y < h - 44) return 4;
        if (y >= h - 44  && y < h - 8)  return 5;
    } else if (y >= 48 && y < 148) {
        if (x >= 228 && x < 328) return 2;
        if (x >= 336 && x < 436) return 8;
        if (x >= 444 && x < 544) return 9;
    }
    return 0;
}

static void update_bar_tooltip(int hit) {
    if (g_launcher_open || g_ctx_open || g_drag_idx >= 0 || hit == 0) {
        close_tooltip();
        return;
    }
    if (hit == 1) {
        show_tooltip(4, "Start");
    } else if (hit >= 10 && (size_t)(hit - 10) < g_tb_count) {
        int idx = hit - 10;
        show_tooltip(52 + idx * 50, g_tb_items[idx].name);
    } else if (hit == 50) {
        show_tooltip((int32_t)g_bar.w - 140, g_net_online ? "Network: Connected" : "Network: Offline");
    } else if (hit == 51) {
        show_tooltip((int32_t)g_bar.w - 90, g_date_str[0] ? g_date_str : g_time_str);
    } else {
        close_tooltip();
    }
}

static void on_pointer_motion(void* user, uint32_t sid, int32_t x, int32_t y) {
    (void)user;
    if (sid == g_bar.surface_id) {
        /* Drag-to-reorder taskbar items when holding left button */
        if (g_drag_idx >= 0 && (size_t)g_drag_idx < g_tb_count) {
            int32_t dx = x - g_drag_start_x;
            if (dx >= 28 && (size_t)(g_drag_idx + 1) < g_tb_count) {
                taskbar_item_t tmp = g_tb_items[g_drag_idx];
                g_tb_items[g_drag_idx] = g_tb_items[g_drag_idx + 1];
                g_tb_items[g_drag_idx + 1] = tmp;
                g_drag_idx++;
                g_bar_pressed = 10 + g_drag_idx;
                g_bar_hover   = 10 + g_drag_idx;
                g_drag_start_x = x;
                g_drag_moved = true;
                render_bar();
                return;
            } else if (dx <= -28 && g_drag_idx > 0) {
                taskbar_item_t tmp = g_tb_items[g_drag_idx];
                g_tb_items[g_drag_idx] = g_tb_items[g_drag_idx - 1];
                g_tb_items[g_drag_idx - 1] = tmp;
                g_drag_idx--;
                g_bar_pressed = 10 + g_drag_idx;
                g_bar_hover   = 10 + g_drag_idx;
                g_drag_start_x = x;
                g_drag_moved = true;
                render_bar();
                return;
            }
        }
        int nz = bar_hit_test(x, y);
        if (nz != g_bar_hover) {
            g_bar_hover = nz;
            render_bar();
            update_bar_tooltip(nz);
        }
    } else if (g_launcher_open && sid == g_launcher.surface_id) {
        int nh = menu_hit_test(x, y);
        if (nh != g_menu_hover_id) {
            g_menu_hover_id = nh;
            render_launcher();
        }
    } else if (g_ctx_open && sid == g_ctx_menu.surface_id) {
        int ch = 0;
        if (x >= 0 && x < (int32_t)g_ctx_menu.w) {
            if (y >= 4 && y < 36) ch = 1;
            else if (y >= 36 && y < 68 && g_ctx_item_idx >= 0 && g_tb_items[g_ctx_item_idx].running) ch = 2;
        }
        if (ch != g_ctx_hover) {
            g_ctx_hover = ch;
            render_ctx_menu();
        }
    }
}

static void on_pointer_button(void* user, uint32_t sid, uint32_t button, uint32_t state,
                              int32_t x, int32_t y) {
    (void)user;
    bool is_right = (button == 0x111u);

    if (sid == g_bar.surface_id) {
        int hit = bar_hit_test(x, y);
        if (is_right) {
            if (state == 0u && hit >= 10 && (size_t)(hit - 10) < g_tb_count) {
                open_ctx_menu(hit - 10);
            }
            return;
        }
        close_ctx_menu();
        g_bar_hover = hit;
        if (state == 1u) {
            g_bar_pressed = hit;
            if (hit >= 10 && (size_t)(hit - 10) < g_tb_count) {
                g_drag_idx = hit - 10;
                g_drag_start_x = x;
                g_drag_moved = false;
            }
            close_tooltip();
            render_bar();
        } else {
            int pressed = g_bar_pressed;
            bool was_drag = g_drag_moved;
            g_bar_pressed = 0;
            g_drag_idx = -1;
            g_drag_moved = false;
            render_bar();
            if (!was_drag && pressed != 0 && hit == pressed) {
                if (hit == 1) {
                    toggle_launcher();
                } else if (hit >= 10 && (size_t)(hit - 10) < g_tb_count) {
                    if (g_launcher_open) toggle_launcher();
                    request_spawn_app(g_tb_items[hit - 10].app_id, g_tb_items[hit - 10].bin_path);
                }
            }
        }
    } else if (g_ctx_open && sid == g_ctx_menu.surface_id) {
        if (is_right) return;
        int hit = 0;
        if (x >= 0 && x < (int32_t)g_ctx_menu.w) {
            if (y >= 4 && y < 36) hit = 1;
            else if (y >= 36 && y < 68 && g_ctx_item_idx >= 0 && g_tb_items[g_ctx_item_idx].running) hit = 2;
        }
        g_ctx_hover = hit;
        if (state == 1u) {
            g_ctx_pressed = hit;
            render_ctx_menu();
        } else {
            int prev = g_ctx_pressed;
            int idx  = g_ctx_item_idx;
            close_ctx_menu();
            if (prev != 0 && hit == prev && idx >= 0 && (size_t)idx < g_tb_count) {
                if (hit == 1) {
                    g_tb_items[idx].pinned = !g_tb_items[idx].pinned;
                    if (!g_tb_items[idx].pinned && !g_tb_items[idx].running) {
                        for (size_t j = (size_t)idx; j + 1 < g_tb_count; ++j) g_tb_items[j] = g_tb_items[j + 1];
                        g_tb_count--;
                    }
                    render_bar();
                } else if (hit == 2 && g_tb_items[idx].running_pid != 0) {
                    request_kill_pid(g_tb_items[idx].running_pid);
                    sync_running_apps();
                    render_bar();
                }
            }
        }
    } else if (g_launcher_open && sid == g_launcher.surface_id) {
        if (is_right) return;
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
    init_default_taskbar_items();
    update_clock_and_net();

    if (!shm_surface_create(&g_bar, g_out_w, UI_TASKBAR_H, ZWLR_LAYER_TOP,
                            ZWLR_ANCHOR_BOTTOM | ZWLR_ANCHOR_LEFT | ZWLR_ANCHOR_RIGHT,
                            (int32_t)UI_TASKBAR_H, "shell-taskbar")) {
        log_status(STATUS_FAIL, "shell", "Failed to create Wayland layer-shell taskbar surface.");
        wl_display_disconnect(g_dpy);
        return 1;
    }
    render_bar();
    log_status(STATUS_OKAY, "shell", "Standalone Modern UI shell active (%ux%u).", g_out_w, g_out_h);

    struct pollfd pfd;
    pfd.fd     = wl_display_get_fd(g_dpy);
    pfd.events = POLLIN;

    while (g_running) {
        pfd.revents = 0;
        int rc = poll(&pfd, 1, 300);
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

    close_tooltip();
    close_ctx_menu();
    if (g_launcher_open) shm_surface_destroy(&g_launcher);
    shm_surface_destroy(&g_bar);
    wl_display_disconnect(g_dpy);
    return 0;
}
