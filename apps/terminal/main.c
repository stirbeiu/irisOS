/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: apps/terminal/main.c
 * Purpose: Interactive Ring 3 Graphical Terminal Emulator (`apps/terminal`).
 *          Creates a translucent desktop window via `libiris_gui`, spawns
 *          Toybox `/bin/sh` attached to `iris_pty`, bridges keyboard events
 *          to PTY input and PTY output to a VT100/ANSI character cell grid,
 *          and renders anti-aliased FreeType 2 typography over a translucent
 *          surface (`0xC8101014`).
 *
 * Licensing: MIT License (Zone 1/2 compatible).
 */

#include <wayland-client.h>
#include <iris/ipc.h>
#include <iris/pty.h>
#include <iris/fd_table.h>

#include <zircon/process.h>
#include <zircon/processargs.h>
#include <zircon/syscalls.h>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct term_wl_window {
    wl_display_t* dpy;
    uint32_t      comp_id;
    uint32_t      shm_id;
    uint32_t      xdg_id;
    uint32_t      surface_id;
    uint32_t      toplevel_id;
    uint32_t      pool_id;
    uint32_t      buf_id;
    int           shm_fd;
    uint32_t      width;
    uint32_t      height;
    uint32_t      stride;
    uint32_t      size;
    uint32_t*     pixels;
    uint32_t*     backbuf;
} iris_window_t;

static zx_handle_t g_term_pty_ch = ZX_HANDLE_INVALID;
static bool        g_term_got_key = false;

static void term_reset_grid(bool show_banner);
static bool render_terminal_surface(iris_window_t* win, bool force_full);
static void term_resize_grid(int new_cols, int new_rows);

static bool g_term_running = true;
static bool g_term_force_full = false;

static void on_term_wl_close(void* user, uint32_t tid) {
    (void)user; (void)tid;
    g_term_running = false;
}

static void on_term_wl_configure(void* user, uint32_t sid, uint32_t serial, uint32_t w, uint32_t h) {
    (void)sid; (void)serial;
    iris_window_t* win = (iris_window_t*)user;
    if (!win || w < 200u || h < 120u) return;
    if (w == win->width && h == win->height) return;

    uint32_t new_stride = w * 4u;
    uint32_t new_size   = new_stride * h;
    static uint32_t s_rseq = 100u;
    char shm_name[64];
    snprintf(shm_name, sizeof(shm_name), "/term-wl-%u", ++s_rseq);
    int new_fd = shm_open(shm_name, O_RDWR | O_CREAT, 0600);
    if (new_fd < 0 || ftruncate(new_fd, (off_t)new_size) != 0) {
        if (new_fd >= 0) close(new_fd);
        return;
    }
    void* new_mem = mmap(NULL, new_size, PROT_READ | PROT_WRITE, MAP_SHARED, new_fd, 0);
    if (new_mem == MAP_FAILED) {
        close(new_fd);
        return;
    }
    uint32_t* new_back = (uint32_t*)calloc(1, new_size);
    if (!new_back) {
        munmap(new_mem, new_size);
        close(new_fd);
        return;
    }

    if (win->buf_id)  wl_buffer_destroy(win->dpy, win->buf_id);
    if (win->pool_id) wl_shm_pool_destroy(win->dpy, win->pool_id);
    if (win->backbuf) free(win->backbuf);
    if (win->pixels && win->size > 0) munmap(win->pixels, win->size);
    if (win->shm_fd >= 0) close(win->shm_fd);

    win->shm_fd  = new_fd;
    win->pixels  = (uint32_t*)new_mem;
    win->backbuf = new_back;
    win->width   = w;
    win->height  = h;
    win->stride  = new_stride;
    win->size    = new_size;
    win->pool_id = wl_shm_create_pool(win->dpy, win->shm_id, win->shm_fd, win->size);
    win->buf_id  = wl_shm_pool_create_buffer(win->dpy, win->pool_id, 0, win->width, win->height,
                                             win->stride, WL_SHM_FORMAT_ARGB8888);

    int new_cols = ((int)w - 2 * 16) / 8;
    int new_rows = ((int)h - 2 * 12) / 18;
    term_resize_grid(new_cols, new_rows);
    g_term_force_full = true;
}

static void on_term_wl_key(void* user, uint32_t sid, uint32_t keycode, uint32_t state, uint32_t mods, uint32_t utf8_ch) {
    (void)user; (void)sid; (void)mods;
    if (state != 1u || g_term_pty_ch == ZX_HANDLE_INVALID) return;
    g_term_got_key = true;

    const char* esc_seq = NULL;
    switch (keycode) {
        case 103u: esc_seq = "\033[A";  break; /* KEY_UP */
        case 108u: esc_seq = "\033[B";  break; /* KEY_DOWN */
        case 106u: esc_seq = "\033[C";  break; /* KEY_RIGHT */
        case 105u: esc_seq = "\033[D";  break; /* KEY_LEFT */
        case 102u: esc_seq = "\033[H";  break; /* KEY_HOME */
        case 107u: esc_seq = "\033[F";  break; /* KEY_END */
        case 111u: esc_seq = "\033[3~"; break; /* KEY_DELETE */
        default: break;
    }
    if (esc_seq != NULL) {
        iris_pty_inject(g_term_pty_ch, esc_seq, strlen(esc_seq));
        return;
    }

    uint8_t ch = (uint8_t)(utf8_ch & 0xFFu);
    if (ch == 0x0Cu) { /* Ctrl+L clears screen */
        term_reset_grid(false);
        iris_pty_inject(g_term_pty_ch, "\n", 1);
    } else if (ch != 0) {
        char c = (char)ch;
        iris_pty_inject(g_term_pty_ch, &c, 1);
    }
}

static iris_window_t* term_wl_window_create(const char* title, uint32_t width, uint32_t height) {
    iris_window_t* win = (iris_window_t*)calloc(1, sizeof(iris_window_t));
    if (!win) return NULL;
    win->shm_fd = -1;
    win->width  = width;
    win->height = height;
    win->stride = width * 4u;
    win->size   = win->stride * height;

    win->dpy = wl_display_connect("wayland-0");
    if (!win->dpy) { free(win); return NULL; }

    wl_client_callbacks_t cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_keyboard_key      = on_term_wl_key;
    cb.on_surface_configure = on_term_wl_configure;
    cb.on_toplevel_close    = on_term_wl_close;
    wl_display_set_callbacks(win->dpy, &cb, win);

    win->comp_id = wl_display_bind_global(win->dpy, WL_GLOBAL_COMPOSITOR);
    win->shm_id  = wl_display_bind_global(win->dpy, WL_GLOBAL_SHM);
    win->xdg_id  = wl_display_bind_global(win->dpy, WL_GLOBAL_XDG_WM_BASE);
    wl_display_roundtrip(win->dpy);

    static uint32_t s_seq = 0;
    char shm_name[64];
    snprintf(shm_name, sizeof(shm_name), "/term-wl-%u", ++s_seq);
    win->shm_fd = shm_open(shm_name, O_RDWR | O_CREAT, 0600);
    if (win->shm_fd < 0 || ftruncate(win->shm_fd, (off_t)win->size) != 0) {
        if (win->shm_fd >= 0) close(win->shm_fd);
        wl_display_disconnect(win->dpy);
        free(win);
        return NULL;
    }
    void* mem = mmap(NULL, win->size, PROT_READ | PROT_WRITE, MAP_SHARED, win->shm_fd, 0);
    if (mem == MAP_FAILED) {
        close(win->shm_fd);
        wl_display_disconnect(win->dpy);
        free(win);
        return NULL;
    }
    win->pixels      = (uint32_t*)mem;
    win->backbuf     = (uint32_t*)calloc(1, win->size);
    if (!win->backbuf) {
        munmap(win->pixels, win->size);
        close(win->shm_fd);
        wl_display_disconnect(win->dpy);
        free(win);
        return NULL;
    }
    win->surface_id  = wl_compositor_create_surface(win->dpy, win->comp_id);
    win->toplevel_id = xdg_wm_base_create_toplevel(win->dpy, win->xdg_id, win->surface_id, title);
    xdg_toplevel_set_app_id(win->dpy, win->xdg_id, win->surface_id, "terminal");
    xdg_toplevel_set_caps(win->dpy, win->xdg_id, win->surface_id, WL_WIN_CAP_ALL);
    wl_surface_set_cursor(win->dpy, win->surface_id, WL_CURSOR_IBEAM);
    win->pool_id     = wl_shm_create_pool(win->dpy, win->shm_id, win->shm_fd, win->size);
    win->buf_id      = wl_shm_pool_create_buffer(win->dpy, win->pool_id, 0, win->width, win->height,
                                                 win->stride, WL_SHM_FORMAT_ARGB8888);
    return win;
}

static void term_wl_window_destroy(iris_window_t* win) {
    if (!win) return;
    if (win->dpy) {
        if (win->surface_id) wl_surface_destroy(win->dpy, win->surface_id);
        if (win->buf_id)     wl_buffer_destroy(win->dpy, win->buf_id);
        if (win->pool_id)    wl_shm_pool_destroy(win->dpy, win->pool_id);
        wl_display_disconnect(win->dpy);
    }
    if (win->backbuf) free(win->backbuf);
    if (win->pixels && win->size > 0) munmap(win->pixels, win->size);
    if (win->shm_fd >= 0) close(win->shm_fd);
    free(win);
}
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* ==============================================================================
 * Terminal Window & Grid Constants
 * ============================================================================== */

#define TERM_WIN_W            580u
#define TERM_WIN_H            360u
#define TERM_WIN_X            52
#define TERM_WIN_Y            72

#define TERM_PAD_X            16
#define TERM_PAD_Y            12
#define TERM_CELL_W           8
#define TERM_CELL_H           18
#define TERM_MAX_COLS         240
#define TERM_MAX_ROWS         96
static int g_term_cols = 68;
static int g_term_rows = 18;
#define TERM_COLS             g_term_cols
#define TERM_ROWS             g_term_rows
#define TERM_FONT_PX          13u

/* Premultiplied ARGB8888 colors */
#define TERM_BG_DEFAULT       0xC8101014u /* ~78% opacity premultiplied dark */
#define TERM_FG_DEFAULT       0xFFD8DEE9u /* Crisp off-white terminal foreground */
#define TERM_FG_BRIGHT        0xFFFFFFFFu
#define TERM_CURSOR_COLOR     0xFFE5E9F0u

#include <ui/theme.h>

#define JETBRAINS_VAR_PATH     UI_FONT_PATH_MONO
#define JETBRAINS_IT_VAR_PATH  UI_FONT_PATH_MONO_ITALIC
#define JETBRAINS_REGULAR_PATH UI_FONT_PATH_MONO
#define JETBRAINS_BOLD_PATH    UI_FONT_PATH_MONO
#define INTER_VAR_PATH         UI_FONT_PATH_SANS
#define INTER_REGULAR_PATH     UI_FONT_PATH_SANS
#define INTER_BOLD_PATH        UI_FONT_PATH_SANS

extern char** environ;

static char g_session_user[64] = "admin";
static char g_session_home[128] = "/Users/admin";

/* ==============================================================================
 * ANSI 16-Color Palette (ARGB8888)
 * ============================================================================== */

static const uint32_t k_ansi_colors[16] = {
    0xFF1E222Au, /* 0: Black */
    0xFFE06C75u, /* 1: Red */
    0xFF98C379u, /* 2: Green */
    0xFFE5C07Bu, /* 3: Yellow */
    0xFF61AFEFu, /* 4: Blue */
    0xFFC678DDu, /* 5: Magenta */
    0xFF56B6C2u, /* 6: Cyan */
    0xFFD8DEE9u, /* 7: White (default fg) */
    0xFF5C6370u, /* 8: Bright Black (Gray) */
    0xFFEF596Fu, /* 9: Bright Red */
    0xFF89CA78u, /* 10: Bright Green */
    0xFFD19A66u, /* 11: Bright Yellow */
    0xFF61AFEFu, /* 12: Bright Blue */
    0xFFD55FDEu, /* 13: Bright Magenta */
    0xFF2BBAC5u, /* 14: Bright Cyan */
    0xFFFFFFFFu  /* 15: Bright White */
};

/* ==============================================================================
 * Embedded 8x8 Fallback Font
 * ============================================================================== */

static const uint8_t k_font8x8[95][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* ' ' */
    {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, /* '!' */
    {0x6C,0x6C,0x48,0x00,0x00,0x00,0x00,0x00}, /* '"' */
    {0x6C,0x6C,0xFE,0x6C,0xFE,0x6C,0x6C,0x00}, /* '#' */
    {0x18,0x7E,0xC0,0x7C,0x06,0xFC,0x18,0x00}, /* '$' */
    {0x00,0xC6,0xCC,0x18,0x30,0x66,0xC6,0x00}, /* '%' */
    {0x38,0x6C,0x38,0x76,0xDC,0xCC,0x76,0x00}, /* '&' */
    {0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00}, /* ''' */
    {0x0C,0x18,0x30,0x30,0x30,0x18,0x0C,0x00}, /* '(' */
    {0x30,0x18,0x0C,0x0C,0x0C,0x18,0x30,0x00}, /* ')' */
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, /* '*' */
    {0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00}, /* '+' */
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x30}, /* ',' */
    {0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00}, /* '-' */
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00}, /* '.' */
    {0x06,0x0C,0x18,0x30,0x60,0xC0,0x80,0x00}, /* '/' */
    {0x7C,0xC6,0xCE,0xD6,0xE6,0xC6,0x7C,0x00}, /* '0' */
    {0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0x00}, /* '1' */
    {0x7C,0xC6,0x06,0x1C,0x30,0x66,0xFE,0x00}, /* '2' */
    {0x7C,0xC6,0x06,0x3C,0x06,0xC6,0x7C,0x00}, /* '3' */
    {0x1C,0x3C,0x6C,0xCC,0xFE,0x0C,0x1E,0x00}, /* '4' */
    {0xFE,0xC0,0xFC,0x06,0x06,0xC6,0x7C,0x00}, /* '5' */
    {0x38,0x60,0xC0,0xFC,0xC6,0xC6,0x7C,0x00}, /* '6' */
    {0xFE,0xC6,0x0C,0x18,0x30,0x30,0x30,0x00}, /* '7' */
    {0x7C,0xC6,0xC6,0x7C,0xC6,0xC6,0x7C,0x00}, /* '8' */
    {0x7C,0xC6,0xC6,0x7E,0x06,0x0C,0x78,0x00}, /* '9' */
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x00}, /* ':' */
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x30}, /* ';' */
    {0x0C,0x18,0x30,0x60,0x30,0x18,0x0C,0x00}, /* '<' */
    {0x00,0x00,0x7E,0x00,0x00,0x7E,0x00,0x00}, /* '=' */
    {0x30,0x18,0x0C,0x06,0x0C,0x18,0x30,0x00}, /* '>' */
    {0x7C,0xC6,0x0C,0x18,0x18,0x00,0x18,0x00}, /* '?' */
    {0x7C,0xC6,0xDE,0xDE,0xDE,0xC0,0x78,0x00}, /* '@' */
    {0x38,0x6C,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, /* 'A' */
    {0xFC,0x66,0x66,0x7C,0x66,0x66,0xFC,0x00}, /* 'B' */
    {0x3C,0x66,0xC0,0xC0,0xC0,0x66,0x3C,0x00}, /* 'C' */
    {0xF8,0x6C,0x66,0x66,0x66,0x6C,0xF8,0x00}, /* 'D' */
    {0xFE,0x62,0x68,0x78,0x68,0x62,0xFE,0x00}, /* 'E' */
    {0xFE,0x62,0x68,0x78,0x68,0x60,0xF0,0x00}, /* 'F' */
    {0x3C,0x66,0xC0,0xC0,0xCE,0x66,0x3E,0x00}, /* 'G' */
    {0xC6,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, /* 'H' */
    {0x3C,0x18,0x18,0x18,0x18,0x18,0x3C,0x00}, /* 'I' */
    {0x1E,0x0C,0x0C,0x0C,0xCC,0xCC,0x78,0x00}, /* 'J' */
    {0xE6,0x66,0x6C,0x78,0x6C,0x66,0xE6,0x00}, /* 'K' */
    {0xF0,0x60,0x60,0x60,0x62,0x66,0xFE,0x00}, /* 'L' */
    {0xC6,0xEE,0xFE,0xFE,0xD6,0xC6,0xC6,0x00}, /* 'M' */
    {0xC6,0xE6,0xF6,0xDE,0xCE,0xC6,0xC6,0x00}, /* 'N' */
    {0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, /* 'O' */
    {0xFC,0x66,0x66,0x7C,0x60,0x60,0xF0,0x00}, /* 'P' */
    {0x7C,0xC6,0xC6,0xC6,0xD6,0xDE,0x7C,0x06}, /* 'Q' */
    {0xFC,0x66,0x66,0x7C,0x6C,0x66,0xE6,0x00}, /* 'R' */
    {0x7C,0xC6,0x60,0x38,0x0C,0xC6,0x7C,0x00}, /* 'S' */
    {0x7E,0x7E,0x5A,0x18,0x18,0x18,0x3C,0x00}, /* 'T' */
    {0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, /* 'U' */
    {0xC6,0xC6,0xC6,0xC6,0xC6,0x6C,0x38,0x00}, /* 'V' */
    {0xC6,0xC6,0xD6,0xFE,0xFE,0xEE,0xC6,0x00}, /* 'W' */
    {0xC6,0xC6,0x6C,0x38,0x6C,0xC6,0xC6,0x00}, /* 'X' */
    {0x66,0x66,0x66,0x3C,0x18,0x18,0x3C,0x00}, /* 'Y' */
    {0xFE,0xC6,0x8C,0x18,0x32,0x66,0xFE,0x00}, /* 'Z' */
    {0x3C,0x30,0x30,0x30,0x30,0x30,0x3C,0x00}, /* '[' */
    {0xC0,0x60,0x30,0x18,0x0C,0x06,0x02,0x00}, /* '\' */
    {0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00}, /* ']' */
    {0x10,0x38,0x6C,0xC6,0x00,0x00,0x00,0x00}, /* '^' */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, /* '_' */
    {0x30,0x18,0x0C,0x00,0x00,0x00,0x00,0x00}, /* '`' */
    {0x00,0x00,0x78,0x0C,0x7C,0xCC,0x76,0x00}, /* 'a' */
    {0xE0,0x60,0x7C,0x66,0x66,0x66,0xDC,0x00}, /* 'b' */
    {0x00,0x00,0x7C,0xC6,0xC0,0xC6,0x7C,0x00}, /* 'c' */
    {0x1C,0x0C,0x7C,0xCC,0xCC,0xCC,0x76,0x00}, /* 'd' */
    {0x00,0x00,0x7C,0xC6,0xFE,0xC0,0x7C,0x00}, /* 'e' */
    {0x3C,0x66,0x60,0xF8,0x60,0x60,0xF0,0x00}, /* 'f' */
    {0x00,0x00,0x76,0xCC,0xCC,0x7C,0x0C,0xF8}, /* 'g' */
    {0xE0,0x60,0x6C,0x76,0x66,0x66,0xE6,0x00}, /* 'h' */
    {0x18,0x00,0x38,0x18,0x18,0x18,0x3C,0x00}, /* 'i' */
    {0x06,0x00,0x06,0x06,0x06,0x66,0x66,0x3C}, /* 'j' */
    {0xE0,0x60,0x66,0x6C,0x78,0x6C,0xE6,0x00}, /* 'k' */
    {0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00}, /* 'l' */
    {0x00,0x00,0xEC,0xFE,0xD6,0xC6,0xC6,0x00}, /* 'm' */
    {0x00,0x00,0xDC,0x66,0x66,0x66,0x66,0x00}, /* 'n' */
    {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7C,0x00}, /* 'o' */
    {0x00,0x00,0xDC,0x66,0x66,0x7C,0x60,0xF0}, /* 'p' */
    {0x00,0x00,0x76,0xCC,0xCC,0x7C,0x0C,0x1E}, /* 'q' */
    {0x00,0x00,0xDC,0x76,0x60,0x60,0xF0,0x00}, /* 'r' */
    {0x00,0x00,0x7E,0xC0,0x7C,0x06,0xFC,0x00}, /* 's' */
    {0x30,0x30,0xFC,0x30,0x30,0x36,0x1C,0x00}, /* 't' */
    {0x00,0x00,0xCC,0xCC,0xCC,0xCC,0x76,0x00}, /* 'u' */
    {0x00,0x00,0xC6,0xC6,0xC6,0x6C,0x38,0x00}, /* 'v' */
    {0x00,0x00,0xC6,0xD6,0xFE,0xFE,0x6C,0x00}, /* 'w' */
    {0x00,0x00,0xC6,0x6C,0x38,0x6C,0xC6,0x00}, /* 'x' */
    {0x00,0x00,0xC6,0xC6,0xC6,0x7E,0x06,0xFC}, /* 'y' */
    {0x00,0x00,0xFE,0x8C,0x18,0x32,0xFE,0x00}, /* 'z' */
    {0x0E,0x18,0x18,0x70,0x18,0x18,0x0E,0x00}, /* '{' */
    {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00}, /* '|' */
    {0x70,0x18,0x18,0x0E,0x18,0x18,0x70,0x00}, /* '}' */
    {0x76,0xDC,0x00,0x00,0x00,0x00,0x00,0x00}, /* '~' */
};

/* ==============================================================================
 * O(1) FreeType 2 Glyph Cache
 * ============================================================================== */

typedef struct term_glyph {
    bool     valid;
    bool     failed;
    int16_t  bitmap_left;
    int16_t  bitmap_top;
    int16_t  advance_x;
    uint16_t width;
    uint16_t rows;
    uint8_t* alpha;
} term_glyph_t;

static FT_Library   g_ft_lib  = NULL;
static FT_Face      g_ft_face = NULL;
static term_glyph_t g_glyph_cache[2][95]; /* [0=Regular 400, 1=Bold 700] */

static void apply_term_var_weight(uint16_t weight) {
    if (!g_ft_face || !g_ft_lib) return;
    FT_MM_Var* mm_var = NULL;
    if (FT_Get_MM_Var(g_ft_face, &mm_var) != 0 || !mm_var) return;

    FT_Fixed coords[4];
    FT_UInt count = mm_var->num_axis;
    if (count > 4u) count = 4u;
    for (FT_UInt i = 0; i < count; ++i) {
        FT_Fixed val = mm_var->axis[i].def;
        if (mm_var->axis[i].tag == FT_MAKE_TAG('w', 'g', 'h', 't')) {
            FT_Fixed req = (FT_Fixed)((FT_Long)weight << 16);
            if (req < mm_var->axis[i].minimum) req = mm_var->axis[i].minimum;
            if (req > mm_var->axis[i].maximum) req = mm_var->axis[i].maximum;
            val = req;
        }
        coords[i] = val;
    }
    FT_Set_Var_Design_Coordinates(g_ft_face, count, coords);
    FT_Done_MM_Var(g_ft_lib, mm_var);
}

static void init_terminal_font(void) {
    memset(g_glyph_cache, 0, sizeof(g_glyph_cache));
    if (FT_Init_FreeType(&g_ft_lib) != 0) {
        g_ft_lib = NULL;
        return;
    }
    if (FT_New_Face(g_ft_lib, JETBRAINS_VAR_PATH, 0, &g_ft_face) != 0) {
        if (FT_New_Face(g_ft_lib, JETBRAINS_REGULAR_PATH, 0, &g_ft_face) != 0) {
            if (FT_New_Face(g_ft_lib, JETBRAINS_BOLD_PATH, 0, &g_ft_face) != 0) {
                if (FT_New_Face(g_ft_lib, INTER_VAR_PATH, 0, &g_ft_face) != 0) {
                    if (FT_New_Face(g_ft_lib, INTER_REGULAR_PATH, 0, &g_ft_face) != 0) {
                        g_ft_face = NULL;
                        return;
                    }
                }
            }
        }
    }
    FT_Set_Pixel_Sizes(g_ft_face, 0, TERM_FONT_PX);
}

static const term_glyph_t* get_term_glyph(uint8_t ch, bool bold) {
    if (!g_ft_face || ch < 32u || ch > 126u) {
        return NULL;
    }
    int style_idx = bold ? 1 : 0;
    term_glyph_t* g = &g_glyph_cache[style_idx][ch - 32u];
    if (g->valid) {
        return g->failed ? NULL : g;
    }
    g->valid = true;
    apply_term_var_weight(bold ? 700u : 400u);
    FT_Set_Pixel_Sizes(g_ft_face, 0, TERM_FONT_PX);
    if (FT_Load_Char(g_ft_face, (FT_ULong)ch, FT_LOAD_RENDER) != 0) {
        g->failed = true;
        return NULL;
    }
    FT_GlyphSlot slot = g_ft_face->glyph;
    FT_Bitmap*   bmp  = &slot->bitmap;
    g->bitmap_left = (int16_t)slot->bitmap_left;
    g->bitmap_top  = (int16_t)slot->bitmap_top;
    g->advance_x   = (int16_t)(slot->advance.x >> 6);
    g->width       = (uint16_t)bmp->width;
    g->rows        = (uint16_t)bmp->rows;
    g->alpha       = NULL;

    if (bmp->buffer != NULL && bmp->width > 0 && bmp->rows > 0) {
        size_t total = (size_t)bmp->width * (size_t)bmp->rows;
        g->alpha = (uint8_t*)malloc(total);
        if (g->alpha) {
            int pitch = (bmp->pitch < 0) ? -bmp->pitch : bmp->pitch;
            for (unsigned int r = 0; r < bmp->rows; ++r) {
                memcpy(g->alpha + ((size_t)r * bmp->width),
                       bmp->buffer + ((size_t)r * (unsigned int)pitch),
                       bmp->width);
            }
        }
    }
    return g;
}

/* ==============================================================================
 * Terminal Grid State & VT100 Parser
 * ============================================================================== */

typedef struct term_cell {
    char     ch;
    uint8_t  bold;
    uint32_t fg;
    uint32_t bg;
} term_cell_t;

typedef enum vt_state {
    VT_STATE_GROUND = 0,
    VT_STATE_ESC,
    VT_STATE_CSI,
    VT_STATE_OSC
} vt_state_t;

static term_cell_t g_grid[TERM_MAX_ROWS][TERM_MAX_COLS];
static bool        g_row_dirty[TERM_MAX_ROWS];
static int         g_cur_row      = 3;
static int         g_cur_col      = 0;
static uint32_t    g_cur_fg       = TERM_FG_DEFAULT;
static uint32_t    g_cur_bg       = TERM_BG_DEFAULT;
static uint8_t     g_cur_bold     = 0;

static vt_state_t  g_vt_state     = VT_STATE_GROUND;
static int         g_csi_params[8];
static int         g_csi_num      = 0;
static bool        g_csi_priv     = false;

static void clear_cell(term_cell_t* c) {
    c->ch   = ' ';
    c->bold = 0;
    c->fg   = TERM_FG_DEFAULT;
    c->bg   = TERM_BG_DEFAULT;
}

static void mark_all_rows_dirty(void) {
    for (int r = 0; r < TERM_ROWS; ++r) {
        g_row_dirty[r] = true;
    }
}

static void term_resize_grid(int new_cols, int new_rows) {
    if (new_cols < 20) new_cols = 20;
    if (new_cols > TERM_MAX_COLS) new_cols = TERM_MAX_COLS;
    if (new_rows < 6) new_rows = 6;
    if (new_rows > TERM_MAX_ROWS) new_rows = TERM_MAX_ROWS;

    int old_cols = g_term_cols;
    int old_rows = g_term_rows;
    if (new_cols == old_cols && new_rows == old_rows) return;

    /* If shrinking height and cursor would fall below viewport, scroll content up */
    if (g_cur_row >= new_rows) {
        int shift = g_cur_row - (new_rows - 1);
        for (int r = 0; r < old_rows - shift; ++r) {
            memcpy(g_grid[r], g_grid[r + shift], sizeof(g_grid[r]));
        }
        for (int r = old_rows - shift; r < old_rows; ++r) {
            for (int c = 0; c < TERM_MAX_COLS; ++c) clear_cell(&g_grid[r][c]);
        }
        g_cur_row = new_rows - 1;
    }

    /* Clear newly exposed columns and rows */
    if (new_cols > old_cols) {
        for (int r = 0; r < old_rows; ++r) {
            for (int c = old_cols; c < new_cols; ++c) clear_cell(&g_grid[r][c]);
        }
    }
    if (new_rows > old_rows) {
        for (int r = old_rows; r < new_rows; ++r) {
            for (int c = 0; c < new_cols; ++c) clear_cell(&g_grid[r][c]);
        }
    }

    g_term_cols = new_cols;
    g_term_rows = new_rows;
    if (g_cur_col >= g_term_cols) g_cur_col = g_term_cols - 1;
    if (g_cur_row >= g_term_rows) g_cur_row = g_term_rows - 1;

    char env_buf[16];
    snprintf(env_buf, sizeof(env_buf), "%d", g_term_cols);
    setenv("COLUMNS", env_buf, 1);
    snprintf(env_buf, sizeof(env_buf), "%d", g_term_rows);
    setenv("LINES", env_buf, 1);
    mark_all_rows_dirty();
}

static void term_reset_grid(bool show_banner) {
    (void)show_banner;
    for (int r = 0; r < TERM_ROWS; ++r) {
        for (int c = 0; c < TERM_COLS; ++c) {
            clear_cell(&g_grid[r][c]);
        }
        g_row_dirty[r] = true;
    }
    g_cur_row     = 0;
    g_cur_col     = 0;
    g_cur_fg      = TERM_FG_DEFAULT;
    g_cur_bg      = TERM_BG_DEFAULT;
    g_cur_bold    = 0;
}

static void term_scroll_up(void) {
    for (int r = 0; r < TERM_ROWS - 1; ++r) {
        memcpy(g_grid[r], g_grid[r + 1], sizeof(g_grid[r]));
        g_row_dirty[r] = true;
    }
    for (int c = 0; c < TERM_COLS; ++c) {
        clear_cell(&g_grid[TERM_ROWS - 1][c]);
    }
    g_row_dirty[TERM_ROWS - 1] = true;
}

static void term_newline(void) {
    g_row_dirty[g_cur_row] = true;
    g_cur_row++;
    if (g_cur_row >= TERM_ROWS) {
        term_scroll_up();
        g_cur_row = TERM_ROWS - 1;
    }
    g_row_dirty[g_cur_row] = true;
}

static void term_put_char(char ch) {
    if (g_cur_col >= TERM_COLS) {
        g_cur_col = 0;
        term_newline();
    }
    term_cell_t* cell = &g_grid[g_cur_row][g_cur_col];
    cell->ch   = ch;
    cell->bold = g_cur_bold;
    cell->fg   = g_cur_bold ? TERM_FG_BRIGHT : g_cur_fg;
    cell->bg   = g_cur_bg;
    g_row_dirty[g_cur_row] = true;
    g_cur_col++;

    /*
     * Normalize Toybox's `[~/]` prompt expansion (when PWD == HOME) to `[~]`
     * so `admin@irisOS-dev [~/] $ ` displays cleanly as `admin@irisOS-dev [~] $ `.
     */
    if (ch == ']' && g_cur_col >= 4) {
        term_cell_t* row = g_grid[g_cur_row];
        if (row[g_cur_col - 4].ch == '[' &&
            row[g_cur_col - 3].ch == '~' &&
            row[g_cur_col - 2].ch == '/' &&
            row[g_cur_col - 1].ch == ']') {
            row[g_cur_col - 2] = row[g_cur_col - 1];
            clear_cell(&row[g_cur_col - 1]);
            g_cur_col--;
        }
    }
}

static void handle_sgr(void) {
    if (g_csi_num == 0) {
        g_csi_params[0] = 0;
        g_csi_num = 1;
    }
    for (int i = 0; i < g_csi_num; ++i) {
        int p = g_csi_params[i];
        if (p == 0) {
            g_cur_fg   = TERM_FG_DEFAULT;
            g_cur_bg   = TERM_BG_DEFAULT;
            g_cur_bold = 0;
        } else if (p == 1) {
            g_cur_bold = 1;
        } else if (p == 22) {
            g_cur_bold = 0;
        } else if (p >= 30 && p <= 37) {
            g_cur_fg = k_ansi_colors[(p - 30) + (g_cur_bold ? 8 : 0)];
        } else if (p == 39) {
            g_cur_fg = TERM_FG_DEFAULT;
        } else if (p >= 40 && p <= 47) {
            g_cur_bg = k_ansi_colors[p - 40];
        } else if (p == 49) {
            g_cur_bg = TERM_BG_DEFAULT;
        } else if (p >= 90 && p <= 97) {
            g_cur_fg = k_ansi_colors[(p - 90) + 8];
        }
    }
}

static void handle_csi_dispatch(char final_ch) {
    int p0 = (g_csi_num >= 1 && g_csi_params[0] > 0) ? g_csi_params[0] : 1;
    int p1 = (g_csi_num >= 2 && g_csi_params[1] > 0) ? g_csi_params[1] : 1;

    g_row_dirty[g_cur_row] = true;

    switch (final_ch) {
        case 'A': /* Cursor Up */
            g_cur_row -= p0;
            if (g_cur_row < 0) g_cur_row = 0;
            break;
        case 'B': /* Cursor Down */
            g_cur_row += p0;
            if (g_cur_row >= TERM_ROWS) g_cur_row = TERM_ROWS - 1;
            break;
        case 'C': /* Cursor Forward */
            g_cur_col += p0;
            if (g_cur_col >= TERM_COLS) g_cur_col = TERM_COLS - 1;
            break;
        case 'D': /* Cursor Back */
            g_cur_col -= p0;
            if (g_cur_col < 0) g_cur_col = 0;
            break;
        case 'G': /* Cursor Horizontal Absolute */
            g_cur_col = p0 - 1;
            if (g_cur_col < 0) g_cur_col = 0;
            if (g_cur_col >= TERM_COLS) g_cur_col = TERM_COLS - 1;
            break;
        case 'H':
        case 'f': /* Cursor Position */
            if (g_csi_num == 0 || (g_csi_params[0] <= 1 && (g_csi_num < 2 || g_csi_params[1] <= 1))) {
                g_cur_row = 0;
                g_cur_col = 0;
            } else {
                g_cur_row = p0 - 1;
                g_cur_col = p1 - 1;
                if (g_cur_row < 0) g_cur_row = 0;
                if (g_cur_row >= TERM_ROWS) g_cur_row = TERM_ROWS - 1;
                if (g_cur_col < 0) g_cur_col = 0;
                if (g_cur_col >= TERM_COLS) g_cur_col = TERM_COLS - 1;
            }
            break;
        case 'J': { /* Erase in Display */
            int mode = (g_csi_num >= 1) ? g_csi_params[0] : 0;
            if (mode == 2 || mode == 3) {
                term_reset_grid(false);
            } else if (mode == 0) {
                for (int c = g_cur_col; c < TERM_COLS; ++c) {
                    clear_cell(&g_grid[g_cur_row][c]);
                }
                for (int r = g_cur_row + 1; r < TERM_ROWS; ++r) {
                    for (int c = 0; c < TERM_COLS; ++c) {
                        clear_cell(&g_grid[r][c]);
                    }
                    g_row_dirty[r] = true;
                }
            }
            break;
        }
        case 'K': { /* Erase in Line */
            int mode = (g_csi_num >= 1) ? g_csi_params[0] : 0;
            if (mode == 0) {
                for (int c = g_cur_col; c < TERM_COLS; ++c) {
                    clear_cell(&g_grid[g_cur_row][c]);
                }
            } else if (mode == 1) {
                for (int c = 0; c <= g_cur_col && c < TERM_COLS; ++c) {
                    clear_cell(&g_grid[g_cur_row][c]);
                }
            } else if (mode == 2) {
                for (int c = 0; c < TERM_COLS; ++c) {
                    clear_cell(&g_grid[g_cur_row][c]);
                }
            }
            break;
        }
        case 'm': /* Select Graphic Rendition */
            handle_sgr();
            break;
        default:
            break;
    }

    g_row_dirty[g_cur_row] = true;
}

static void term_feed_byte(uint8_t b, iris_window_t* win) {
    (void)win;
    switch (g_vt_state) {
        case VT_STATE_GROUND:
            if (b == 0x1Bu) { /* ESC */
                g_vt_state = VT_STATE_ESC;
            } else if (b == '\r') {
                g_row_dirty[g_cur_row] = true;
                g_cur_col = 0;
            } else if (b == '\n') {
                g_row_dirty[g_cur_row] = true;
                g_cur_col = 0;
                term_newline();
            } else if (b == '\b' || b == 0x7Fu) {
                if (g_cur_col > 0) {
                    g_cur_col--;
                    clear_cell(&g_grid[g_cur_row][g_cur_col]);
                    g_row_dirty[g_cur_row] = true;
                }
            } else if (b == '\t') {
                int next_tab = (g_cur_col + 4) & ~3;
                while (g_cur_col < next_tab && g_cur_col < TERM_COLS) {
                    term_put_char(' ');
                }
            } else if (b >= 32u && b <= 126u) {
                term_put_char((char)b);
            }
            break;

        case VT_STATE_ESC:
            if (b == '[') {
                g_vt_state = VT_STATE_CSI;
                memset(g_csi_params, 0, sizeof(g_csi_params));
                g_csi_num  = 0;
                g_csi_priv = false;
            } else if (b == ']') {
                g_vt_state = VT_STATE_OSC;
            } else if (b == 'c') {
                term_reset_grid(false);
                g_vt_state = VT_STATE_GROUND;
            } else {
                g_vt_state = VT_STATE_GROUND;
            }
            break;

        case VT_STATE_CSI:
            if (b == '?') {
                g_csi_priv = true;
            } else if (b >= '0' && b <= '9') {
                if (g_csi_num == 0) g_csi_num = 1;
                g_csi_params[g_csi_num - 1] = g_csi_params[g_csi_num - 1] * 10 + (b - '0');
            } else if (b == ';') {
                if (g_csi_num == 0) g_csi_num = 1;
                if (g_csi_num < 8) {
                    g_csi_num++;
                }
            } else if (b >= 0x40u && b <= 0x7Eu) {
                if (!g_csi_priv) {
                    handle_csi_dispatch((char)b);
                }
                g_vt_state = VT_STATE_GROUND;
            } else {
                g_vt_state = VT_STATE_GROUND;
            }
            break;

        case VT_STATE_OSC:
            if (b == 0x07u || b == '\n') {
                g_vt_state = VT_STATE_GROUND;
            }
            break;
    }
}

/* ==============================================================================
 * Surface Pixel Rendering
 * ============================================================================== */

static void fill_rect_raw(uint32_t* pixels, uint32_t buf_w, uint32_t buf_h,
                          int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t color) {
    if (x < 0) {
        if ((uint32_t)(-x) >= w) return;
        w -= (uint32_t)(-x);
        x = 0;
    }
    if (y < 0) {
        if ((uint32_t)(-y) >= h) return;
        h -= (uint32_t)(-y);
        y = 0;
    }
    if ((uint32_t)x + w > buf_w) {
        if ((uint32_t)x >= buf_w) return;
        w = buf_w - (uint32_t)x;
    }
    if ((uint32_t)y + h > buf_h) {
        if ((uint32_t)y >= buf_h) return;
        h = buf_h - (uint32_t)y;
    }
    for (uint32_t ry = 0; ry < h; ++ry) {
        uint32_t* row = pixels + ((size_t)(y + (int32_t)ry) * buf_w) + (size_t)x;
        for (uint32_t rx = 0; rx < w; ++rx) {
            row[rx] = color;
        }
    }
}

static void draw_glyph_cell(uint32_t* pixels, uint32_t buf_w, uint32_t buf_h,
                            int32_t cell_x, int32_t cell_y, char ch, bool bold, uint32_t argb_color) {
    uint8_t uch = (uint8_t)ch;
    if (uch <= 32u || uch > 126u) {
        return;
    }

    const term_glyph_t* g = get_term_glyph(uch, bold);
    if (!g) {
        /* 8x8 bitmap fallback */
        const uint8_t* bits = k_font8x8[uch - 32u];
        int32_t gy = cell_y + 4;
        for (int r = 0; r < 8; ++r) {
            int32_t py = gy + r;
            if (py < 0 || (uint32_t)py >= buf_h) continue;
            uint8_t row_bits = bits[r];
            for (int c = 0; c < 8; ++c) {
                if (row_bits & (0x80u >> c)) {
                    int32_t px = cell_x + c;
                    if (px >= 0 && (uint32_t)px < buf_w) {
                        pixels[(size_t)py * buf_w + (size_t)px] = argb_color;
                    }
                }
            }
        }
        return;
    }

    if (!g->alpha || g->width == 0 || g->rows == 0) {
        return;
    }

    uint32_t fg_r = (argb_color >> 16) & 0xFFu;
    uint32_t fg_g = (argb_color >>  8) & 0xFFu;
    uint32_t fg_b = (argb_color >>  0) & 0xFFu;
    uint32_t solid_fg = 0xFF000000u | (fg_r << 16) | (fg_g << 8) | fg_b;

    int32_t baseline_y = cell_y + (int32_t)TERM_FONT_PX;
    int32_t offset_x   = 0;
    if (g->advance_x > 0 && g->advance_x < TERM_CELL_W) {
        offset_x = (TERM_CELL_W - (int32_t)g->advance_x) / 2;
    }

    for (uint16_t row = 0; row < g->rows; ++row) {
        int32_t dst_y = baseline_y - g->bitmap_top + (int32_t)row;
        if (dst_y < 0 || (uint32_t)dst_y >= buf_h) {
            continue;
        }
        const uint8_t* src_row = g->alpha + ((size_t)row * g->width);
        uint32_t*      dst_row = pixels + ((size_t)dst_y * buf_w);

        for (uint16_t col = 0; col < g->width; ++col) {
            int32_t dst_x = cell_x + offset_x + g->bitmap_left + (int32_t)col;
            if (dst_x < 0 || (uint32_t)dst_x >= buf_w) {
                continue;
            }
            uint32_t cov = src_row[col];
            if (cov == 0) {
                continue;
            }
            if (cov >= 255u) {
                dst_row[dst_x] = solid_fg;
            } else {
                uint32_t bg   = dst_row[dst_x];
                uint32_t bg_a = (bg >> 24) & 0xFFu;
                uint32_t bg_r = (bg >> 16) & 0xFFu;
                uint32_t bg_g = (bg >>  8) & 0xFFu;
                uint32_t bg_b = (bg >>  0) & 0xFFu;
                uint32_t inv  = 255u - cov;
                uint32_t ta   = 255u * cov + bg_a * inv + 128u;
                uint32_t tr   = fg_r * cov + bg_r * inv + 128u;
                uint32_t tg   = fg_g * cov + bg_g * inv + 128u;
                uint32_t tb   = fg_b * cov + bg_b * inv + 128u;
                uint32_t out_a = (ta + (ta >> 8)) >> 8;
                uint32_t out_r = (tr + (tr >> 8)) >> 8;
                uint32_t out_g = (tg + (tg >> 8)) >> 8;
                uint32_t out_b = (tb + (tb >> 8)) >> 8;
                dst_row[dst_x] = (out_a << 24) | (out_r << 16) | (out_g << 8) | out_b;
            }
        }
    }
}

/*
 * Check if row `r` looks like a shell prompt (`user@host [dir] $ ...`) and render
 * the prefix seamlessly with proportional kerning, then place typed characters on
 * the grid after the prompt.
 */
static int find_prompt_prefix_end(int r) {
    const term_cell_t* row = g_grid[r];
    int dollar_col = -1;
    for (int c = 0; c < TERM_COLS - 1; ++c) {
        if (row[c].ch == '$' && row[c + 1].ch == ' ') {
            /* Verify '[' and ']' precede '$' */
            bool has_brackets = false;
            for (int k = 0; k < c; ++k) {
                if (row[k].ch == '[') {
                    has_brackets = true;
                    break;
                }
            }
            if (has_brackets) {
                dollar_col = c + 2;
            }
            break;
        }
    }
    return dollar_col;
}

static int32_t draw_proportional_run(uint32_t* pixels, uint32_t buf_w, uint32_t buf_h,
                                     int32_t x, int32_t cell_y, const char* str, uint32_t argb_color) {
    uint32_t fg_r = (argb_color >> 16) & 0xFFu;
    uint32_t fg_g = (argb_color >>  8) & 0xFFu;
    uint32_t fg_b = (argb_color >>  0) & 0xFFu;
    uint32_t solid_fg = 0xFF000000u | (fg_r << 16) | (fg_g << 8) | fg_b;

    int32_t pen_x      = x;
    int32_t baseline_y = cell_y + (int32_t)TERM_FONT_PX;

    for (size_t i = 0; str[i] != '\0'; ++i) {
        uint8_t uch = (uint8_t)str[i];
        const term_glyph_t* g = get_term_glyph(uch, false);
        if (!g) {
            draw_glyph_cell(pixels, buf_w, buf_h, pen_x, cell_y, (char)uch, false, argb_color);
            pen_x += TERM_CELL_W;
            continue;
        }
        if (g->alpha && g->width > 0 && g->rows > 0) {
            for (uint16_t row = 0; row < g->rows; ++row) {
                int32_t dst_y = baseline_y - g->bitmap_top + (int32_t)row;
                if (dst_y < 0 || (uint32_t)dst_y >= buf_h) continue;
                const uint8_t* src_row = g->alpha + ((size_t)row * g->width);
                uint32_t*      dst_row = pixels + ((size_t)dst_y * buf_w);
                for (uint16_t col = 0; col < g->width; ++col) {
                    int32_t dst_x = pen_x + g->bitmap_left + (int32_t)col;
                    if (dst_x < 0 || (uint32_t)dst_x >= buf_w) continue;
                    uint32_t cov = src_row[col];
                    if (cov == 0) continue;
                    if (cov >= 255u) {
                        dst_row[dst_x] = solid_fg;
                    } else {
                        uint32_t bg   = dst_row[dst_x];
                        uint32_t bg_a = (bg >> 24) & 0xFFu;
                        uint32_t bg_r = (bg >> 16) & 0xFFu;
                        uint32_t bg_g = (bg >>  8) & 0xFFu;
                        uint32_t bg_b = (bg >>  0) & 0xFFu;
                        uint32_t inv  = 255u - cov;
                        uint32_t ta   = 255u * cov + bg_a * inv + 128u;
                        uint32_t tr   = fg_r * cov + bg_r * inv + 128u;
                        uint32_t tg   = fg_g * cov + bg_g * inv + 128u;
                        uint32_t tb   = fg_b * cov + bg_b * inv + 128u;
                        dst_row[dst_x] = (((ta + (ta >> 8)) >> 8) << 24) |
                                         (((tr + (tr >> 8)) >> 8) << 16) |
                                         (((tg + (tg >> 8)) >> 8) <<  8) |
                                         (((tb + (tb >> 8)) >> 8));
                    }
                }
            }
        }
        pen_x += g->advance_x;
    }
    return pen_x;
}

static bool render_terminal_surface(iris_window_t* win, bool force_full) {
    if (!win || !win->pixels || !win->backbuf) {
        return false;
    }

    uint32_t* canvas = win->backbuf;
    int32_t min_dirty_y = (int32_t)win->height;
    int32_t max_dirty_y = 0;
    bool    any_dirty   = force_full;

    if (force_full) {
        fill_rect_raw(canvas, win->width, win->height,
                      0, 0, win->width, win->height, TERM_BG_DEFAULT);
        min_dirty_y = 0;
        max_dirty_y = (int32_t)win->height;
        mark_all_rows_dirty();
    }

    for (int r = 0; r < TERM_ROWS; ++r) {
        if (!g_row_dirty[r]) {
            continue;
        }
        g_row_dirty[r] = false;
        any_dirty = true;

        int32_t row_y = TERM_PAD_Y + r * TERM_CELL_H;
        fill_rect_raw(canvas, win->width, win->height,
                      0, row_y, win->width, TERM_CELL_H, TERM_BG_DEFAULT);

        int prompt_end = find_prompt_prefix_end(r);
        int start_col  = 0;
        int32_t base_x = TERM_PAD_X;

        if (prompt_end > 0) {
            char prefix_buf[TERM_MAX_COLS + 1];
            for (int c = 0; c < prompt_end; ++c) {
                prefix_buf[c] = g_grid[r][c].ch;
            }
            prefix_buf[prompt_end] = '\0';
            base_x = draw_proportional_run(canvas, win->width, win->height,
                                           TERM_PAD_X, row_y, prefix_buf, TERM_FG_DEFAULT);
            start_col = prompt_end;
        }

        for (int c = start_col; c < TERM_COLS; ++c) {
            const term_cell_t* cell = &g_grid[r][c];
            int32_t cell_x = (prompt_end > 0)
                           ? (base_x + (c - start_col) * TERM_CELL_W)
                           : (TERM_PAD_X + c * TERM_CELL_W);
            if (cell->bg != TERM_BG_DEFAULT) {
                fill_rect_raw(canvas, win->width, win->height,
                              cell_x, row_y, TERM_CELL_W, TERM_CELL_H, cell->bg);
            }
            if (cell->ch > ' ') {
                draw_glyph_cell(canvas, win->width, win->height,
                                cell_x, row_y, cell->ch, cell->bold != 0, cell->fg);
            }
        }

        if (r == g_cur_row && g_cur_col >= 0 && g_cur_col < TERM_COLS) {
            int32_t cur_x = (prompt_end > 0 && g_cur_col >= start_col)
                          ? (base_x + (g_cur_col - start_col) * TERM_CELL_W)
                          : (TERM_PAD_X + g_cur_col * TERM_CELL_W);
            fill_rect_raw(canvas, win->width, win->height,
                          cur_x, row_y + TERM_FONT_PX, 7u, 2u, TERM_CURSOR_COLOR);
        }

        if (row_y < min_dirty_y) min_dirty_y = row_y;
        if (row_y + TERM_CELL_H > max_dirty_y) max_dirty_y = row_y + TERM_CELL_H;
    }

    if (any_dirty && max_dirty_y > min_dirty_y) {
        if (min_dirty_y < 0) min_dirty_y = 0;
        if ((uint32_t)max_dirty_y > win->height) max_dirty_y = (int32_t)win->height;
        size_t off_px = (size_t)min_dirty_y * (size_t)win->width;
        size_t copy_bytes = (size_t)(max_dirty_y - min_dirty_y) * (size_t)win->stride;
        memcpy(win->pixels + off_px, canvas + off_px, copy_bytes);
        wl_surface_attach(win->dpy, win->surface_id, win->buf_id, 0, 0);
        wl_surface_damage(win->dpy, win->surface_id, 0, min_dirty_y,
                          (int32_t)win->width, max_dirty_y - min_dirty_y);
        wl_surface_commit(win->dpy, win->surface_id);
    }

    return any_dirty;
}

/* ==============================================================================
 * Shell Spawning Helper
 * ============================================================================== */

static bool is_valid_username(const char* name) {
    if (!name || name[0] == '\0' || name[0] == '-') {
        return false;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return false;
    }
    if (strchr(name, '/') != NULL || strchr(name, '\\') != NULL || strstr(name, "..") != NULL) {
        return false;
    }
    size_t len = 0;
    for (const unsigned char* p = (const unsigned char*)name; *p; ++p) {
        if (*p < 0x20u || *p == 0x7Fu) {
            return false;
        }
        if (*p == '$' || *p == '`') {
            return false;
        }
        ++len;
        if (len >= sizeof(g_session_user)) {
            return false;
        }
    }
    return true;
}

static pid_t spawn_interactive_shell(zx_handle_t pty_ch) {
    /* Drain any leftover bytes in the PTY output buffer before launching sh */
    if (pty_ch != ZX_HANDLE_INVALID) {
        char drain[256];
        for (int i = 0; i < 16; ++i) {
            size_t got = 0;
            if (iris_pty_read_output(pty_ch, drain, sizeof(drain), &got) != ZX_OK || got == 0) {
                break;
            }
        }
    }

    /* Ensure user's home directory exists and start in it */
    struct stat dir_st;
    if (stat("/Users", &dir_st) != 0) {
        (void)mkdir("/Users", 0755);
    }
    if (stat(g_session_home, &dir_st) != 0) {
        (void)mkdir(g_session_home, 0755);
    }
    const char* active_pwd = g_session_home;
    if (chdir(g_session_home) != 0) {
        (void)chdir("/");
        active_pwd = "/";
    }

    char hostname[64];
    memset(hostname, 0, sizeof(hostname));
    if (gethostname(hostname, sizeof(hostname) - 1) != 0 || hostname[0] == '\0') {
        strcpy(hostname, "irisOS-dev");
    }

    static char env_home[160];
    static char env_path[] = "PATH=/System/Bin:/bin";
    static char env_term[] = "TERM=vt100";
    static char env_user[80];
    static char env_ps1[140];
    static char env_pwd[160];

    snprintf(env_home, sizeof(env_home), "HOME=%s", g_session_home);
    snprintf(env_user, sizeof(env_user), "USER=%s", g_session_user);
    snprintf(env_ps1, sizeof(env_ps1), "PS1=%s@\\h [\\w] $ ", g_session_user);
    snprintf(env_pwd, sizeof(env_pwd), "PWD=%s", active_pwd);

    char* sh_argv[] = { (char*)"sh", (char*)"-is", NULL };
    char* sh_envp[] = {
        env_home,
        env_path,
        env_term,
        env_user,
        env_ps1,
        env_pwd,
        NULL
    };

    const char* sh_path = "/System/Bin/sh";
    struct stat st;
    if (stat(sh_path, &st) != 0) {
        sh_path = "/bin/sh";
    }

    pid_t pid = -1;
    int rc = posix_spawn(&pid, sh_path, NULL, NULL, sh_argv, sh_envp);
    if (rc != 0) {
        return -1;
    }
    return pid;
}

/* ==============================================================================
 * Main Entrypoint
 * ============================================================================== */

int main(int argc, char** argv) {
    const char* user_arg = NULL;
    bool guest_arg = false;
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            if (!argv[i]) continue;
            if (strcmp(argv[i], "--") == 0) {
                break;
            } else if (strcmp(argv[i], "--guest") == 0) {
                guest_arg = true;
                user_arg = NULL;
            } else if (strcmp(argv[i], "--user") == 0) {
                if (i + 1 < argc && argv[i + 1] && argv[i + 1][0] != '\0' && argv[i + 1][0] != '-') {
                    user_arg = argv[++i];
                    guest_arg = false;
                }
            } else if (strncmp(argv[i], "--user=", 7) == 0) {
                const char* val = argv[i] + 7;
                if (val[0] != '\0') {
                    user_arg = val;
                    guest_arg = false;
                }
            }
        }
    }

    if (guest_arg) {
        snprintf(g_session_user, sizeof(g_session_user), "guest");
        snprintf(g_session_home, sizeof(g_session_home), "/Users/guest");
    } else {
        if (!is_valid_username(user_arg)) {
            user_arg = getenv("USER");
        }
        if (!is_valid_username(user_arg)) {
            user_arg = "admin";
        }
        snprintf(g_session_user, sizeof(g_session_user), "%s", user_arg);
        snprintf(g_session_home, sizeof(g_session_home), "/Users/%s", g_session_user);
    }
    setenv("USER", g_session_user, 1);
    setenv("HOME", g_session_home, 1);
    {
        char ps1_init[140];
        snprintf(ps1_init, sizeof(ps1_init), "%s@\\h [\\w] $ ", g_session_user);
        setenv("PS1", ps1_init, 1);
    }

    /*
     * Retrieve the base PTY channel, then allocate a brand-new isolated TTY
     * session (`TTY1`, `TTY2`, ...) via IRIS_PTY_OP_NEW_SESSION so multiple
     * terminal windows never share input or output streams.
     */
    extern zx_handle_t iris_get_pty_channel(void);
    extern void iris_set_pty_channel(zx_handle_t handle);
    zx_handle_t base_pty_ch = zx_take_startup_handle(PA_HND(PA_USER0, 2));
    if (base_pty_ch == ZX_HANDLE_INVALID) {
        base_pty_ch = zx_take_startup_handle(PA_HND(PA_USER0, 0));
    }
    if (base_pty_ch == ZX_HANDLE_INVALID) {
        base_pty_ch = iris_get_pty_channel();
    }

    zx_handle_t pty_ch = base_pty_ch;
    uint32_t tty_id = 1;
    if (base_pty_ch != ZX_HANDLE_INVALID) {
        zx_handle_t sess_ch = ZX_HANDLE_INVALID;
        uint32_t assigned_tty = 0;
        if (iris_pty_new_session(base_pty_ch, &sess_ch, &assigned_tty) == ZX_OK &&
            sess_ch != ZX_HANDLE_INVALID) {
            pty_ch = sess_ch;
            tty_id = assigned_tty ? assigned_tty : 1u;
            iris_set_pty_channel(pty_ch);
            iris_fd_bind(0, pty_ch, IRIS_FD_PTY, O_RDONLY);
            iris_fd_bind(1, pty_ch, IRIS_FD_PTY, O_WRONLY);
            iris_fd_bind(2, pty_ch, IRIS_FD_PTY, O_WRONLY);
            zx_handle_close(base_pty_ch);
        }
    }

    init_terminal_font();
    term_reset_grid(true);

    char win_title[64];
    snprintf(win_title, sizeof(win_title), "TTY%u - toybox (~)", tty_id);
    g_term_pty_ch = pty_ch;
    iris_window_t* win = term_wl_window_create(win_title, TERM_WIN_W, TERM_WIN_H);
    if (!win) {
        return 1;
    }

    /* Render initial window frame with banner immediately */
    render_terminal_surface(win, true);

    /* Launch interactive Toybox shell `/bin/sh -is` */
    pid_t sh_pid = spawn_interactive_shell(pty_ch);

    struct pollfd pfd;
    pfd.fd     = wl_display_get_fd(win->dpy);
    pfd.events = POLLIN;

    g_term_running = true;
    while (g_term_running) {
        bool did_work = false;
        g_term_got_key = false;

        /* 1. Drain Wayland keyboard/configure/close events (non-blocking) */
        if (wl_display_dispatch_nonblock(win->dpy) < 0) {
            g_term_running = false;
            break;
        }
        if (g_term_got_key || g_term_force_full) did_work = true;

        /* 2. Drain any PTY output produced by Toybox `sh` or child commands */
        if (pty_ch != ZX_HANDLE_INVALID) {
            char out_buf[512];
            for (int iter = 0; iter < 8; ++iter) {
                size_t got = 0;
                zx_status_t rst = iris_pty_read_output(pty_ch, out_buf, sizeof(out_buf), &got);
                if (rst != ZX_OK || got == 0) {
                    break;
                }
                did_work = true;
                for (size_t i = 0; i < got; ++i) {
                    term_feed_byte((uint8_t)out_buf[i], win);
                }
            }
        }

        /* 3. Re-render any dirty rows (or full frame after resize) and commit to Wayland */
        bool do_full = g_term_force_full;
        g_term_force_full = false;
        if (render_terminal_surface(win, do_full)) {
            did_work = true;
        }

        /* 4. Check if the shell process exited (e.g. `exit` or `Ctrl+D`) */
        if (sh_pid > 0) {
            int wstatus = 0;
            pid_t w = waitpid(sh_pid, &wstatus, WNOHANG);
            if (w == sh_pid) {
                sh_pid = spawn_interactive_shell(pty_ch);
            }
        }

        if (!did_work) {
            pfd.revents = 0;
            int rc = poll(&pfd, 1, 8);
            if (rc < 0 || (rc > 0 && (pfd.revents & POLLHUP))) {
                g_term_running = false;
            }
        }
    }

    if (sh_pid > 0) {
        kill(sh_pid, SIGKILL);
        (void)waitpid(sh_pid, NULL, WNOHANG);
    }
    term_wl_window_destroy(win);
    return 0;
}
