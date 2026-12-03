/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libui/src/ui_kit.c
 * Purpose: Native Wayland Modern UI Toolkit implementation (libui).
 *
 * Licensing: MIT License. Permissive Zone 1 SDK implementation.
 */

#include <ui/ui.h>
#include <wayland-client.h>
#include <iris/ipc.h>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H

#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zircon/types.h>
#include <zircon/syscalls.h>

extern zx_handle_t iris_get_fs_channel(void) __attribute__((weak));

struct ui_window {
    wl_display_t* dpy;
    uint32_t      comp_id;
    uint32_t      shm_id;
    uint32_t      xdg_id;
    uint32_t      surface_id;
    uint32_t      xdg_surf_id;
    uint32_t      toplevel_id;
    uint32_t      pool_id;
    uint32_t      buf_id;

    int           shm_fd;
    uint32_t      w, h, stride, size;
    uint32_t*     pixels;
    uint32_t*     backbuf;

    FT_Library    ft;
    FT_Face       face_sans;
    FT_Face       face_sans_it;
    FT_Face       face_mono;
    FT_Face       face_mono_it;
    FT_Face       face_icons;
    FT_Face       last_var_face;
    uint32_t      last_var_weight;
    FT_Face       last_px_face;
    uint32_t      last_px_size;

    bool          running;
    bool          dirty;
    ui_callbacks_t cb;
    void*         user;
};

static void set_var_weight(ui_window_t* win, FT_Face face, uint32_t weight) {
    if (!win || !win->ft || !face) return;
    if (win->last_var_face == face && win->last_var_weight == weight) return;
    win->last_var_face   = face;
    win->last_var_weight = weight;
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
    FT_Done_MM_Var(win->ft, mm);
}

static void set_px_size(ui_window_t* win, FT_Face face, uint32_t px) {
    if (!win || !face || px == 0) return;
    if (win->last_px_face == face && win->last_px_size == px) return;
    win->last_px_face = face;
    win->last_px_size = px;
    FT_Set_Pixel_Sizes(face, 0, px);
}

static FT_Face select_face(ui_window_t* win, bool italic, bool mono) {
    if (mono) {
        if (italic && win->face_mono_it) return win->face_mono_it;
        if (win->face_mono) return win->face_mono;
    }
    if (italic && win->face_sans_it) return win->face_sans_it;
    return win->face_sans;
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

static void on_wl_pointer_motion(void* user, uint32_t sid, int32_t x, int32_t y) {
    ui_window_t* win = (ui_window_t*)user;
    if (!win || sid != win->surface_id) return;
    if (win->cb.on_pointer) win->cb.on_pointer(win, x, y, false, false, win->user);
}

static void on_wl_pointer_leave(void* user, uint32_t sid) {
    ui_window_t* win = (ui_window_t*)user;
    if (!win || sid != win->surface_id) return;
    if (win->cb.on_pointer) win->cb.on_pointer(win, -1, -1, false, false, win->user);
}

static void on_wl_pointer_button(void* user, uint32_t sid, uint32_t button, uint32_t state,
                                 int32_t x, int32_t y) {
    (void)button;
    ui_window_t* win = (ui_window_t*)user;
    if (!win || sid != win->surface_id) return;
    if (win->cb.on_pointer) {
        win->cb.on_pointer(win, x, y, state == 1u, state == 0u, win->user);
    }
}

static void on_wl_close(void* user, uint32_t sid) {
    ui_window_t* win = (ui_window_t*)user;
    if (!win || sid != win->surface_id) return;
    if (!win->cb.on_close || win->cb.on_close(win, win->user)) {
        win->running = false;
    }
}

static bool ui_window_realloc_shm(ui_window_t* win, uint32_t width, uint32_t height) {
    if (!win || width < 64u || height < 64u) return false;
    uint32_t new_stride = width * 4u;
    uint32_t new_size   = new_stride * height;

    static uint32_t s_resize_seq = 100u;
    char shm_name[64];
    snprintf(shm_name, sizeof(shm_name), "/ui-rsz-%u", ++s_resize_seq);
    int nfd = shm_open(shm_name, O_RDWR | O_CREAT, 0600);
    if (nfd < 0 || ftruncate(nfd, (off_t)new_size) != 0) {
        if (nfd >= 0) close(nfd);
        return false;
    }
    void* nmem = mmap(NULL, new_size, PROT_READ | PROT_WRITE, MAP_SHARED, nfd, 0);
    if (nmem == MAP_FAILED) { close(nfd); return false; }
    uint32_t* nback = (uint32_t*)calloc(1, new_size);
    if (!nback) { munmap(nmem, new_size); close(nfd); return false; }

    if (win->buf_id)  wl_buffer_destroy(win->dpy, win->buf_id);
    if (win->pool_id) wl_shm_pool_destroy(win->dpy, win->pool_id);
    if (win->backbuf) free(win->backbuf);
    if (win->pixels && win->size > 0) munmap(win->pixels, win->size);
    if (win->shm_fd >= 0) close(win->shm_fd);

    win->shm_fd  = nfd;
    win->w       = width;
    win->h       = height;
    win->stride  = new_stride;
    win->size    = new_size;
    win->pixels  = (uint32_t*)nmem;
    win->backbuf = nback;
    win->pool_id = wl_shm_create_pool(win->dpy, win->shm_id, win->shm_fd, win->size);
    win->buf_id  = wl_shm_pool_create_buffer(win->dpy, win->pool_id, 0, width, height, new_stride, WL_SHM_FORMAT_ARGB8888);
    win->dirty   = true;
    return true;
}

static void on_wl_configure(void* user, uint32_t sid, uint32_t serial, uint32_t width, uint32_t height) {
    (void)serial;
    ui_window_t* win = (ui_window_t*)user;
    if (!win || sid != win->surface_id) return;
    if (width >= 64u && height >= 64u && (width != win->w || height != win->h)) {
        ui_window_realloc_shm(win, width, height);
    }
}

void ui_window_set_caps(ui_window_t* win, uint32_t caps) {
    if (!win || !win->dpy || win->xdg_id == 0 || win->surface_id == 0) return;
    xdg_toplevel_set_caps(win->dpy, win->xdg_id, win->surface_id, caps);
}

void ui_window_set_app_id(ui_window_t* win, const char* app_id) {
    if (!win || !win->dpy || win->xdg_id == 0 || win->surface_id == 0 || !app_id) return;
    xdg_toplevel_set_app_id(win->dpy, win->xdg_id, win->surface_id, app_id);
}

void ui_window_set_cursor(ui_window_t* win, uint32_t cursor_shape) {
    if (!win || !win->dpy || win->surface_id == 0) return;
    wl_surface_set_cursor(win->dpy, win->surface_id, cursor_shape);
}

static void on_wl_key(void* user, uint32_t sid, uint32_t keycode, uint32_t state, uint32_t mods, uint32_t ch) {
    ui_window_t* win = (ui_window_t*)user;
    if (!win || sid != win->surface_id) return;
    if (win->cb.on_key) win->cb.on_key(win, keycode, state != 0u, mods, (char)(ch & 0xFFu), win->user);
}

ui_window_t* ui_window_create(const char* title, uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) return NULL;
    ui_window_t* win = (ui_window_t*)calloc(1, sizeof(ui_window_t));
    if (!win) return NULL;
    win->shm_fd = -1;
    win->w      = width;
    win->h      = height;
    win->stride = width * 4u;
    win->size   = win->stride * height;

    win->dpy = wl_display_connect("wayland-0");
    if (!win->dpy) {
        free(win);
        return NULL;
    }

    wl_client_callbacks_t wcb;
    memset(&wcb, 0, sizeof(wcb));
    wcb.on_surface_configure = on_wl_configure;
    wcb.on_toplevel_close    = on_wl_close;
    wcb.on_pointer_motion    = on_wl_pointer_motion;
    wcb.on_pointer_leave     = on_wl_pointer_leave;
    wcb.on_pointer_button    = on_wl_pointer_button;
    wcb.on_keyboard_key      = on_wl_key;
    wl_display_set_callbacks(win->dpy, &wcb, win);

    win->comp_id = wl_display_bind_global(win->dpy, WL_GLOBAL_COMPOSITOR);
    win->shm_id  = wl_display_bind_global(win->dpy, WL_GLOBAL_SHM);
    win->xdg_id  = wl_display_bind_global(win->dpy, WL_GLOBAL_XDG_WM_BASE);
    wl_display_roundtrip(win->dpy);

    static uint32_t s_seq = 0;
    char shm_name[64];
    snprintf(shm_name, sizeof(shm_name), "/ui-win-%u", ++s_seq);
    win->shm_fd = shm_open(shm_name, O_RDWR | O_CREAT, 0600);
    if (win->shm_fd < 0 || ftruncate(win->shm_fd, (off_t)win->size) != 0) {
        ui_window_destroy(win);
        return NULL;
    }

    void* mem = mmap(NULL, win->size, PROT_READ | PROT_WRITE, MAP_SHARED, win->shm_fd, 0);
    if (mem == MAP_FAILED) {
        ui_window_destroy(win);
        return NULL;
    }
    win->pixels  = (uint32_t*)mem;
    win->backbuf = (uint32_t*)calloc(1, win->size);
    if (!win->backbuf) {
        ui_window_destroy(win);
        return NULL;
    }

    win->surface_id  = wl_compositor_create_surface(win->dpy, win->comp_id);
    win->toplevel_id = xdg_wm_base_create_toplevel(win->dpy, win->xdg_id, win->surface_id,
                                                   (title && title[0] != '\0') ? title : "irisOS App");
    win->pool_id = wl_shm_create_pool(win->dpy, win->shm_id, win->shm_fd, win->size);
    win->buf_id  = wl_shm_pool_create_buffer(win->dpy, win->pool_id, 0, win->w, win->h,
                                             win->stride, WL_SHM_FORMAT_ARGB8888);

    if (FT_Init_FreeType(&win->ft) == 0) {
        FT_New_Face(win->ft, UI_FONT_PATH_SANS,        0, &win->face_sans);
        FT_New_Face(win->ft, UI_FONT_PATH_SANS_ITALIC, 0, &win->face_sans_it);
        FT_New_Face(win->ft, UI_FONT_PATH_MONO,        0, &win->face_mono);
        FT_New_Face(win->ft, UI_FONT_PATH_MONO_ITALIC, 0, &win->face_mono_it);
        FT_New_Face(win->ft, UI_FONT_PATH_ICONS,       0, &win->face_icons);
    }

    win->running = true;
    win->dirty   = true;
    return win;
}

void ui_window_destroy(ui_window_t* win) {
    if (!win) return;
    if (win->dpy) {
        if (win->surface_id) wl_surface_destroy(win->dpy, win->surface_id);
        if (win->buf_id)     wl_buffer_destroy(win->dpy, win->buf_id);
        if (win->pool_id)    wl_shm_pool_destroy(win->dpy, win->pool_id);
        wl_display_disconnect(win->dpy);
    }
    if (win->face_sans)    FT_Done_Face(win->face_sans);
    if (win->face_sans_it) FT_Done_Face(win->face_sans_it);
    if (win->face_mono)    FT_Done_Face(win->face_mono);
    if (win->face_mono_it) FT_Done_Face(win->face_mono_it);
    if (win->face_icons)   FT_Done_Face(win->face_icons);
    if (win->ft)           FT_Done_FreeType(win->ft);
    if (win->backbuf)      free(win->backbuf);
    if (win->pixels && win->size > 0) munmap(win->pixels, win->size);
    if (win->shm_fd >= 0)  close(win->shm_fd);
    free(win);
}

void ui_window_quit(ui_window_t* win) {
    if (win) win->running = false;
}

void ui_window_invalidate(ui_window_t* win) {
    if (win) win->dirty = true;
}

uint32_t ui_window_width(const ui_window_t* win)  { return win ? win->w : 0; }
uint32_t ui_window_height(const ui_window_t* win) { return win ? win->h : 0; }

void ui_draw_rect(ui_window_t* win, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t argb) {
    if (!win || !win->backbuf || w == 0 || h == 0) return;
    int32_t x0 = (x < 0) ? 0 : x;
    int32_t y0 = (y < 0) ? 0 : y;
    int32_t x1 = x + (int32_t)w; if (x1 > (int32_t)win->w) x1 = (int32_t)win->w;
    int32_t y1 = y + (int32_t)h; if (y1 > (int32_t)win->h) y1 = (int32_t)win->h;
    for (int32_t row = y0; row < y1; ++row) {
        uint32_t* p = win->backbuf + (size_t)row * win->w;
        for (int32_t col = x0; col < x1; ++col) p[col] = argb;
    }
}

void ui_draw_rect_alpha(ui_window_t* win, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t argb) {
    if (!win || !win->backbuf || w == 0 || h == 0) return;
    uint32_t a = (argb >> 24) & 0xFFu;
    if (a == 0) return;
    if (a == 255) { ui_draw_rect(win, x, y, w, h, argb); return; }
    uint32_t sr = (argb >> 16) & 0xFFu;
    uint32_t sg = (argb >> 8)  & 0xFFu;
    uint32_t sb = argb & 0xFFu;
    uint32_t ia = 255u - a;
    int32_t x0 = (x < 0) ? 0 : x;
    int32_t y0 = (y < 0) ? 0 : y;
    int32_t x1 = x + (int32_t)w; if (x1 > (int32_t)win->w) x1 = (int32_t)win->w;
    int32_t y1 = y + (int32_t)h; if (y1 > (int32_t)win->h) y1 = (int32_t)win->h;
    for (int32_t row = y0; row < y1; ++row) {
        uint32_t* p = win->backbuf + (size_t)row * win->w;
        for (int32_t col = x0; col < x1; ++col) {
            uint32_t d = p[col];
            uint32_t dr = ((sr * a) + (((d >> 16) & 0xFFu) * ia)) / 255u;
            uint32_t dg = ((sg * a) + (((d >> 8)  & 0xFFu) * ia)) / 255u;
            uint32_t db = ((sb * a) + ((d & 0xFFu) * ia)) / 255u;
            p[col] = 0xFF000000u | (dr << 16) | (dg << 8) | db;
        }
    }
}

void ui_draw_border(ui_window_t* win, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t argb) {
    if (!win || w < 2 || h < 2) return;
    ui_draw_rect(win, x, y, w, 1, argb);
    ui_draw_rect(win, x, y + (int32_t)h - 1, w, 1, argb);
    ui_draw_rect(win, x, y, 1, h, argb);
    ui_draw_rect(win, x + (int32_t)w - 1, y, 1, h, argb);
}

void ui_draw_line(ui_window_t* win, int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t argb) {
    if (!win || !win->backbuf) return;
    int32_t dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
    int32_t dy = (y1 > y0) ? (y1 - y0) : (y0 - y1);
    int32_t sx = (x0 < x1) ? 1 : -1;
    int32_t sy = (y0 < y1) ? 1 : -1;
    int32_t err = dx - dy;
    for (;;) {
        if (x0 >= 0 && x0 < (int32_t)win->w && y0 >= 0 && y0 < (int32_t)win->h) {
            win->backbuf[(size_t)y0 * win->w + (size_t)x0] = argb;
        }
        if (x0 == x1 && y0 == y1) break;
        int32_t e2 = err * 2;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 <  dx) { err += dx; y0 += sy; }
    }
}

void ui_draw_text(ui_window_t* win, int32_t x, int32_t y, uint32_t px_size,
                  uint32_t weight, bool italic, bool mono, const char* text, uint32_t argb) {
    if (!win || !win->backbuf || !text) return;
    FT_Face face = select_face(win, italic, mono);
    if (!face) return;
    set_var_weight(win, face, weight);
    set_px_size(win, face, px_size);
    int32_t pen_x = x;
    int32_t baseline = y + (int32_t)px_size;
    for (const char* p = text; *p != '\0'; ++p) {
        if (FT_Load_Char(face, (FT_ULong)(uint8_t)*p, FT_LOAD_RENDER) != 0) continue;
        FT_GlyphSlot g = face->glyph;
        blend_glyph(win->backbuf, win->w, win->h,
                    pen_x + g->bitmap_left, baseline - g->bitmap_top, &g->bitmap, argb);
        pen_x += (int32_t)(g->advance.x >> 6);
    }
}

int32_t ui_measure_text(ui_window_t* win, uint32_t px_size, uint32_t weight,
                        bool italic, bool mono, const char* text) {
    if (!win || !text) return 0;
    FT_Face face = select_face(win, italic, mono);
    if (!face) return 0;
    set_var_weight(win, face, weight);
    set_px_size(win, face, px_size);
    int32_t w = 0;
    for (const char* p = text; *p != '\0'; ++p) {
        if (FT_Load_Char(face, (FT_ULong)(uint8_t)*p, FT_LOAD_DEFAULT) == 0) {
            w += (int32_t)(face->glyph->advance.x >> 6);
        }
    }
    return w;
}

void ui_draw_icon(ui_window_t* win, int32_t x, int32_t y, uint32_t px_size,
                  uint32_t codepoint, uint32_t argb) {
    if (!win || !win->backbuf || !win->face_icons) return;
    set_px_size(win, win->face_icons, px_size);
    if (FT_Load_Char(win->face_icons, codepoint, FT_LOAD_RENDER) != 0) return;
    FT_GlyphSlot g = win->face_icons->glyph;
    blend_glyph(win->backbuf, win->w, win->h,
                x + g->bitmap_left, y + (int32_t)px_size - g->bitmap_top, &g->bitmap, argb);
}

void ui_draw_tooltip(ui_window_t* win, int32_t anchor_x, int32_t anchor_y, const char* text) {
    if (!win || !text || text[0] == '\0') return;
    int32_t tw = ui_measure_text(win, 11, UI_FONT_WEIGHT_REGULAR, false, false, text);
    int32_t bw = tw + 16;
    int32_t bh = 24;
    int32_t bx = anchor_x;
    int32_t by = anchor_y;
    if (bx + bw > (int32_t)win->w - 4) bx = (int32_t)win->w - bw - 4;
    if (bx < 4) bx = 4;
    if (by + bh > (int32_t)win->h - 4) by = (int32_t)win->h - bh - 4;
    if (by < 4) by = 4;
    ui_draw_rect(win, bx, by, (uint32_t)bw, (uint32_t)bh, 0xFF1F242Du);
    ui_draw_border(win, bx, by, (uint32_t)bw, (uint32_t)bh, 0xFF3E4654u);
    ui_draw_text(win, bx + 8, by + 5, 11, UI_FONT_WEIGHT_REGULAR, false, false, text, 0xFFFFFFFFu);
}

/* ==============================================================================
 * Per-User Dynamic Cosmo Theme & Accent API (<home_dir>/.theme.conf)
 * ============================================================================== */

static uint32_t g_ui_accent       = UI_COLOR_ACCENT;
static char     g_ui_home_dir[64] = "";
static bool     g_ui_theme_init   = false;

static void ui_ensure_home_dir(void) {
    if (g_ui_home_dir[0] != '\0') return;
    zx_handle_t fch = (iris_get_fs_channel != NULL) ? iris_get_fs_channel() : ZX_HANDLE_INVALID;
    if (fch == ZX_HANDLE_INVALID) return;
    static uint32_t s_tx = 6400u;
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_FS, IRIS_FS_OP_GET_ACTIVE_USER, ++s_tx, 0);
    if (zx_channel_write(fch, 0, &req, sizeof(req), NULL, 0) != ZX_OK) return;
    zx_signals_t obs = 0;
    if (zx_object_wait_one(fch, ZX_CHANNEL_READABLE, zx_deadline_after(500000000ULL), &obs) != ZX_OK) return;
    uint8_t rb[sizeof(iris_msg_hdr_t) + sizeof(iris_user_profile_info_t)] __attribute__((aligned(8)));
    uint32_t ab = 0, ah = 0;
    if (zx_channel_read(fch, 0, rb, NULL, sizeof(rb), 0, &ab, &ah) == ZX_OK && ab >= sizeof(rb)) {
        const iris_msg_hdr_t* rep = (const iris_msg_hdr_t*)rb;
        if (rep->status == ZX_OK) {
            const iris_user_profile_info_t* p = (const iris_user_profile_info_t*)(rb + sizeof(iris_msg_hdr_t));
            snprintf(g_ui_home_dir, sizeof(g_ui_home_dir), "%s", p->home_dir);
        }
    }
}

uint32_t ui_theme_darken(uint32_t argb, uint32_t pct) {
    if (pct > 100u) pct = 100u;
    uint32_t scale = 100u - pct;
    uint32_t a = (argb >> 24) & 0xFFu;
    uint32_t r = (((argb >> 16) & 0xFFu) * scale) / 100u;
    uint32_t g = (((argb >> 8)  & 0xFFu) * scale) / 100u;
    uint32_t b = ((argb & 0xFFu) * scale) / 100u;
    return (a << 24) | (r << 16) | (g << 8) | b;
}

bool ui_theme_refresh(void) {
    static time_t s_last_mtime = -1;
    static off_t  s_last_size  = -1;
    static char   s_last_path[128] = "";

    ui_ensure_home_dir();
    g_ui_theme_init = true;
    uint32_t prev = g_ui_accent;
    if (g_ui_home_dir[0] == '\0') return false;
    char path[128];
    snprintf(path, sizeof(path), "%s/.theme.conf", g_ui_home_dir);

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
            if (v != 0) g_ui_accent = 0xFF000000u | (uint32_t)(v & 0x00FFFFFFu);
        }
    }
    fclose(f);
    snprintf(s_last_path, sizeof(s_last_path), "%s", path);
    s_last_mtime = st.st_mtime;
    s_last_size  = st.st_size;
    return g_ui_accent != prev;
}

uint32_t ui_theme_get_accent(void) {
    if (!g_ui_theme_init) ui_theme_refresh();
    return g_ui_accent;
}

uint32_t ui_theme_get_accent_hover(void) {
    return ui_theme_darken(ui_theme_get_accent(), 14u);
}

uint32_t ui_theme_get_accent_active(void) {
    return ui_theme_darken(ui_theme_get_accent(), 26u);
}

bool ui_theme_set_accent(uint32_t argb) {
    ui_ensure_home_dir();
    g_ui_accent = 0xFF000000u | (argb & 0x00FFFFFFu);
    g_ui_theme_init = true;
    if (g_ui_home_dir[0] == '\0') return false;
    char path[128];
    snprintf(path, sizeof(path), "%s/.theme.conf", g_ui_home_dir);
    FILE* f = fopen(path, "w");
    if (!f) return false;
    fprintf(f, "accent=%08X\n", (unsigned int)g_ui_accent);
    fclose(f);
    return true;
}

const char* ui_theme_user_home(void) {
    ui_ensure_home_dir();
    return g_ui_home_dir;
}

/* ==============================================================================
 * Bootswatch Cosmo Metro Widgets (0px Sharp Corners)
 * ============================================================================== */

void ui_draw_button(ui_window_t* win, int32_t x, int32_t y, uint32_t w, uint32_t h,
                    const char* label, uint32_t bg, uint32_t fg, bool hovered, bool pressed) {
    if (!win || w == 0 || h == 0) return;
    uint32_t fill = pressed ? ui_theme_darken(bg, 22u) : (hovered ? ui_theme_darken(bg, 12u) : bg);
    ui_draw_rect(win, x, y, w, h, fill);
    if (label && label[0] != '\0') {
        int32_t tw = ui_measure_text(win, 13, UI_FONT_WEIGHT_REGULAR, false, false, label);
        int32_t tx = x + ((int32_t)w - tw) / 2;
        int32_t ty = y + ((int32_t)h - 14) / 2 + (pressed ? 1 : 0);
        ui_draw_text(win, tx, ty, 13, UI_FONT_WEIGHT_REGULAR, false, false, label, fg);
    }
}

void ui_draw_progress_bar(ui_window_t* win, int32_t x, int32_t y, uint32_t w, uint32_t h,
                          uint32_t pct, uint32_t fill_col) {
    if (!win || w == 0 || h == 0) return;
    if (pct > 100u) pct = 100u;
    ui_draw_rect(win, x, y, w, h, UI_COLOR_BG_HOVER);
    uint32_t fw = (w * pct) / 100u;
    if (fw > 0) ui_draw_rect(win, x, y, fw, h, fill_col);
}

void ui_draw_badge(ui_window_t* win, int32_t x, int32_t y, const char* text,
                   uint32_t bg, uint32_t fg) {
    if (!win || !text || text[0] == '\0') return;
    int32_t tw = ui_measure_text(win, 11, UI_FONT_WEIGHT_SEMIBOLD, false, false, text);
    ui_draw_rect(win, x, y, (uint32_t)(tw + 14), 20u, bg);
    ui_draw_text(win, x + 7, y + 4, 11, UI_FONT_WEIGHT_SEMIBOLD, false, false, text, fg);
}

void ui_draw_image(ui_window_t* win, int32_t x, int32_t y, const ui_image_t* img) {
    if (!win || !win->backbuf || !img || !img->pixels) return;
    for (uint32_t r = 0; r < img->height; ++r) {
        int32_t py = y + (int32_t)r;
        if (py < 0 || py >= (int32_t)win->h) continue;
        const uint32_t* srow = img->pixels + (size_t)r * img->width;
        uint32_t* drow = win->backbuf + (size_t)py * win->w;
        for (uint32_t c = 0; c < img->width; ++c) {
            int32_t px = x + (int32_t)c;
            if (px < 0 || px >= (int32_t)win->w) continue;
            uint32_t sp = srow[c];
            uint32_t a = (sp >> 24) & 0xFFu;
            if (a == 0) continue;
            if (a == 255) {
                drow[px] = sp;
            } else {
                uint32_t dp = drow[px];
                uint32_t ia = 255u - a;
                uint32_t dr = ((((sp >> 16) & 0xFFu) * a) + (((dp >> 16) & 0xFFu) * ia)) / 255u;
                uint32_t dg = ((((sp >> 8)  & 0xFFu) * a) + (((dp >> 8)  & 0xFFu) * ia)) / 255u;
                uint32_t db = (((sp & 0xFFu) * a) + ((dp & 0xFFu) * ia)) / 255u;
                drow[px] = 0xFF000000u | (dr << 16) | (dg << 8) | db;
            }
        }
    }
}

static void ui_window_present(ui_window_t* win) {
    if (!win || !win->pixels || !win->backbuf) return;
    memcpy(win->pixels, win->backbuf, win->size);
    wl_surface_attach(win->dpy, win->surface_id, win->buf_id, 0, 0);
    wl_surface_damage(win->dpy, win->surface_id, 0, 0, (int32_t)win->w, (int32_t)win->h);
    wl_surface_commit(win->dpy, win->surface_id);
}

int ui_window_run(ui_window_t* win, const ui_callbacks_t* cb, void* user, int tick_ms) {
    if (!win || !cb) return -1;
    win->cb   = *cb;
    win->user = user;

    struct pollfd pfd;
    pfd.fd     = wl_display_get_fd(win->dpy);
    pfd.events = POLLIN;

    uint64_t interval_ns = (uint64_t)((tick_ms > 0) ? tick_ms : 1000) * 1000000ULL;
    uint64_t next_tick_ns = (uint64_t)zx_clock_get_monotonic() + interval_ns;

    while (win->running) {
        if (win->dirty) {
            win->dirty = false;
            if (win->cb.on_draw) win->cb.on_draw(win, win->user);
            ui_window_present(win);
        }

        uint64_t now_ns = (uint64_t)zx_clock_get_monotonic();
        int timeout_ms = 0;
        if (now_ns < next_tick_ns) {
            uint64_t rem_ms = (next_tick_ns - now_ns + 999999ULL) / 1000000ULL;
            timeout_ms = (rem_ms > 1000ULL) ? 1000 : (int)rem_ms;
        }

        pfd.revents = 0;
        int rc = poll(&pfd, 1, timeout_ms);
        if (rc < 0) break;
        if (rc > 0) {
            if (pfd.revents & POLLHUP) break;
            if (wl_display_dispatch_nonblock(win->dpy) < 0) break;
        }

        now_ns = (uint64_t)zx_clock_get_monotonic();
        if (now_ns >= next_tick_ns) {
            next_tick_ns = now_ns + interval_ns;
            if (win->cb.on_tick) win->cb.on_tick(win, win->user);
        }
    }
    return 0;
}
