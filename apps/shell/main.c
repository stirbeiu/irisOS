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
#include <sys/stat.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <math.h>

#include <zircon/types.h>
#include <zircon/syscalls.h>

extern zx_handle_t iris_get_system_channel(void) __attribute__((weak));
extern zx_handle_t iris_get_net_channel(void) __attribute__((weak));
extern zx_handle_t iris_get_fs_channel(void) __attribute__((weak));

#define ICON_APPS       0xE5C3u
#define ICON_TERMINAL   0xEB8Eu
#define ICON_FOLDER     0xE2C7u
#define ICON_MONITOR    0xE8E5u
#define ICON_NETWORK    0xE30Cu
#define ICON_POWER      0xE8ACu
#define ICON_RESTART    0xE5D5u
#define ICON_LOGOUT     0xE9BAu
#define ICON_USER       0xE7FDu
#define ICON_SETTINGS   0xE8B8u

#define METRO_BAR_BG      0xFF101216u
#define METRO_BAR_HOVER   0xFF232832u
#define METRO_MENU_BG     0xFF171B22u
#define METRO_MENU_BORDER 0xFF2B313Cu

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
static shm_surface_t g_win_menu    = {0};
static shm_surface_t g_tooltip     = {0};
static shm_surface_t g_err_dialog  = {0};
static bool          g_launcher_open = false;
static bool          g_ctx_open    = false;
static bool          g_win_menu_open = false;
static int           g_win_menu_item_idx = -1;
static int           g_win_menu_hover = -1;
static int           g_win_menu_pressed = -1;
static wl_win_summary_t g_win_menu_entries[16];
static size_t        g_win_menu_count = 0;
static wl_win_summary_t g_wl_wins[24];
static uint32_t      g_wl_win_count = 0;
static bool          g_err_open    = false;
static char          g_err_title[64]  = "";
static char          g_err_reason[128] = "";
static char          g_err_detail[160] = "";
static int           g_err_hover   = 0; /* 1 = OK, 2 = Close X */
static int           g_err_pressed = 0;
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
static uint32_t*     g_launcher_base   = NULL;

/* Delayed fade-in / fade-out tooltip state */
static char          g_tooltip_text[64]     = "";
static char          g_tip_pending_text[64] = "";
static int32_t       g_tip_pending_x        = 0;
static uint64_t      g_tip_hover_start_ns   = 0;
static uint32_t      g_tip_alpha            = 0; /* 0..255 */
static bool          g_tip_want_visible     = false;
static uint32_t*     g_tip_src_buf          = NULL;

/* Active user profile & dynamic per-user Cosmo accent color */
static iris_user_profile_info_t g_profile;
static bool                     g_has_profile = false;
static uint32_t                 g_user_accent = UI_COLOR_ACCENT;

static uint32_t darken_color(uint32_t argb, uint32_t pct) {
    uint32_t scale = (pct < 100u) ? (100u - pct) : 0u;
    uint32_t r = (((argb >> 16) & 0xFFu) * scale) / 100u;
    uint32_t g = (((argb >> 8)  & 0xFFu) * scale) / 100u;
    uint32_t b = ((argb & 0xFFu) * scale) / 100u;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static bool refresh_user_accent(void) {
    static time_t s_last_mtime = -1;
    static off_t  s_last_size  = -1;
    static char   s_last_path[128] = "";

    uint32_t prev = g_user_accent;
    if (!g_has_profile || g_profile.home_dir[0] == '\0') return false;
    char path[128];
    snprintf(path, sizeof(path), "%s/.theme.conf", g_profile.home_dir);

    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (strcmp(path, s_last_path) == 0 && st.st_mtime == s_last_mtime && st.st_size == s_last_size) {
        return false;
    }

    FILE* f = fopen(path, "r");
    if (!f) return false;
    char line[64];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "accent=", 7) == 0) {
            unsigned long v = strtoul(line + 7, NULL, 16);
            if (v != 0) g_user_accent = 0xFF000000u | (uint32_t)(v & 0x00FFFFFFu);
        }
    }
    fclose(f);
    snprintf(s_last_path, sizeof(s_last_path), "%s", path);
    s_last_mtime = st.st_mtime;
    s_last_size  = st.st_size;
    return g_user_accent != prev;
}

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

static void shm_surface_commit_rect(shm_surface_t* s, int32_t dx, int32_t dy, uint32_t dw, uint32_t dh) {
    if (!s || s->surface_id == 0 || !s->backbuf || !s->pixels) return;
    if (dx < 0) { dw = ((int32_t)dw + dx > 0) ? (uint32_t)((int32_t)dw + dx) : 0u; dx = 0; }
    if (dy < 0) { dh = ((int32_t)dh + dy > 0) ? (uint32_t)((int32_t)dh + dy) : 0u; dy = 0; }
    if ((uint32_t)dx >= s->w || (uint32_t)dy >= s->h || dw == 0 || dh == 0) return;
    if ((uint32_t)dx + dw > s->w) dw = s->w - (uint32_t)dx;
    if ((uint32_t)dy + dh > s->h) dh = s->h - (uint32_t)dy;
    for (uint32_t r = 0; r < dh; ++r) {
        size_t off = ((size_t)dy + r) * s->w + (size_t)dx;
        memcpy(s->pixels + off, s->backbuf + off, (size_t)dw * sizeof(uint32_t));
    }
    wl_surface_attach(g_dpy, s->surface_id, s->buf_id, 0, 0);
    wl_surface_damage(g_dpy, s->surface_id, dx, dy, (int32_t)dw, (int32_t)dh);
    wl_surface_commit(g_dpy, s->surface_id);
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

static void add_known_pinned_app(const char* app_id) {
    if (g_tb_count >= 16u || !app_id || app_id[0] == '\0') return;
    for (size_t i = 0; i < g_tb_count; ++i) {
        if (strcmp(g_tb_items[i].app_id, app_id) == 0) return;
    }
    taskbar_item_t* it = &g_tb_items[g_tb_count];
    memset(it, 0, sizeof(*it));
    if (strcmp(app_id, "terminal") == 0) {
        snprintf(it->app_id, sizeof(it->app_id), "terminal");
        snprintf(it->name, sizeof(it->name), "Terminal");
        snprintf(it->bin_path, sizeof(it->bin_path), "/System/Bin/terminal");
        it->icon = ICON_TERMINAL; it->pinned = true;
        g_tb_count++;
    } else if (strcmp(app_id, "files") == 0) {
        snprintf(it->app_id, sizeof(it->app_id), "files");
        snprintf(it->name, sizeof(it->name), "Files");
        snprintf(it->bin_path, sizeof(it->bin_path), "/System/Bin/files");
        it->icon = ICON_FOLDER; it->pinned = true;
        g_tb_count++;
    } else if (strcmp(app_id, "sysmon") == 0) {
        snprintf(it->app_id, sizeof(it->app_id), "sysmon");
        snprintf(it->name, sizeof(it->name), "Task Manager");
        snprintf(it->bin_path, sizeof(it->bin_path), "/System/Bin/sysmon");
        it->icon = ICON_MONITOR; it->pinned = true;
        g_tb_count++;
    } else if (strcmp(app_id, "settings") == 0) {
        snprintf(it->app_id, sizeof(it->app_id), "settings");
        snprintf(it->name, sizeof(it->name), "Settings");
        snprintf(it->bin_path, sizeof(it->bin_path), "/System/Bin/settings");
        it->icon = ICON_SETTINGS; it->pinned = true;
        g_tb_count++;
    }
}

static void query_active_user_profile(void) {
    memset(&g_profile, 0, sizeof(g_profile));
    g_has_profile = false;
    zx_handle_t fch = (iris_get_fs_channel != NULL) ? iris_get_fs_channel() : ZX_HANDLE_INVALID;
    if (fch == ZX_HANDLE_INVALID) return;

    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_FS, IRIS_FS_OP_GET_ACTIVE_USER, 7100u, 0);
    if (zx_channel_write(fch, 0, &req, sizeof(req), NULL, 0) != ZX_OK) return;

    zx_signals_t obs = 0;
    if (zx_object_wait_one(fch, ZX_CHANNEL_READABLE, zx_deadline_after(1000000000ULL), &obs) != ZX_OK) return;

    uint8_t rb[sizeof(iris_msg_hdr_t) + sizeof(iris_user_profile_info_t)] __attribute__((aligned(8)));
    uint32_t ab = 0, ah = 0;
    if (zx_channel_read(fch, 0, rb, NULL, sizeof(rb), 0, &ab, &ah) == ZX_OK && ab >= sizeof(rb)) {
        const iris_msg_hdr_t* rep = (const iris_msg_hdr_t*)rb;
        if (rep->status == ZX_OK) {
            memcpy(&g_profile, rb + sizeof(iris_msg_hdr_t), sizeof(g_profile));
            g_has_profile = (g_profile.home_dir[0] != '\0');
        }
    }
}

static void save_taskbar_config(void) {
    if (!g_has_profile || g_profile.home_dir[0] == '\0') return;
    /* Stored inside the user's isolated home mount (encrypted vault for Admin/Standard,
     * ephemeral RAMFS wiped on logout for Guest) — zero per-account special cases. */
    char path[128];
    snprintf(path, sizeof(path), "%s/.taskbar.conf", g_profile.home_dir);
    FILE* f = fopen(path, "w");
    if (!f) return;
    for (size_t i = 0; i < g_tb_count; ++i) {
        if (g_tb_items[i].pinned) {
            fprintf(f, "%s\n", g_tb_items[i].app_id);
        }
    }
    fclose(f);
}

static void init_default_taskbar_items(void) {
    g_tb_count = 0;
    if (g_has_profile && g_profile.home_dir[0] != '\0') {
        char path[128];
        snprintf(path, sizeof(path), "%s/.taskbar.conf", g_profile.home_dir);
        FILE* f = fopen(path, "r");
        if (f) {
            char line[64];
            while (fgets(line, sizeof(line), f)) {
                size_t len = strlen(line);
                while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' || line[len - 1] == ' ')) {
                    line[--len] = '\0';
                }
                add_known_pinned_app(line);
            }
            fclose(f);
            if (g_tb_count > 0) return;
        }
    }
    add_known_pinned_app("terminal");
    add_known_pinned_app("files");
}

static uint32_t g_sys_txid = 7200u;

static bool sys_wait_reply(zx_handle_t sch, uint32_t expected_txid,
                           void* out_buf, size_t out_cap, uint32_t* out_bytes,
                           uint64_t timeout_ns) {
    uint64_t deadline = zx_clock_get_monotonic() + timeout_ns;
    for (;;) {
        uint64_t now = zx_clock_get_monotonic();
        if (now >= deadline) return false;
        zx_signals_t obs = 0;
        if (zx_object_wait_one(sch, ZX_CHANNEL_READABLE, deadline, &obs) != ZX_OK) return false;
        uint32_t ab = 0, ah = 0;
        zx_handle_t drop_h[4] = {0};
        zx_status_t st = zx_channel_read(sch, 0, out_buf, drop_h, (uint32_t)out_cap, 4u, &ab, &ah);
        for (uint32_t i = 0; i < ah && i < 4u; ++i) {
            if (drop_h[i] != ZX_HANDLE_INVALID) zx_handle_close(drop_h[i]);
        }
        if (st != ZX_OK || ab < sizeof(iris_msg_hdr_t)) return false;
        const iris_msg_hdr_t* hdr = (const iris_msg_hdr_t*)out_buf;
        if (hdr->txid == expected_txid) {
            if (out_bytes) *out_bytes = ab;
            return true;
        }
    }
}

static bool sync_running_apps(void) {
    zx_handle_t sch = (iris_get_system_channel != NULL) ? iris_get_system_channel() : ZX_HANDLE_INVALID;
    if (sch == ZX_HANDLE_INVALID) return false;

    uint32_t tx = ++g_sys_txid;
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_LIST_APPS, tx, 0);
    if (zx_channel_write(sch, 0, &req, sizeof(req), NULL, 0) != ZX_OK) return false;

    uint8_t rb[sizeof(iris_msg_hdr_t) + 32 * sizeof(iris_sys_app_info_t)] __attribute__((aligned(8)));
    uint32_t ab = 0;
    if (!sys_wait_reply(sch, tx, rb, sizeof(rb), &ab, 150000000ULL)) {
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
                ni->icon = ICON_MONITOR;
            } else if (strstr(list[a].path, "settings")) {
                snprintf(ni->app_id, sizeof(ni->app_id), "settings");
                snprintf(ni->name, sizeof(ni->name), "Settings");
                ni->icon = ICON_SETTINGS;
            } else if (strstr(list[a].path, "terminal")) {
                snprintf(ni->app_id, sizeof(ni->app_id), "terminal");
                snprintf(ni->name, sizeof(ni->name), "Terminal");
                ni->icon = ICON_TERMINAL;
            } else if (strstr(list[a].path, "files")) {
                snprintf(ni->app_id, sizeof(ni->app_id), "files");
                snprintf(ni->name, sizeof(ni->name), "Files");
                ni->icon = ICON_FOLDER;
            } else {
                snprintf(ni->app_id, sizeof(ni->app_id), "%s", list[a].name);
                snprintf(ni->name, sizeof(ni->name), "%s", list[a].name);
                ni->icon = ICON_APPS;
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

static void close_err_dialog(void) {
    if (g_err_open) {
        shm_surface_destroy(&g_err_dialog);
        g_err_open    = false;
        g_err_hover   = 0;
        g_err_pressed = 0;
    }
}

static void render_err_dialog(void) {
    if (!g_err_open || !g_err_dialog.backbuf) return;
    uint32_t* p = g_err_dialog.backbuf;
    uint32_t  w = g_err_dialog.w;
    uint32_t  h = g_err_dialog.h;

    /* Crisp Cosmo Metro surface + 1px border */
    fill_rect(p, w, h, 0, 0, w, h, UI_COLOR_BG_CANVAS);
    fill_rect(p, w, h, 0, 0, w, 1, 0xFFB8B8B8u);
    fill_rect(p, w, h, 0, (int32_t)h - 1, w, 1, 0xFFB8B8B8u);
    fill_rect(p, w, h, 0, 0, 1, h, 0xFFB8B8B8u);
    fill_rect(p, w, h, (int32_t)w - 1, 0, 1, h, 0xFFB8B8B8u);

    /* Title bar (36px) */
    fill_rect(p, w, h, 1, 1, w - 2, 35, UI_COLOR_BG_CANVAS);
    fill_rect(p, w, h, 1, 36, w - 2, 1, UI_COLOR_BORDER);
    draw_text_w(p, w, h, g_face_sans, 13, UI_FONT_WEIGHT_REGULAR, 14, 11,
                "Application Error", UI_COLOR_TEXT_PRIMARY);

    /* Close 'X' button */
    uint32_t xbg = (g_err_pressed == 2) ? 0xFFC8002Eu
                 : (g_err_hover   == 2) ? UI_COLOR_DANGER
                                        : UI_COLOR_BG_CANVAS;
    uint32_t xfg = (g_err_hover == 2 || g_err_pressed == 2) ? 0xFFFFFFFFu : UI_COLOR_TEXT_PRIMARY;
    fill_rect(p, w, h, (int32_t)w - 37, 1, 36, 35, xbg);
    draw_text_w(p, w, h, g_face_sans, 14, UI_FONT_WEIGHT_REGULAR, (int32_t)w - 23, 10, "x", xfg);

    /* Red square '!' badge + bold heading */
    fill_rect(p, w, h, 20, 54, 24, 24, UI_COLOR_DANGER);
    draw_text_w(p, w, h, g_face_sans, 16, UI_FONT_WEIGHT_BOLD, 30, 56, "!", 0xFFFFFFFFu);
    draw_text_w(p, w, h, g_face_sans, 15, UI_FONT_WEIGHT_SEMIBOLD, 54, 57,
                g_err_title, UI_COLOR_TEXT_PRIMARY);

    /* Details card */
    fill_rect(p, w, h, 20, 90, w - 40, 74, UI_COLOR_BG_SURFACE);
    fill_rect(p, w, h, 20, 90, w - 40, 1, UI_COLOR_BORDER);
    fill_rect(p, w, h, 20, 163, w - 40, 1, UI_COLOR_BORDER);
    fill_rect(p, w, h, 20, 90, 1, 74, UI_COLOR_BORDER);
    fill_rect(p, w, h, (int32_t)w - 21, 90, 1, 74, UI_COLOR_BORDER);
    draw_text_w(p, w, h, g_face_sans, 13, UI_FONT_WEIGHT_REGULAR, 32, 104,
                g_err_reason, UI_COLOR_TEXT_PRIMARY);
    draw_text_w(p, w, h, g_face_sans, 12, UI_FONT_WEIGHT_REGULAR, 32, 132,
                g_err_detail, UI_COLOR_TEXT_SECONDARY);

    /* Cosmo primary OK button */
    int32_t bx = (int32_t)w - 108;
    int32_t by = (int32_t)h - 46;
    uint32_t bbg = (g_err_pressed == 1) ? darken_color(g_user_accent, 22u)
                 : (g_err_hover   == 1) ? darken_color(g_user_accent, 12u)
                                        : g_user_accent;
    fill_rect(p, w, h, bx, by, 88, 30, bbg);
    draw_text_w(p, w, h, g_face_sans, 13, UI_FONT_WEIGHT_SEMIBOLD, bx + 34, by + 7,
                "OK", 0xFFFFFFFFu);

    shm_surface_commit(&g_err_dialog);
}

static void open_err_dialog(const char* app_name, const char* bin_path, zx_status_t st) {
    close_err_dialog();
    snprintf(g_err_title, sizeof(g_err_title), "Unable to open %s",
             (app_name && app_name[0]) ? app_name : "application");
    if (st == ZX_ERR_NOT_FOUND) {
        snprintf(g_err_reason, sizeof(g_err_reason), "The application file could not be found.");
    } else if (st == ZX_ERR_NO_MEMORY) {
        snprintf(g_err_reason, sizeof(g_err_reason), "Not enough free memory to start this application.");
    } else if (st == ZX_ERR_ACCESS_DENIED) {
        snprintf(g_err_reason, sizeof(g_err_reason), "Permission was denied to start this application.");
    } else if (st == ZX_ERR_TIMED_OUT) {
        snprintf(g_err_reason, sizeof(g_err_reason), "The system did not respond in time.");
    } else {
        snprintf(g_err_reason, sizeof(g_err_reason), "The application could not be started.");
    }
    snprintf(g_err_detail, sizeof(g_err_detail), "Program: %s",
             (bin_path && bin_path[0]) ? bin_path : "(unknown)");

    if (shm_surface_create(&g_err_dialog, 440u, 224u, ZWLR_LAYER_OVERLAY, 0u, 0, "app-error")) {
        g_err_open    = true;
        g_err_hover   = 0;
        g_err_pressed = 0;
        render_err_dialog();
    }
}

static const char* friendly_app_name(const char* app_id) {
    if (!app_id) return "Application";
    if (strcmp(app_id, "terminal") == 0) return "Terminal";
    if (strcmp(app_id, "files")    == 0) return "Files";
    if (strcmp(app_id, "sysmon")   == 0) return "Task Manager";
    if (strcmp(app_id, "settings") == 0) return "Settings";
    return app_id;
}

static void request_spawn_app(const char* app_id, const char* bin_path) {
    zx_handle_t sch = (iris_get_system_channel != NULL) ? iris_get_system_channel() : ZX_HANDLE_INVALID;
    if (sch == ZX_HANDLE_INVALID) {
        open_err_dialog(friendly_app_name(app_id), bin_path, ZX_ERR_BAD_STATE);
        return;
    }
    uint32_t tx = ++g_sys_txid;
    uint8_t buf[sizeof(iris_msg_hdr_t) + sizeof(iris_sys_spawn_app_req_t)] __attribute__((aligned(8)));
    iris_sys_spawn_app_req_t* req = (iris_sys_spawn_app_req_t*)(buf + sizeof(iris_msg_hdr_t));
    memset(req, 0, sizeof(*req));
    snprintf(req->app_id, sizeof(req->app_id), "%s", app_id);
    snprintf(req->bin_path, sizeof(req->bin_path), "%s", bin_path);
    iris_msg_hdr_init((iris_msg_hdr_t*)buf, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_SPAWN_APP, tx, sizeof(*req));
    if (zx_channel_write(sch, 0, buf, sizeof(buf), NULL, 0) != ZX_OK) {
        open_err_dialog(friendly_app_name(app_id), bin_path, ZX_ERR_IO);
        return;
    }
    uint8_t rb[sizeof(iris_msg_hdr_t) + 64] __attribute__((aligned(8)));
    uint32_t ab = 0;
    if (!sys_wait_reply(sch, tx, rb, sizeof(rb), &ab, 3000000000ULL)) {
        open_err_dialog(friendly_app_name(app_id), bin_path, ZX_ERR_TIMED_OUT);
        return;
    }
    const iris_msg_hdr_t* rep = (const iris_msg_hdr_t*)rb;
    if (rep->status != ZX_OK && rep->status != ZX_ERR_NO_MEMORY) {
        open_err_dialog(friendly_app_name(app_id), bin_path, rep->status);
    }
}

static void request_kill_pid(uint64_t pid) {
    if (pid == 0) return;
    zx_handle_t sch = (iris_get_system_channel != NULL) ? iris_get_system_channel() : ZX_HANDLE_INVALID;
    if (sch == ZX_HANDLE_INVALID) return;
    uint32_t tx = ++g_sys_txid;
    uint8_t buf[sizeof(iris_msg_hdr_t) + sizeof(iris_sys_kill_app_req_t)] __attribute__((aligned(8)));
    iris_sys_kill_app_req_t* kreq = (iris_sys_kill_app_req_t*)(buf + sizeof(iris_msg_hdr_t));
    kreq->pid = pid;
    iris_msg_hdr_init((iris_msg_hdr_t*)buf, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_KILL_APP, tx, sizeof(*kreq));
    if (zx_channel_write(sch, 0, buf, sizeof(buf), NULL, 0) == ZX_OK) {
        uint8_t rb[sizeof(iris_msg_hdr_t) + 64] __attribute__((aligned(8)));
        sys_wait_reply(sch, tx, rb, sizeof(rb), NULL, 1000000000ULL);
    }
}

static void draw_aa_dot(uint32_t* dst, uint32_t bw, uint32_t bh,
                        float cx, float cy, float r, uint8_t alpha) {
    if (!dst || alpha == 0) return;
    int32_t x0 = (int32_t)floorf(cx - r - 1.5f);
    int32_t y0 = (int32_t)floorf(cy - r - 1.5f);
    int32_t x1 = (int32_t)ceilf(cx + r + 1.5f);
    int32_t y1 = (int32_t)ceilf(cy + r + 1.5f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)bw) x1 = (int32_t)bw;
    if (y1 > (int32_t)bh) y1 = (int32_t)bh;
    for (int32_t py = y0; py < y1; ++py) {
        float dy = ((float)py + 0.5f) - cy;
        uint32_t* row = dst + (size_t)py * bw;
        for (int32_t px = x0; px < x1; ++px) {
            float dx = ((float)px + 0.5f) - cx;
            float dist = sqrtf(dx * dx + dy * dy);
            float cov = (r + 0.5f) - dist;
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            uint32_t a = (uint32_t)(cov * (float)alpha + 0.5f);
            if (a == 0) continue;
            uint32_t d = row[px];
            uint32_t ia = 255u - a;
            uint32_t nr = (255u * a + ((d >> 16) & 0xFFu) * ia) / 255u;
            uint32_t ng = (255u * a + ((d >> 8)  & 0xFFu) * ia) / 255u;
            uint32_t nb = (255u * a + (d & 0xFFu) * ia) / 255u;
            row[px] = 0xFF000000u | (nr << 16) | (ng << 8) | nb;
        }
    }
}

static void draw_win_spinner(uint32_t* dst, uint32_t bw, uint32_t bh,
                             float cx, float cy, float radius, float t_sec) {
    const float k_pi = 3.14159265f;
    const float cycle = 1.4f;
    for (int d = 0; d < 5; ++d) {
        float raw = (t_sec - (float)d * 0.085f) / cycle;
        if (raw < 0.0f) continue;
        float p = raw - floorf(raw);
        float eased = p - 0.135f * sinf(2.0f * k_pi * p);
        float angle = -k_pi * 0.5f + 2.0f * k_pi * eased;
        float dx = cx + radius * cosf(angle);
        float dy = cy + radius * sinf(angle);
        uint8_t a = 255u;
        if (p < 0.06f) a = (uint8_t)(255.0f * (p / 0.06f));
        else if (p > 0.94f) a = (uint8_t)(255.0f * ((1.0f - p) / 0.06f));
        draw_aa_dot(dst, bw, bh, dx, dy, 2.1f, a);
    }
}

static void destroy_tooltip_surface(void) {
    if (g_tooltip.surface_id != 0) shm_surface_destroy(&g_tooltip);
    if (g_tip_src_buf) { free(g_tip_src_buf); g_tip_src_buf = NULL; }
    g_tooltip_text[0] = '\0';
    g_tip_alpha = 0;
}

static void close_tooltip(void) {
    g_tip_pending_text[0] = '\0';
    g_tip_hover_start_ns = 0;
    g_tip_want_visible = false;
    destroy_tooltip_surface();
}

static void commit_tooltip_with_alpha(uint32_t alpha) {
    if (g_tooltip.surface_id == 0 || !g_tip_src_buf || !g_tooltip.backbuf) return;
    size_t count = (size_t)g_tooltip.w * g_tooltip.h;
    for (size_t i = 0; i < count; ++i) {
        uint32_t c = g_tip_src_buf[i];
        uint32_t r = (((c >> 16) & 0xFFu) * alpha) / 255u;
        uint32_t g = (((c >> 8)  & 0xFFu) * alpha) / 255u;
        uint32_t b = ((c & 0xFFu) * alpha) / 255u;
        g_tooltip.backbuf[i] = (alpha << 24) | (r << 16) | (g << 8) | b;
    }
    shm_surface_commit(&g_tooltip);
}

static void create_tooltip_surface(int32_t anchor_x, const char* text) {
    destroy_tooltip_surface();
    snprintf(g_tooltip_text, sizeof(g_tooltip_text), "%s", text);
    int32_t tw = measure_text(g_face_sans, 11, UI_FONT_WEIGHT_REGULAR, text);
    uint32_t bw = (uint32_t)(tw + 16);
    uint32_t bh = 24u;
    int32_t tx = anchor_x;
    if (tx < 4) tx = 4;
    if (tx + (int32_t)bw > (int32_t)g_out_w - 4) tx = (int32_t)g_out_w - (int32_t)bw - 4;
    if (shm_surface_create(&g_tooltip, bw, bh, ZWLR_LAYER_OVERLAY,
                           ZWLR_ANCHOR_LEFT | ZWLR_ANCHOR_BOTTOM, -tx, "tooltip")) {
        g_tip_src_buf = (uint32_t*)malloc(g_tooltip.size);
        if (!g_tip_src_buf) { destroy_tooltip_surface(); return; }
        fill_rect(g_tip_src_buf, bw, bh, 0, 0, bw, bh, 0xFF1F242Du);
        fill_rect(g_tip_src_buf, bw, bh, 0, 0, bw, 1, 0xFF3E4654u);
        fill_rect(g_tip_src_buf, bw, bh, 0, (int32_t)bh - 1, bw, 1, 0xFF3E4654u);
        fill_rect(g_tip_src_buf, bw, bh, 0, 0, 1, bh, 0xFF3E4654u);
        fill_rect(g_tip_src_buf, bw, bh, (int32_t)bw - 1, 0, 1, bh, 0xFF3E4654u);
        draw_text_w(g_tip_src_buf, bw, bh, g_face_sans, 11, UI_FONT_WEIGHT_REGULAR, 8, 5, text, 0xFFFFFFFFu);
        g_tip_alpha = 0;
    }
}

static void schedule_tooltip(int32_t anchor_x, const char* text) {
    if (!text || text[0] == '\0') {
        g_tip_pending_text[0] = '\0';
        g_tip_hover_start_ns = 0;
        g_tip_want_visible = false;
        return;
    }
    if (strcmp(g_tip_pending_text, text) == 0 && g_tip_hover_start_ns != 0) return;
    snprintf(g_tip_pending_text, sizeof(g_tip_pending_text), "%s", text);
    g_tip_pending_x = anchor_x;
    g_tip_hover_start_ns = zx_clock_get_monotonic();
    g_tip_want_visible = false;
    if (g_tooltip.surface_id != 0 && strcmp(g_tooltip_text, text) != 0) {
        destroy_tooltip_surface();
    }
}

static void tick_tooltip_animation(void) {
    uint64_t now = zx_clock_get_monotonic();
    if (g_tip_pending_text[0] != '\0' && !g_tip_want_visible) {
        if (now - g_tip_hover_start_ns >= 450000000ULL) { /* 450ms hover delay */
            g_tip_want_visible = true;
            if (g_tooltip.surface_id == 0) {
                create_tooltip_surface(g_tip_pending_x, g_tip_pending_text);
            }
        }
    }
    if (g_tip_want_visible && g_tooltip.surface_id != 0) {
        if (g_tip_alpha < 255u) {
            g_tip_alpha = (g_tip_alpha + 48u > 255u) ? 255u : (g_tip_alpha + 48u);
            commit_tooltip_with_alpha(g_tip_alpha);
        }
    } else if (!g_tip_want_visible && g_tooltip.surface_id != 0) {
        if (g_tip_alpha > 56u) {
            g_tip_alpha -= 56u;
            commit_tooltip_with_alpha(g_tip_alpha);
        } else {
            destroy_tooltip_surface();
        }
    }
}

static bool tooltip_needs_fast_tick(void) {
    if (g_tip_pending_text[0] != '\0' && !g_tip_want_visible) return true;
    if (g_tip_want_visible && g_tooltip.surface_id != 0 && g_tip_alpha < 255u) return true;
    if (!g_tip_want_visible && g_tooltip.surface_id != 0) return true;
    return false;
}

static void close_ctx_menu(void);

static void close_win_menu(void) {
    if (g_win_menu_open) {
        shm_surface_destroy(&g_win_menu);
        g_win_menu_open     = false;
        g_win_menu_item_idx = -1;
        g_win_menu_hover    = -1;
        g_win_menu_pressed  = -1;
        g_win_menu_count    = 0;
    }
}

static size_t collect_app_windows(const taskbar_item_t* it, wl_win_summary_t* out, size_t max_out) {
    if (!it) return 0;
    size_t n = 0;
    for (uint32_t i = 0; i < g_wl_win_count && n < max_out; ++i) {
        const wl_win_summary_t* w = &g_wl_wins[i];
        bool match = false;
        if (w->app_id[0] != '\0' && strcmp(w->app_id, it->app_id) == 0) {
            match = true;
        } else if (strcmp(it->app_id, "terminal") == 0 && strstr(w->title, "TTY") != NULL) {
            match = true;
        } else if (strstr(w->title, it->name) != NULL) {
            match = true;
        }
        if (match) {
            if (out) out[n] = *w;
            n++;
        }
    }
    return n;
}

static void render_win_menu(void) {
    if (!g_win_menu_open || !g_win_menu.backbuf || g_win_menu_count == 0) return;
    uint32_t w = g_win_menu.w;
    uint32_t h = g_win_menu.h;
    uint32_t* buf = g_win_menu.backbuf;

    fill_rect(buf, w, h, 0, 0, w, h, METRO_MENU_BG);
    fill_rect(buf, w, h, 0, 0, w, 1, METRO_MENU_BORDER);
    fill_rect(buf, w, h, 0, (int32_t)h - 1, w, 1, METRO_MENU_BORDER);
    fill_rect(buf, w, h, 0, 0, 1, h, METRO_MENU_BORDER);
    fill_rect(buf, w, h, (int32_t)w - 1, 0, 1, h, METRO_MENU_BORDER);

    for (size_t i = 0; i < g_win_menu_count; ++i) {
        int32_t ry = 4 + (int32_t)(i * 34u);
        if ((int)i == g_win_menu_hover) {
            fill_rect(buf, w, h, 1, ry, w - 2, 32,
                      ((int)i == g_win_menu_pressed) ? 0xFF303846u : METRO_BAR_HOVER);
        }
        bool is_foc = (g_win_menu_entries[i].flags & WL_WIN_FLAG_FOCUSED) != 0u;
        bool is_min = (g_win_menu_entries[i].flags & WL_WIN_FLAG_MINIMIZED) != 0u;
        bool is_unr = (g_win_menu_entries[i].flags & WL_WIN_FLAG_UNRESPONSIVE) != 0u;
        uint32_t dot_col = is_unr ? UI_COLOR_DANGER : (is_foc ? g_user_accent : (is_min ? 0xFF6B7280u : 0xFF9CA3AFu));
        fill_rect(buf, w, h, 10, ry + 13, 6, 6, dot_col);
        char label[64];
        if (is_unr) {
            snprintf(label, sizeof(label), "(Unresponsive) %s", g_win_menu_entries[i].title);
        } else {
            snprintf(label, sizeof(label), "%s",
                     g_win_menu_entries[i].title[0] ? g_win_menu_entries[i].title : "Window");
        }
        draw_text_w(buf, w, h, g_face_sans, 12,
                    is_foc ? UI_FONT_WEIGHT_SEMIBOLD : UI_FONT_WEIGHT_REGULAR,
                    24, ry + 9, label, is_min ? 0xFFB0B8C4u : 0xFFFFFFFFu);
    }
    shm_surface_commit(&g_win_menu);
}

static void open_win_menu(int item_idx) {
    if (item_idx < 0 || (size_t)item_idx >= g_tb_count) return;
    wl_win_summary_t wins[16];
    size_t n = collect_app_windows(&g_tb_items[item_idx], wins, 16u);
    if (n < 2u) {
        close_win_menu();
        return;
    }
    if (g_win_menu_open && g_win_menu_item_idx == item_idx && g_win_menu_count == n) {
        memcpy(g_win_menu_entries, wins, n * sizeof(wl_win_summary_t));
        render_win_menu();
        return;
    }
    close_tooltip();
    close_ctx_menu();
    close_win_menu();

    int32_t mx = 52 + item_idx * 50;
    uint32_t mw = 240u;
    uint32_t mh = (uint32_t)(8u + n * 34u);
    if (shm_surface_create(&g_win_menu, mw, mh, ZWLR_LAYER_OVERLAY,
                           ZWLR_ANCHOR_LEFT | ZWLR_ANCHOR_BOTTOM, -mx, "winmenu")) {
        g_win_menu_open     = true;
        g_win_menu_item_idx = item_idx;
        g_win_menu_hover    = -1;
        g_win_menu_pressed  = -1;
        g_win_menu_count    = n;
        memcpy(g_win_menu_entries, wins, n * sizeof(wl_win_summary_t));
        render_win_menu();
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
        if (g_launcher_base) { free(g_launcher_base); g_launcher_base = NULL; }
        shm_surface_destroy(&g_launcher);
        g_launcher_open = false;
    }

    shm_surface_t curtain;
    bool is_power_off = (sys_opcode == IRIS_SYS_OP_SHUTDOWN || sys_opcode == IRIS_SYS_OP_REBOOT);
    if (shm_surface_create(&curtain, g_out_w, g_out_h, ZWLR_LAYER_OVERLAY,
                           ZWLR_ANCHOR_TOP | ZWLR_ANCHOR_LEFT, 0, "transition")) {
        int32_t tw = measure_text(g_face_sans, 20, UI_FONT_WEIGHT_LIGHT, message);
        int32_t cx = (int32_t)curtain.w / 2;
        int32_t cy = (int32_t)curtain.h / 2;
        int32_t total_w = 28 + 16 + tw;
        int32_t sx = cx - total_w / 2;

        /* Frame 0: paint full blue screen + text once */
        fill_rect(curtain.backbuf, curtain.w, curtain.h, 0, 0, curtain.w, curtain.h, UI_COLOR_ACCENT);
        draw_text_w(curtain.backbuf, curtain.w, curtain.h, g_face_sans,
                    20, UI_FONT_WEIGHT_LIGHT, sx + 44, cy - 12, message, 0xFFFFFFFFu);
        shm_surface_commit(&curtain);

        /* Animate ONLY the 36x36 spinner rect using real wall-clock elapsed time (~60 FPS) */
        int32_t box_x = sx - 5;
        int32_t box_y = cy - 18;
        uint64_t t0_ns = zx_clock_get_monotonic();
        uint64_t dur_ns = is_power_off ? 1500000000ULL : 1000000000ULL;
        for (;;) {
            uint64_t elapsed = zx_clock_get_monotonic() - t0_ns;
            if (elapsed >= dur_ns) break;
            float t_sec = (float)elapsed / 1000000000.0f;
            fill_rect(curtain.backbuf, curtain.w, curtain.h, box_x, box_y, 36, 36, UI_COLOR_ACCENT);
            draw_win_spinner(curtain.backbuf, curtain.w, curtain.h,
                             (float)(sx + 13), (float)cy, 11.0f, t_sec);
            shm_surface_commit_rect(&curtain, box_x, box_y, 36, 36);
            wl_display_roundtrip(g_dpy);
            zx_nanosleep(zx_deadline_after(16000000ULL));
        }

        if (is_power_off) {
            fill_rect(curtain.backbuf, curtain.w, curtain.h, 0, 0, curtain.w, curtain.h, 0xFF000000u);
            shm_surface_commit(&curtain);
            wl_display_roundtrip(g_dpy);
            zx_nanosleep(zx_deadline_after(300000000ULL));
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
        uint32_t bg = act_start ? darken_color(g_user_accent, 22u) : (g_launcher_open ? g_user_accent : METRO_BAR_HOVER);
        fill_rect(buf, w, h, 0, 0, 48, h, bg);
    }
    draw_icon(buf, w, h, ICON_APPS, 20, 14, act_start ? 13 : 12, 0xFFFFFFFFu);

    /* Dynamic taskbar items (unified Cosmo user accent underline — no rainbow!) */
    for (size_t i = 0; i < g_tb_count; ++i) {
        int32_t ix = 52 + (int32_t)(i * 50u);
        int id = 10 + (int)i;
        bool hov = (g_bar_hover == id);
        bool act = (g_bar_pressed == id && hov);
        if (act)                     fill_rect(buf, w, h, ix, 0, 48, h, 0xFF333B48u);
        else if (hov)                fill_rect(buf, w, h, ix, 0, 48, h, METRO_BAR_HOVER);
        else if (g_tb_items[i].running) fill_rect(buf, w, h, ix, 0, 48, h, 0xFF1A1F28u);

        draw_icon(buf, w, h, g_tb_items[i].icon, 20, ix + 14, act ? 13 : 12, 0xFFFFFFFFu);
        size_t wcnt = collect_app_windows(&g_tb_items[i], NULL, 16u);
        if (g_tb_items[i].running || wcnt > 0) {
            fill_rect(buf, w, h, ix + 4, (int32_t)h - 2, 40, 2, g_user_accent);
            if (wcnt >= 2u) {
                fill_rect(buf, w, h, ix + 10, (int32_t)h - 5, 28, 1, 0xFFE2E8F0u);
            }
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
        if (g_launcher_base) { free(g_launcher_base); g_launcher_base = NULL; }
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

static bool user_can_power_ctrl(void) {
    return !g_has_profile || ((g_profile.policy_flags & IRIS_USER_POLICY_CAN_POWER_CTRL) != 0);
}

static const char* account_type_label(uint32_t t) {
    if (t == IRIS_ACCOUNT_ADMIN)    return "Administrator";
    if (t == IRIS_ACCOUNT_STANDARD) return "Standard user";
    return "Guest (ephemeral)";
}

static void render_launcher_item(uint32_t* buf, uint32_t w, uint32_t h, int id) {
    bool hov = (g_menu_hover_id == id);
    bool act = (g_menu_pressed_id == id && hov);
    uint32_t row_bg = act ? 0xFF303846u : (hov ? METRO_BAR_HOVER : METRO_MENU_BG);

    uint32_t acc = g_user_accent;
    uint32_t acc_press = darken_color(acc, 22u);

    if (id == 6) {
        fill_rect(buf, w, h, 0, 42, 210, 40, row_bg);
        fill_rect(buf, w, h, 16, 48, 28, 28, acc);
        draw_icon(buf, w, h, ICON_FOLDER, 16, 22, 54, 0xFFFFFFFFu);
        draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 54, 55, "Files", 0xFFFFFFFFu);
    } else if (id == 11) {
        fill_rect(buf, w, h, 0, 82, 210, 40, row_bg);
        fill_rect(buf, w, h, 16, 88, 28, 28, acc);
        draw_icon(buf, w, h, ICON_SETTINGS, 16, 22, 94, 0xFFFFFFFFu);
        draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 54, 95, "Settings", 0xFFFFFFFFu);
    } else if (id == 7) {
        fill_rect(buf, w, h, 0, 122, 210, 40, row_bg);
        fill_rect(buf, w, h, 16, 128, 28, 28, acc);
        draw_icon(buf, w, h, ICON_MONITOR, 16, 22, 134, 0xFFFFFFFFu);
        draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 54, 135, "Task Manager", 0xFFFFFFFFu);
    } else if (id == 1) {
        fill_rect(buf, w, h, 0, 162, 210, 40, row_bg);
        fill_rect(buf, w, h, 16, 168, 28, 28, acc);
        draw_icon(buf, w, h, ICON_TERMINAL, 16, 22, 174, 0xFFFFFFFFu);
        draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 54, 175, "Terminal", 0xFFFFFFFFu);
    } else if (id == 10) {
        fill_rect(buf, w, h, 0, (int32_t)h - 152, 210, 36, row_bg);
        draw_icon(buf, w, h, ICON_USER, 18, 16, (int32_t)h - 144, 0xFFFFFFFFu);
        draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 46, (int32_t)h - 142, "Switch user", 0xFFFFFFFFu);
    } else if (id == 3) {
        fill_rect(buf, w, h, 0, (int32_t)h - 116, 210, 36, row_bg);
        draw_icon(buf, w, h, ICON_LOGOUT, 18, 16, (int32_t)h - 108, 0xFFFFFFFFu);
        draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 46, (int32_t)h - 106, "Log off", 0xFFFFFFFFu);
    } else if (id == 4) {
        fill_rect(buf, w, h, 0, (int32_t)h - 80, 210, 36, row_bg);
        draw_icon(buf, w, h, ICON_RESTART, 18, 16, (int32_t)h - 72, 0xFFFFFFFFu);
        draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 46, (int32_t)h - 70, "Restart", 0xFFFFFFFFu);
    } else if (id == 5) {
        uint32_t pbg = act ? 0xFF991B1Bu : (hov ? UI_COLOR_DANGER : METRO_MENU_BG);
        fill_rect(buf, w, h, 0, (int32_t)h - 44, 210, 36, pbg);
        draw_icon(buf, w, h, ICON_POWER, 18, 16, (int32_t)h - 36, 0xFFFFFFFFu);
        draw_text(buf, w, h, g_face_sans, UI_FONT_SIZE_BODY, 46, (int32_t)h - 34, "Shut down", 0xFFFFFFFFu);
    } else if (id == 8) {
        fill_rect(buf, w, h, 224, 44, 108, 108, METRO_MENU_BG);
        render_metro_tile(buf, w, h, 228, 48, acc, acc_press, ICON_FOLDER,   "Files",        8);
    } else if (id == 12) {
        fill_rect(buf, w, h, 332, 44, 108, 108, METRO_MENU_BG);
        render_metro_tile(buf, w, h, 336, 48, acc, acc_press, ICON_SETTINGS, "Settings",     12);
    } else if (id == 9) {
        fill_rect(buf, w, h, 440, 44, 108, 108, METRO_MENU_BG);
        render_metro_tile(buf, w, h, 444, 48, acc, acc_press, ICON_MONITOR,  "Task Manager", 9);
    } else if (id == 2) {
        fill_rect(buf, w, h, 224, 152, 108, 108, METRO_MENU_BG);
        render_metro_tile(buf, w, h, 228, 156, acc, acc_press, ICON_TERMINAL, "Terminal",    2);
    }
}

static void build_launcher_base(void) {
    if (!g_launcher_open || !g_launcher.backbuf) return;
    if (!g_launcher_base) {
        g_launcher_base = (uint32_t*)malloc(g_launcher.size);
        if (!g_launcher_base) return;
    }
    uint32_t w = g_launcher.w;
    uint32_t h = g_launcher.h;
    int saved_hov = g_menu_hover_id;
    int saved_prs = g_menu_pressed_id;
    g_menu_hover_id = 0;
    g_menu_pressed_id = 0;

    fill_rect(g_launcher_base, w, h, 0, 0, w, h, METRO_MENU_BG);
    fill_rect(g_launcher_base, w, h, 0, 0, w, 1, METRO_MENU_BORDER);
    fill_rect(g_launcher_base, w, h, (int32_t)w - 1, 0, 1, h, METRO_MENU_BORDER);

    draw_text(g_launcher_base, w, h, g_face_sans, 12, 16, 18, "All apps", 0xFF9AA3B2u);
    render_launcher_item(g_launcher_base, w, h, 6);
    render_launcher_item(g_launcher_base, w, h, 11);
    render_launcher_item(g_launcher_base, w, h, 7);
    render_launcher_item(g_launcher_base, w, h, 1);

    fill_rect(g_launcher_base, w, h, 16, (int32_t)h - 160, 178, 1, METRO_MENU_BORDER);
    render_launcher_item(g_launcher_base, w, h, 10);
    render_launcher_item(g_launcher_base, w, h, 3);
    if (user_can_power_ctrl()) {
        render_launcher_item(g_launcher_base, w, h, 4);
        render_launcher_item(g_launcher_base, w, h, 5);
    }

    draw_text(g_launcher_base, w, h, g_face_sans, 13, 228, 18, "Pinned", 0xFFFFFFFFu);
    render_launcher_item(g_launcher_base, w, h, 8);
    render_launcher_item(g_launcher_base, w, h, 12);
    render_launcher_item(g_launcher_base, w, h, 9);
    render_launcher_item(g_launcher_base, w, h, 2);

    if (g_has_profile) {
        draw_text(g_launcher_base, w, h, g_face_sans, 13, 228, (int32_t)h - 44, g_profile.display_name, 0xFFFFFFFFu);
        draw_text(g_launcher_base, w, h, g_face_sans, 11, 228, (int32_t)h - 24,
                  account_type_label(g_profile.account_type), 0xFF9AA3B2u);
    }

    g_menu_hover_id = saved_hov;
    g_menu_pressed_id = saved_prs;
}

static void render_launcher(void) {
    if (!g_launcher_open || !g_launcher.backbuf) return;
    if (!g_launcher_base) build_launcher_base();
    if (!g_launcher_base) return;

    /* Fast path: blit pre-rendered base and re-rasterize ONLY the active hovered/pressed item */
    memcpy(g_launcher.backbuf, g_launcher_base, g_launcher.size);
    if (g_menu_hover_id != 0) {
        render_launcher_item(g_launcher.backbuf, g_launcher.w, g_launcher.h, g_menu_hover_id);
    }
    if (g_menu_pressed_id != 0 && g_menu_pressed_id != g_menu_hover_id) {
        render_launcher_item(g_launcher.backbuf, g_launcher.w, g_launcher.h, g_menu_pressed_id);
    }
    shm_surface_commit(&g_launcher);
}

static void toggle_launcher(void) {
    close_tooltip();
    close_ctx_menu();
    close_win_menu();
    if (g_launcher_open) {
        if (g_launcher_base) { free(g_launcher_base); g_launcher_base = NULL; }
        shm_surface_destroy(&g_launcher);
        g_launcher_open = false;
        g_menu_hover_id = 0;
        g_menu_pressed_id = 0;
    } else {
        if (shm_surface_create(&g_launcher, 560u, 376u, ZWLR_LAYER_OVERLAY,
                               ZWLR_ANCHOR_LEFT | ZWLR_ANCHOR_BOTTOM, 0, "launcher")) {
            g_launcher_open = true;
            g_menu_hover_id = 0;
            g_menu_pressed_id = 0;
            build_launcher_base();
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

static void on_window_list(void* user, const wl_win_summary_t* windows, uint32_t count) {
    (void)user;
    if (count > 24u) count = 24u;
    g_wl_win_count = count;
    if (count > 0 && windows) {
        memcpy(g_wl_wins, windows, count * sizeof(wl_win_summary_t));
    }
    if (g_win_menu_open && g_win_menu_item_idx >= 0 && (size_t)g_win_menu_item_idx < g_tb_count) {
        wl_win_summary_t wins[16];
        size_t n = collect_app_windows(&g_tb_items[g_win_menu_item_idx], wins, 16u);
        if (n < 2u) close_win_menu();
        else open_win_menu(g_win_menu_item_idx);
    }
}

static void on_pointer_leave(void* user, uint32_t sid) {
    (void)user;
    if (sid == g_bar.surface_id) {
        if (g_bar_hover != 0) {
            g_bar_hover = 0;
            render_bar();
        }
        schedule_tooltip(0, NULL);
    } else if (g_launcher_open && sid == g_launcher.surface_id) {
        if (g_menu_hover_id != 0) {
            g_menu_hover_id = 0;
            render_launcher();
        }
    } else if (g_ctx_open && sid == g_ctx_menu.surface_id) {
        if (g_ctx_hover != 0) {
            g_ctx_hover = 0;
            render_ctx_menu();
        }
    } else if (g_win_menu_open && sid == g_win_menu.surface_id) {
        if (g_win_menu_hover != -1) {
            g_win_menu_hover = -1;
            render_win_menu();
        }
    } else if (g_err_open && sid == g_err_dialog.surface_id) {
        if (g_err_hover != 0) {
            g_err_hover = 0;
            render_err_dialog();
        }
    }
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
        if (y >= 42  && y < 82)  return 6;  /* Files */
        if (y >= 82  && y < 122) return 11; /* Settings */
        if (y >= 122 && y < 162) return 7;  /* Task Manager */
        if (y >= 162 && y < 202) return 1;  /* Terminal */
        if (y >= h - 152 && y < h - 116) return 10; /* Switch user */
        if (y >= h - 116 && y < h - 80)  return 3;  /* Log off */
        if (user_can_power_ctrl()) {
            if (y >= h - 80  && y < h - 44)  return 4;  /* Restart */
            if (y >= h - 44  && y < h - 8)   return 5;  /* Shut down */
        }
    } else if (y >= 48 && y < 148) {
        if (x >= 228 && x < 328) return 8;  /* Files tile */
        if (x >= 336 && x < 436) return 12; /* Settings tile */
        if (x >= 444 && x < 544) return 9;  /* Task Manager tile */
    } else if (y >= 156 && y < 256) {
        if (x >= 228 && x < 328) return 2;  /* Terminal tile */
    }
    return 0;
}

static void update_bar_tooltip(int hit) {
    if (g_launcher_open || g_ctx_open || g_drag_idx >= 0 || hit == 0) {
        schedule_tooltip(0, NULL);
        return;
    }
    if (hit == 1) {
        schedule_tooltip(4, "Start");
    } else if (hit >= 10 && (size_t)(hit - 10) < g_tb_count) {
        int idx = hit - 10;
        schedule_tooltip(52 + idx * 50, g_tb_items[idx].name);
    } else if (hit == 50) {
        schedule_tooltip((int32_t)g_bar.w - 140, g_net_online ? "Network: Connected" : "Network: Offline");
    } else if (hit == 51) {
        schedule_tooltip((int32_t)g_bar.w - 90, g_date_str[0] ? g_date_str : g_time_str);
    } else {
        schedule_tooltip(0, NULL);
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
            if (!g_launcher_open && !g_ctx_open && g_drag_idx < 0 &&
                nz >= 10 && (size_t)(nz - 10) < g_tb_count) {
                int idx = nz - 10;
                if (collect_app_windows(&g_tb_items[idx], NULL, 16u) >= 2u) {
                    schedule_tooltip(0, NULL);
                    open_win_menu(idx);
                } else {
                    close_win_menu();
                    update_bar_tooltip(nz);
                }
            } else {
                close_win_menu();
                update_bar_tooltip(nz);
            }
        }
    } else if (g_win_menu_open && sid == g_win_menu.surface_id) {
        int wh = -1;
        if (x >= 0 && x < (int32_t)g_win_menu.w && y >= 4) {
            int row = (y - 4) / 34;
            if (row >= 0 && (size_t)row < g_win_menu_count) wh = row;
        }
        if (wh != g_win_menu_hover) {
            g_win_menu_hover = wh;
            render_win_menu();
        }
    } else if (g_launcher_open && sid == g_launcher.surface_id) {
        int nh = menu_hit_test(x, y);
        if (nh != g_menu_hover_id) {
            g_menu_hover_id = nh;
            render_launcher();
        }
    } else if (g_err_open && sid == g_err_dialog.surface_id) {
        int eh = 0;
        int32_t bx = (int32_t)g_err_dialog.w - 108;
        int32_t by = (int32_t)g_err_dialog.h - 46;
        if (x >= bx && x < bx + 88 && y >= by && y < by + 30) eh = 1;
        else if (x >= (int32_t)g_err_dialog.w - 37 && x < (int32_t)g_err_dialog.w - 1 && y >= 1 && y < 36) eh = 2;
        if (eh != g_err_hover) {
            g_err_hover = eh;
            render_err_dialog();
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
            if (was_drag) {
                save_taskbar_config();
            }
            render_bar();
            if (!was_drag && pressed != 0 && hit == pressed) {
                if (hit == 1) {
                    toggle_launcher();
                } else if (hit >= 10 && (size_t)(hit - 10) < g_tb_count) {
                    if (g_launcher_open) toggle_launcher();
                    int idx = hit - 10;
                    wl_win_summary_t wins[16];
                    size_t wcnt = collect_app_windows(&g_tb_items[idx], wins, 16u);
                    if (wcnt == 1u) {
                        close_win_menu();
                        wl_compositor_activate_window(g_dpy, g_comp_id, wins[0].window_id, WL_ACTIVATE_TOGGLE_MINIMIZE);
                    } else if (wcnt >= 2u) {
                        /* Restore last-used window immediately and show picker menu so user can switch */
                        wl_compositor_activate_window(g_dpy, g_comp_id, wins[0].window_id, WL_ACTIVATE_FOCUS);
                        open_win_menu(idx);
                    } else if (g_tb_items[idx].running) {
                        wl_compositor_activate_app(g_dpy, g_comp_id, g_tb_items[idx].app_id);
                    } else {
                        request_spawn_app(g_tb_items[idx].app_id, g_tb_items[idx].bin_path);
                    }
                } else if (g_launcher_open) {
                    toggle_launcher();
                }
            }
        }
    } else if (g_win_menu_open && sid == g_win_menu.surface_id) {
        if (x < 0 && y < 0) { close_win_menu(); return; }
        if (is_right) return;
        int row = -1;
        if (x >= 0 && x < (int32_t)g_win_menu.w && y >= 4) {
            int r = (y - 4) / 34;
            if (r >= 0 && (size_t)r < g_win_menu_count) row = r;
        }
        g_win_menu_hover = row;
        if (state == 1u) {
            g_win_menu_pressed = row;
            render_win_menu();
        } else {
            int prev = g_win_menu_pressed;
            uint32_t chosen_wid = (prev >= 0 && row == prev && (size_t)row < g_win_menu_count)
                                      ? g_win_menu_entries[row].window_id
                                      : 0u;
            close_win_menu();
            if (chosen_wid != 0u) {
                wl_compositor_activate_window(g_dpy, g_comp_id, chosen_wid, WL_ACTIVATE_FOCUS);
            }
        }
    } else if (g_err_open && sid == g_err_dialog.surface_id) {
        if (x < 0 && y < 0) { close_err_dialog(); return; }
        if (is_right) return;
        int hit = 0;
        int32_t bx = (int32_t)g_err_dialog.w - 108;
        int32_t by = (int32_t)g_err_dialog.h - 46;
        if (x >= bx && x < bx + 88 && y >= by && y < by + 30) hit = 1;
        else if (x >= (int32_t)g_err_dialog.w - 37 && x < (int32_t)g_err_dialog.w - 1 && y >= 1 && y < 36) hit = 2;
        g_err_hover = hit;
        if (state == 1u) {
            g_err_pressed = hit;
            render_err_dialog();
        } else {
            int prev = g_err_pressed;
            g_err_pressed = 0;
            if (prev != 0 && hit == prev) {
                close_err_dialog();
            } else {
                render_err_dialog();
            }
        }
    } else if (g_ctx_open && sid == g_ctx_menu.surface_id) {
        if (x < 0 && y < 0) { close_ctx_menu(); return; }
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
                    save_taskbar_config();
                    render_bar();
                } else if (hit == 2 && g_tb_items[idx].running_pid != 0) {
                    request_kill_pid(g_tb_items[idx].running_pid);
                    sync_running_apps();
                    render_bar();
                }
            }
        }
    } else if (g_launcher_open && sid == g_launcher.surface_id) {
        if (x < 0 && y < 0) { toggle_launcher(); return; }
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
                } else if (hit == 11 || hit == 12) {
                    toggle_launcher();
                    request_spawn_app("settings", "/System/Bin/settings");
                } else if (hit == 7 || hit == 9) {
                    toggle_launcher();
                    request_spawn_app("sysmon", "/System/Bin/sysmon");
                } else if (hit == 10) {
                    toggle_launcher();
                    zx_handle_t sch = (iris_get_system_channel != NULL) ? iris_get_system_channel() : ZX_HANDLE_INVALID;
                    if (sch != ZX_HANDLE_INVALID) {
                        iris_msg_hdr_t req;
                        iris_msg_hdr_init(&req, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_SWITCH_USER, 9902u, 0);
                        zx_channel_write(sch, 0, &req, sizeof(req), NULL, 0);
                    }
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
    for (int attempt = 0; attempt < 20 && !g_dpy; ++attempt) {
        g_dpy = wl_display_connect("wayland-0");
        if (!g_dpy) zx_nanosleep(zx_deadline_after(50000000ULL));
    }
    if (!g_dpy) {
        log_status(STATUS_FAIL, "shell", "Unable to connect to Wayland display (/tmp/wayland-0).");
        return 1;
    }

    wl_client_callbacks_t cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_output_mode    = on_output_mode;
    cb.on_pointer_motion = on_pointer_motion;
    cb.on_pointer_leave  = on_pointer_leave;
    cb.on_pointer_button = on_pointer_button;
    cb.on_window_list    = on_window_list;
    wl_display_set_callbacks(g_dpy, &cb, NULL);

    g_comp_id   = wl_display_bind_global(g_dpy, WL_GLOBAL_COMPOSITOR);
    g_shm_id    = wl_display_bind_global(g_dpy, WL_GLOBAL_SHM);
    g_lshell_id = wl_display_bind_global(g_dpy, WL_GLOBAL_LAYER_SHELL);
    wl_display_roundtrip(g_dpy);

    init_fonts();
    query_active_user_profile();
    refresh_user_accent();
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
    log_status(STATUS_OKAY, "shell", "Standalone Modern UI shell active (%ux%u, user=%s, type=%u, policy=0x%x).",
               g_out_w, g_out_h,
               g_has_profile ? g_profile.username : "none",
               g_has_profile ? g_profile.account_type : 0u,
               g_has_profile ? g_profile.policy_flags : 0u);

    struct pollfd pfd;
    pfd.fd     = wl_display_get_fd(g_dpy);
    pfd.events = POLLIN;

    uint64_t next_sync_ns = zx_clock_get_monotonic() + 300000000ULL;
    while (g_running) {
        pfd.revents = 0;
        int timeout_ms = tooltip_needs_fast_tick() ? 25 : 300;
        int rc = poll(&pfd, 1, timeout_ms);
        if (rc < 0) break;
        if (rc > 0) {
            if (pfd.revents & POLLHUP) break;
            if (wl_display_dispatch_nonblock(g_dpy) < 0) break;
        }
        tick_tooltip_animation();
        uint64_t now_ns = zx_clock_get_monotonic();
        if (now_ns >= next_sync_ns) {
            next_sync_ns = now_ns + 300000000ULL;
            wl_compositor_list_windows(g_dpy, g_comp_id);
            bool theme_changed = refresh_user_accent();
            if (theme_changed && g_launcher_open) {
                build_launcher_base();
                render_launcher();
            }
            if (theme_changed || update_clock_and_net()) {
                render_bar();
            }
        }
    }

    close_tooltip();
    close_ctx_menu();
    close_win_menu();
    close_err_dialog();
    if (g_launcher_base) { free(g_launcher_base); g_launcher_base = NULL; }
    if (g_launcher_open) shm_surface_destroy(&g_launcher);
    shm_surface_destroy(&g_bar);
    wl_display_disconnect(g_dpy);
    return 0;
}
