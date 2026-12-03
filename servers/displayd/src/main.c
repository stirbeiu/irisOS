/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: servers/displayd/src/main.c
 * Purpose: Zero-Copy Wayland Window Compositor Daemon (bin/iris_compositor / displayd).
 *
 * Licensing: MIT License. Permissive Zone 1 / Ring 3 system server.
 */

#include "compositor.h"
#include "login.h"
#include <zircon/syscalls/port.h>

extern zx_handle_t iris_get_bootfs_vmo(void);
extern void        iris_set_fshost_channel(zx_handle_t handle);
extern void        iris_set_pty_channel(zx_handle_t handle);

#define COMP_PORT_KEY_WAYLAND 0xFFFF0000ULL

typedef struct iris_bootfs_hdr {
    uint32_t magic;
    uint32_t dirsize;
    uint32_t reserved0;
    uint32_t reserved1;
} iris_bootfs_hdr_t;

typedef struct iris_bootfs_dirent {
    uint32_t name_len;
    uint32_t data_len;
    uint32_t data_off;
    char     name[];
} iris_bootfs_dirent_t;

static void load_boot_splash_assets_from_vmo(void) {
    zx_handle_t bvmo = iris_get_bootfs_vmo();
    if (bvmo == ZX_HANDLE_INVALID) return;
    uint64_t bsize = 0;
    if (zx_vmo_get_size(bvmo, &bsize) != ZX_OK || bsize < sizeof(iris_bootfs_hdr_t)) return;
    zx_vaddr_t baddr = 0;
    if (zx_vmar_map(zx_vmar_root_self(), ZX_VM_PERM_READ, 0, bvmo, 0, bsize, &baddr) != ZX_OK) return;

    const uint8_t* base = (const uint8_t*)(uintptr_t)baddr;
    const iris_bootfs_hdr_t* hdr = (const iris_bootfs_hdr_t*)base;
    if (hdr->magic == 0xa56d3ff9u && sizeof(iris_bootfs_hdr_t) + hdr->dirsize <= bsize) {
        uint32_t off = sizeof(iris_bootfs_hdr_t);
        uint32_t end = sizeof(iris_bootfs_hdr_t) + hdr->dirsize;
        while (off + sizeof(iris_bootfs_dirent_t) <= end) {
            const iris_bootfs_dirent_t* de = (const iris_bootfs_dirent_t*)(base + off);
            uint32_t rec_sz = (uint32_t)((sizeof(iris_bootfs_dirent_t) + de->name_len + 3u) & ~3u);
            if (rec_sz == 0 || off + rec_sz > end) break;
            if (de->data_off + de->data_len <= bsize) {
                if (strcmp(de->name, "resources/OpenSans-Variable.ttf") == 0) {
                    uint8_t* copy = (uint8_t*)malloc(de->data_len);
                    if (copy) {
                        memcpy(copy, base + de->data_off, de->data_len);
                        init_ui_font_from_memory(copy, de->data_len);
                    }
                    uint8_t* copy2 = (uint8_t*)malloc(de->data_len);
                    if (copy2) {
                        memcpy(copy2, base + de->data_off, de->data_len);
                        init_display_font_from_memory(copy2, de->data_len);
                    }
                } else if (strcmp(de->name, "resources/MaterialIcons-Regular.ttf") == 0) {
                    uint8_t* ttf_copy = (uint8_t*)malloc(de->data_len);
                    if (ttf_copy) {
                        memcpy(ttf_copy, base + de->data_off, de->data_len);
                        init_material_icons_from_memory(ttf_copy, de->data_len);
                    }
                }
            }
            off += rec_sz;
        }
    }
    zx_vmar_unmap(zx_vmar_root_self(), baddr, bsize);
}

/* ==============================================================================
 * Global Compositor State Definitions
 * ============================================================================== */

zx_handle_t        g_server_channel      = ZX_HANDLE_INVALID;
static zx_handle_t* g_comp_clients       = NULL;
static bool*       g_comp_client_armed   = NULL;
static int         g_comp_clients_cap    = 0;
static int         g_active_comp_clients = 0;
static zx_handle_t g_comp_port           = ZX_HANDLE_INVALID;
zx_handle_t        g_gpu_channel         = ZX_HANDLE_INVALID;
zx_handle_t        g_net_channel         = ZX_HANDLE_INVALID;
zx_handle_t        g_root_resource       = ZX_HANDLE_INVALID;
uint32_t           g_gpu_txid            = 1u;

static void comp_arm_client_port(int slot) {
    if (g_comp_port != ZX_HANDLE_INVALID && slot >= 0 && slot < g_comp_clients_cap &&
        g_comp_clients[slot] != ZX_HANDLE_INVALID && !g_comp_client_armed[slot]) {
        if (zx_object_wait_async(g_comp_clients[slot], g_comp_port, (uint64_t)slot,
                                 ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                                 ZX_WAIT_ASYNC_ONCE) == ZX_OK) {
            g_comp_client_armed[slot] = true;
        }
    }
}

static int comp_alloc_client_slot(int min_slot) {
    for (int i = min_slot; i < g_comp_clients_cap; ++i) {
        if (g_comp_clients[i] == ZX_HANDLE_INVALID) {
            g_comp_client_armed[i] = false;
            return i;
        }
    }
    int new_cap = (g_comp_clients_cap == 0) ? 16 : g_comp_clients_cap * 2;
    if (new_cap <= min_slot) new_cap = min_slot + 16;
    zx_handle_t* grown = (zx_handle_t*)realloc(g_comp_clients, (size_t)new_cap * sizeof(zx_handle_t));
    if (!grown) return -1;
    g_comp_clients = grown;
    bool* grown_armed = (bool*)realloc(g_comp_client_armed, (size_t)new_cap * sizeof(bool));
    if (!grown_armed) return -1;
    g_comp_client_armed = grown_armed;
    for (int i = g_comp_clients_cap; i < new_cap; ++i) {
        g_comp_clients[i] = ZX_HANDLE_INVALID;
        g_comp_client_armed[i] = false;
    }
    int slot = (g_comp_clients_cap > min_slot) ? g_comp_clients_cap : min_slot;
    g_comp_clients_cap = new_cap;
    return slot;
}

uint32_t          g_fb_width          = 1024u;
uint32_t          g_fb_height         = 768u;
uint32_t          g_fb_pitch          = 5120u;
uint64_t          g_fb_size           = 0;
zx_handle_t       g_fb_vmo            = ZX_HANDLE_INVALID;
zx_vaddr_t        g_fb_vaddr          = 0;

uint32_t*         g_backbuf_pixels    = NULL;
pixman_image_t*   g_backbuf_surface   = NULL;
pixman_image_t*   g_scanout_surface   = NULL;
pixman_image_t*   g_wallpaper_surface = NULL;

/* Software Cursor & Drag/Resize State */
uint32_t*         g_cursor_pixels     = NULL;
pixman_image_t*   g_cursor_surface    = NULL;
int32_t           g_cursor_x          = 640;
int32_t           g_cursor_y          = 400;
int32_t           g_last_cursor_x     = 640;
int32_t           g_last_cursor_y     = 400;
bool              g_cursor_visible    = false;
bool              g_cursor_dirty      = false;
bool              g_btn_left_down     = false;
uint32_t          g_drag_window_id    = 0;
bool              g_drag_crash        = false;
int32_t           g_drag_off_x        = 0;
int32_t           g_drag_off_y        = 0;

uint32_t          g_resize_window_id  = 0;
uint32_t          g_resize_edges      = 0;
int32_t           g_resize_start_mx   = 0;
int32_t           g_resize_start_my   = 0;
int32_t           g_resize_orig_x     = 0;
int32_t           g_resize_orig_y     = 0;
uint32_t          g_resize_orig_w     = 0;
uint32_t          g_resize_orig_h     = 0;
int32_t           g_resize_preview_x  = 0;
int32_t           g_resize_preview_y  = 0;
uint32_t          g_resize_preview_w  = 0;
uint32_t          g_resize_preview_h  = 0;

uint32_t          g_cursor_shape      = WL_CURSOR_ARROW;
int32_t           g_cursor_hx         = CURSOR_HOTSPOT_X;
int32_t           g_cursor_hy         = CURSOR_HOTSPOT_Y;

/* Modal Crash / Error / OOM / Unresponsive Dialog */
bool              g_crash_dialog_active  = false;
bool              g_oom_dialog_active    = false;
bool              g_unresp_dialog_active = false;
uint32_t          g_unresp_window_id     = 0;
comp_window_t     g_crash_win;
uint32_t*         g_crash_pixels         = NULL;
pixman_image_t*   g_crash_surface        = NULL;
char              g_crash_details[512]   = {0};

/* VirtIO Input & UART Serial State */
virtio_input_dev_t g_input_devs[MAX_INPUT_DEVS];
size_t            g_num_input_devs    = 0;
volatile bool     g_shutdown          = false;
volatile uint8_t  g_uart_lock         = 0;
char              g_uart_fifo[256];
uint32_t          g_uart_head         = 0;
uint32_t          g_uart_tail         = 0;
uint32_t          g_uart_count        = 0;

/* Window List State (dynamically growing, zero artificial cap) */
comp_window_t*    g_windows           = NULL;
size_t            g_windows_cap       = 0;
size_t            g_num_windows       = 0;
uint32_t          g_next_window_id    = 1u;

/* Wayland Server & Layer-Shell State */
wl_server_t*      g_wl_server         = NULL;
wl_layer_entry_t* g_wl_layers         = NULL;
size_t            g_wl_layers_cap     = 0;
size_t            g_num_wl_layers     = 0;
uint32_t          g_active_session_id = 0;
static uint64_t   s_layer_seq         = 1u;
static uint32_t   s_ping_seq          = 100u;

static int      s_wl_grab_fd   = -1;
static uint32_t s_wl_grab_sid  = 0;
static int      s_wl_hover_fd  = -1;
static uint32_t s_wl_hover_sid = 0;

/* Dirty Damage Tracking */
comp_dirty_rect_t g_dirty_rect   = {0, 0, 0, 0};
bool              g_dirty_active = false;

static void sort_wl_layers(void) {
    /* Stable insertion sort by (layer ASC, seq ASC) so OVERLAY always draws/hits above TOP */
    for (size_t i = 1; i < g_num_wl_layers; ++i) {
        wl_layer_entry_t key = g_wl_layers[i];
        size_t j = i;
        while (j > 0) {
            const wl_layer_entry_t* prev = &g_wl_layers[j - 1];
            if (prev->layer > key.layer || (prev->layer == key.layer && prev->seq > key.seq)) {
                g_wl_layers[j] = g_wl_layers[j - 1];
                --j;
            } else {
                break;
            }
        }
        g_wl_layers[j] = key;
    }
}

static void infer_app_id(comp_window_t* win) {
    if (!win || win->app_id[0] != '\0') return;
    if (strstr(win->title, "TTY") != NULL || strstr(win->title, "Terminal") != NULL) {
        snprintf(win->app_id, sizeof(win->app_id), "terminal");
    } else if (strstr(win->title, "Files") != NULL) {
        snprintf(win->app_id, sizeof(win->app_id), "files");
    } else if (strstr(win->title, "Settings") != NULL) {
        snprintf(win->app_id, sizeof(win->app_id), "settings");
    } else if (strstr(win->title, "Task Manager") != NULL) {
        snprintf(win->app_id, sizeof(win->app_id), "sysmon");
    } else if (win->title[0] != '\0') {
        snprintf(win->app_id, sizeof(win->app_id), "%s", win->title);
    }
}

static void on_wl_surface_commit(void* user, const wl_srv_surface_info_t* surf,
                                 int32_t dmg_x, int32_t dmg_y, int32_t dmg_w, int32_t dmg_h) {
    (void)user;
    if (!surf || !surf->pixels || surf->width == 0 || surf->height == 0) return;

    if (surf->is_layer_surface) {
        wl_layer_entry_t* le = NULL;
        bool is_new = false;
        for (size_t i = 0; i < g_num_wl_layers; ++i) {
            if (g_wl_layers[i].client_fd == surf->client_fd &&
                g_wl_layers[i].surface_id == surf->surface_id) {
                le = &g_wl_layers[i];
                break;
            }
        }
        if (!le) {
            if (g_num_wl_layers >= g_wl_layers_cap) {
                size_t nc = (g_wl_layers_cap == 0) ? 4u : g_wl_layers_cap * 2u;
                wl_layer_entry_t* grown = (wl_layer_entry_t*)realloc(g_wl_layers, nc * sizeof(wl_layer_entry_t));
                if (!grown) return;
                g_wl_layers = grown;
                g_wl_layers_cap = nc;
            }
            le = &g_wl_layers[g_num_wl_layers++];
            memset(le, 0, sizeof(*le));
            le->client_fd  = surf->client_fd;
            le->surface_id = surf->surface_id;
            le->session_id = g_active_session_id;
            le->seq        = s_layer_seq++;
            is_new         = true;
        }

        /* Dirty OLD bounds before updating position/size to prevent ghost trails */
        int32_t old_x = le->x, old_y = le->y;
        uint32_t old_w = le->w, old_h = le->h;
        bool visible = (g_active_session_id == 0u || le->session_id == g_active_session_id);
        if (!is_new && visible && old_w > 0 && old_h > 0) {
            if (old_w != surf->width || old_h != surf->height || le->layer != surf->layer) {
                dirty_rect_union(old_x, old_y, old_w, old_h);
            }
        }

        bool reuse_layer_surf = (le->surface != NULL &&
                                 old_w == surf->width &&
                                 old_h == surf->height &&
                                 pixman_image_get_data(le->surface) == surf->pixels &&
                                 pixman_image_get_stride(le->surface) == (int)surf->stride);
        if (!reuse_layer_surf && le->surface) {
            pixman_image_unref(le->surface);
            le->surface = NULL;
        }
        le->w              = surf->width;
        le->h              = surf->height;
        le->layer          = surf->layer;
        le->anchor         = surf->anchor;
        le->exclusive_zone = surf->exclusive_zone;
        if (surf->exclusive_zone < 0) {
            /* Negative exclusive_zone encodes explicit horizontal offset (-x) for popups/tooltips */
            le->x = -surf->exclusive_zone;
            if (le->x + (int32_t)surf->width > (int32_t)g_fb_width - 4) {
                le->x = (int32_t)g_fb_width - (int32_t)surf->width - 4;
            }
            if (le->x < 4) le->x = 4;
        } else {
            le->x = (surf->anchor & ZWLR_ANCHOR_LEFT) ? 0 : (int32_t)(g_fb_width - surf->width) / 2;
        }
        if (surf->anchor & ZWLR_ANCHOR_BOTTOM) {
            int32_t bottom_offset = (surf->layer == ZWLR_LAYER_OVERLAY && surf->exclusive_zone <= 0)
                                        ? IRIS_TASKBAR_H
                                        : 0;
            le->y = (int32_t)g_fb_height - bottom_offset - (int32_t)surf->height;
        } else if (surf->anchor & ZWLR_ANCHOR_TOP) {
            le->y = 0;
        } else {
            le->y = (int32_t)(g_fb_height - surf->height) / 2;
        }

        if (!is_new && visible && (le->x != old_x || le->y != old_y) && old_w > 0 && old_h > 0) {
            dirty_rect_union(old_x, old_y, old_w, old_h);
        }

        if (!reuse_layer_surf) {
            le->surface = pixman_image_create_bits(PIXMAN_a8r8g8b8, (int)surf->width, (int)surf->height,
                                                   surf->pixels, (int)surf->stride);
        }
        if (visible) {
            dirty_rect_union(le->x + dmg_x, le->y + dmg_y,
                             (dmg_w > 0) ? (uint32_t)dmg_w : le->w,
                             (dmg_h > 0) ? (uint32_t)dmg_h : le->h);
        }
        sort_wl_layers();
        return;
    }

    /* Standard xdg_toplevel Wayland window */
    comp_window_t* win = NULL;
    bool is_new = false;
    for (size_t i = 0; i < g_num_windows; ++i) {
        if (g_windows[i].is_wayland &&
            g_windows[i].wl_client_fd == surf->client_fd &&
            g_windows[i].wl_surface_id == surf->surface_id) {
            win = &g_windows[i];
            break;
        }
    }
    if (!win) {
        if (g_num_windows >= g_windows_cap) {
            size_t nc = (g_windows_cap == 0) ? 16u : g_windows_cap * 2u;
            comp_window_t* grown = (comp_window_t*)realloc(g_windows, nc * sizeof(comp_window_t));
            if (!grown) return;
            g_windows = grown;
            g_windows_cap = nc;
        }
        win = &g_windows[g_num_windows++];
        memset(win, 0, sizeof(*win));
        win->window_id     = g_next_window_id++;
        win->is_wayland    = true;
        win->wl_client_fd  = surf->client_fd;
        win->wl_surface_id = surf->surface_id;
        win->session_id    = g_active_session_id;
        win->win_caps      = (surf->win_caps != 0u) ? surf->win_caps : WL_WIN_CAP_ALL;
        win->cursor_shape  = WL_CURSOR_ARROW;
        win->x             = 80 + (int32_t)((g_num_windows % 6u) * 28u);
        win->y             = 64 + (int32_t)((g_num_windows % 6u) * 24u);
        win->anim_kind     = 1u; /* Metro open slide-in animation */
        win->anim_start_ns = zx_clock_get_monotonic();
        win->anim_from_x   = win->x;
        win->anim_from_y   = win->y + 18;
        is_new             = true;
    }

    bool visible = (g_active_session_id == 0u || win->session_id == g_active_session_id);
    bool resized = (!is_new && (win->client_w != surf->width || win->client_h != surf->height));

    /* Dirty OLD window frame bounds BEFORE updating dimensions to prevent ghost smearing */
    if (resized && visible) {
        dirty_rect_union_window(win);
    }

    if (surf->win_caps != 0u) {
        win->win_caps = surf->win_caps;
    }
    if (surf->app_id[0] != '\0') {
        snprintf(win->app_id, sizeof(win->app_id), "%s", surf->app_id);
    }
    bool reuse_win_surf = (win->client_surface != NULL &&
                           !resized &&
                           win->client_w == surf->width &&
                           win->client_h == surf->height &&
                           pixman_image_get_data(win->client_surface) == surf->pixels &&
                           pixman_image_get_stride(win->client_surface) == (int)surf->stride);
    if (!reuse_win_surf && win->client_surface) {
        pixman_image_unref(win->client_surface);
        win->client_surface = NULL;
    }
    win->client_w = surf->width;
    win->client_h = surf->height;
    if (surf->title[0] != '\0') {
        snprintf(win->title, sizeof(win->title), "%s", surf->title);
    }
    infer_app_id(win);

    if (!reuse_win_surf) {
        win->client_surface = pixman_image_create_bits(PIXMAN_a8r8g8b8, (int)surf->width, (int)surf->height,
                                                       surf->pixels, (int)surf->stride);
    }
    if (visible) {
        if (is_new || resized) {
            dirty_rect_union_window(win);
        } else if (dmg_w > 0 && dmg_h > 0) {
            dirty_rect_union(win->x + IRIS_WIN_BORDER_PX + dmg_x,
                             win->y + IRIS_WIN_BORDER_PX + IRIS_WIN_TITLEBAR_H + dmg_y,
                             (uint32_t)dmg_w, (uint32_t)dmg_h);
        } else {
            dirty_rect_union_window(win);
        }
    }
}

static void on_wl_surface_destroy(void* user, int client_fd, uint32_t surface_id) {
    (void)user;
    if (s_wl_grab_fd == client_fd && s_wl_grab_sid == surface_id) {
        s_wl_grab_fd = -1; s_wl_grab_sid = 0;
    }
    if (s_wl_hover_fd == client_fd && s_wl_hover_sid == surface_id) {
        s_wl_hover_fd = -1; s_wl_hover_sid = 0;
    }
    for (size_t i = 0; i < g_num_wl_layers; ++i) {
        if (g_wl_layers[i].client_fd == client_fd && g_wl_layers[i].surface_id == surface_id) {
            dirty_rect_union(g_wl_layers[i].x, g_wl_layers[i].y, g_wl_layers[i].w, g_wl_layers[i].h);
            if (g_wl_layers[i].surface) pixman_image_unref(g_wl_layers[i].surface);
            for (size_t j = i; j + 1 < g_num_wl_layers; ++j) g_wl_layers[j] = g_wl_layers[j + 1];
            g_num_wl_layers--;
            return;
        }
    }
    for (size_t i = 0; i < g_num_windows; ++i) {
        if (g_windows[i].is_wayland && g_windows[i].wl_client_fd == client_fd &&
            g_windows[i].wl_surface_id == surface_id) {
            uint32_t wid = g_windows[i].window_id;
            dirty_rect_union_window(&g_windows[i]);
            if (g_unresp_dialog_active && g_unresp_window_id == wid) {
                close_crash_dialog();
            }
            input_reset_window_state(wid);
            if (g_windows[i].client_surface) pixman_image_unref(g_windows[i].client_surface);
            for (size_t j = i; j + 1 < g_num_windows; ++j) g_windows[j] = g_windows[j + 1];
            g_num_windows--;
            dirty_rect_union(0, 0, g_fb_width, g_fb_height);
            return;
        }
    }
}

static void on_wl_client_disconnect(void* user, int client_fd) {
    (void)user;
    if (s_wl_grab_fd == client_fd)  { s_wl_grab_fd = -1;  s_wl_grab_sid = 0; }
    if (s_wl_hover_fd == client_fd) { s_wl_hover_fd = -1; s_wl_hover_sid = 0; }

    bool changed = false;
    for (size_t i = 0; i < g_num_wl_layers; ) {
        if (g_wl_layers[i].client_fd == client_fd) {
            if (g_wl_layers[i].surface) pixman_image_unref(g_wl_layers[i].surface);
            for (size_t j = i; j + 1 < g_num_wl_layers; ++j) g_wl_layers[j] = g_wl_layers[j + 1];
            g_num_wl_layers--;
            changed = true;
        } else {
            ++i;
        }
    }
    for (size_t i = 0; i < g_num_windows; ) {
        if (g_windows[i].is_wayland && g_windows[i].wl_client_fd == client_fd) {
            uint32_t wid = g_windows[i].window_id;
            if (g_unresp_dialog_active && g_unresp_window_id == wid) {
                close_crash_dialog();
            }
            input_reset_window_state(wid);
            if (g_windows[i].client_surface) pixman_image_unref(g_windows[i].client_surface);
            for (size_t j = i; j + 1 < g_num_windows; ++j) g_windows[j] = g_windows[j + 1];
            g_num_windows--;
            changed = true;
        } else {
            ++i;
        }
    }
    if (changed) dirty_rect_union(0, 0, g_fb_width, g_fb_height);
}

static void on_wl_cursor_change(void* user, int client_fd, uint32_t surface_id, uint32_t cursor_shape) {
    (void)user;
    if (cursor_shape >= WL_CURSOR_COUNT) cursor_shape = WL_CURSOR_ARROW;
    for (size_t i = 0; i < g_num_windows; ++i) {
        if (g_windows[i].is_wayland &&
            g_windows[i].wl_client_fd == client_fd &&
            g_windows[i].wl_surface_id == surface_id) {
            g_windows[i].cursor_shape = cursor_shape;
            /* Only update live cursor if pointer is currently over this window's client area */
            if (g_resize_window_id == 0 && !g_windows[i].is_minimized) {
                int32_t cx = g_windows[i].x + IRIS_WIN_BORDER_PX;
                int32_t cy = g_windows[i].y + IRIS_WIN_BORDER_PX + IRIS_WIN_TITLEBAR_H;
                if (g_cursor_x >= cx && g_cursor_x < cx + (int32_t)g_windows[i].client_w &&
                    g_cursor_y >= cy && g_cursor_y < cy + (int32_t)g_windows[i].client_h) {
                    compositor_set_cursor_shape(cursor_shape);
                }
            }
            return;
        }
    }
    if (g_resize_window_id == 0 && s_wl_hover_fd == client_fd && s_wl_hover_sid == surface_id) {
        compositor_set_cursor_shape(cursor_shape);
    }
}

static size_t find_top_active_window_idx(void) {
    for (size_t i = g_num_windows; i > 0; --i) {
        const comp_window_t* w = &g_windows[i - 1];
        if (g_active_session_id != 0u && w->session_id != g_active_session_id) continue;
        if (!w->is_minimized && w->anim_kind != 2u && w->anim_kind != 4u) {
            return i - 1;
        }
    }
    return g_num_windows;
}

static void activate_window_by_index(size_t idx, uint32_t action) {
    if (idx >= g_num_windows) return;
    size_t top_idx = find_top_active_window_idx();
    comp_window_t* w = &g_windows[idx];

    if (action == WL_ACTIVATE_TOGGLE_MINIMIZE && !w->is_minimized && idx == top_idx) {
        w->anim_kind     = 4u;
        w->anim_start_ns = zx_clock_get_monotonic();
        dirty_rect_union(0, 0, g_fb_width, g_fb_height);
        return;
    }

    comp_window_t target = g_windows[idx];
    for (size_t k = idx; k + 1 < g_num_windows; ++k) {
        g_windows[k] = g_windows[k + 1];
    }
    if (target.is_minimized || target.anim_kind == 4u) {
        target.is_minimized  = false;
        target.anim_kind     = 1u;
        target.anim_start_ns = zx_clock_get_monotonic();
        target.anim_from_y   = target.y + 18;
    }
    g_windows[g_num_windows - 1] = target;
    dirty_rect_union(0, 0, g_fb_width, g_fb_height);
}

static void on_wl_activate_window(void* user, int client_fd, uint32_t window_id, uint32_t action) {
    (void)user; (void)client_fd;
    size_t idx = 0;
    if (find_window(window_id, &idx)) {
        activate_window_by_index(idx, action);
    }
}

static void on_wl_activate_app(void* user, int client_fd, const char* app_name) {
    (void)user; (void)client_fd;
    if (!app_name || app_name[0] == '\0' || g_num_windows == 0) return;

    const char* key = app_name;
    if (strcmp(app_name, "Terminal") == 0 || strcmp(app_name, "terminal") == 0) key = "TTY";
    int found = -1;
    for (int i = (int)g_num_windows - 1; i >= 0; --i) {
        comp_window_t* w = &g_windows[i];
        if (g_active_session_id != 0u && w->session_id != g_active_session_id) continue;
        if (strcmp(w->app_id, app_name) == 0 ||
            strstr(w->title, key) != NULL || strstr(w->title, app_name) != NULL) {
            found = i;
            break;
        }
    }
    if (found >= 0) {
        activate_window_by_index((size_t)found, WL_ACTIVATE_TOGGLE_MINIMIZE);
    }
}

static void on_wl_list_windows(void* user, int client_fd) {
    (void)user;
    if (!g_wl_server) return;
    wl_win_summary_t list[24];
    uint32_t count = 0;
    size_t top_idx = find_top_active_window_idx();

    /* Report from most-recently-used (top Z) down to bottom Z */
    for (size_t idx = g_num_windows; idx > 0 && count < 24u; --idx) {
        size_t i = idx - 1;
        const comp_window_t* w = &g_windows[i];
        if (g_active_session_id != 0u && w->session_id != g_active_session_id) continue;
        if (w->pending_close || w->anim_kind == 2u) continue;
        wl_win_summary_t* out = &list[count++];
        memset(out, 0, sizeof(*out));
        out->window_id = w->window_id;
        out->flags     = 0u;
        if (i == top_idx)      out->flags |= WL_WIN_FLAG_FOCUSED;
        if (w->is_minimized)   out->flags |= WL_WIN_FLAG_MINIMIZED;
        if (w->is_unresponsive) out->flags |= WL_WIN_FLAG_UNRESPONSIVE;
        snprintf(out->app_id, sizeof(out->app_id), "%s", w->app_id);
        snprintf(out->title,  sizeof(out->title),  "%s", w->title);
    }
    wl_server_send_window_list(g_wl_server, client_fd, list, count);
}

static void on_wl_client_pong(void* user, int client_fd, uint32_t serial) {
    (void)user; (void)serial;
    uint64_t now = zx_clock_get_monotonic();
    for (size_t i = 0; i < g_num_windows; ++i) {
        comp_window_t* w = &g_windows[i];
        if (!w->is_wayland || w->wl_client_fd != client_fd) continue;
        w->ping_serial         = 0u;
        w->ping_sent_ns        = 0u;
        w->last_pong_ns        = now;
        w->unresp_dialog_shown = false;
        if (w->is_unresponsive) {
            w->is_unresponsive      = false;
            w->unresp_fade_from     = w->unresp_overlay_alpha;
            w->unresp_fade_target   = 0u;
            w->unresp_fade_start_ns = now;
            dirty_rect_union_window(w);
            if (g_unresp_dialog_active && g_unresp_window_id == w->window_id) {
                close_crash_dialog();
            }
        }
    }
}

void wl_compositor_ping_window(comp_window_t* win, bool force_now) {
    if (!g_wl_server || !win || !win->is_wayland || win->wl_client_fd < 0) return;
    if (win->ping_serial != 0u && !force_now) return;
    uint64_t now = zx_clock_get_monotonic();
    if (!force_now && win->last_pong_ns != 0u && (now - win->last_pong_ns < 2000000000ULL)) {
        return;
    }
    win->ping_serial  = ++s_ping_seq;
    win->ping_sent_ns = now;
    wl_server_send_ping(g_wl_server, win->wl_client_fd, win->ping_serial);
}

void wl_compositor_try_init(void) {
    if (g_wl_server != NULL) return;
    wl_server_callbacks_t cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_surface_commit    = on_wl_surface_commit;
    cb.on_surface_destroy   = on_wl_surface_destroy;
    cb.on_client_disconnect = on_wl_client_disconnect;
    cb.on_cursor_change     = on_wl_cursor_change;
    cb.on_activate_app      = on_wl_activate_app;
    cb.on_activate_window   = on_wl_activate_window;
    cb.on_list_windows      = on_wl_list_windows;
    cb.on_client_pong       = on_wl_client_pong;
    g_wl_server = wl_server_create(g_fb_width, g_fb_height, &cb, NULL);
    if (g_wl_server && wl_server_add_socket(g_wl_server, "wayland-0") == 0) {
        log_status(STATUS_OKAY, "displayd", "Wayland server listening on /tmp/wayland-0 (xdg_shell + wlr_layer_shell).");
    } else if (g_wl_server) {
        wl_server_destroy(g_wl_server);
        g_wl_server = NULL;
    }
}

void wl_compositor_reset_pointer_state(void) {
    if (g_wl_server && s_wl_hover_fd >= 0 && s_wl_hover_sid != 0) {
        wl_server_send_pointer_leave(g_wl_server, s_wl_hover_fd, s_wl_hover_sid);
    }
    s_wl_grab_fd   = -1;
    s_wl_grab_sid  = 0;
    s_wl_hover_fd  = -1;
    s_wl_hover_sid = 0;
}

bool wl_compositor_handle_pointer(int32_t mx, int32_t my, bool is_click, bool pressed) {
    if (!g_wl_server) return false;

    /* Active button grab on a layer surface */
    if (s_wl_grab_fd >= 0 && s_wl_grab_sid != 0) {
        for (size_t i = 0; i < g_num_wl_layers; ++i) {
            wl_layer_entry_t* le = &g_wl_layers[i];
            if (le->client_fd == s_wl_grab_fd && le->surface_id == s_wl_grab_sid) {
                int32_t lx = mx - le->x;
                int32_t ly = my - le->y;
                if (is_click) {
                    wl_server_send_pointer_button(g_wl_server, le->client_fd, le->surface_id,
                                                  0x110u, pressed ? 1u : 0u, lx, ly);
                    if (!pressed) {
                        s_wl_grab_fd  = -1;
                        s_wl_grab_sid = 0;
                    }
                } else {
                    wl_server_send_pointer_motion(g_wl_server, le->client_fd, le->surface_id, lx, ly);
                }
                return true;
            }
        }
        s_wl_grab_fd  = -1;
        s_wl_grab_sid = 0;
    }

    /* Hit-test layers top-to-bottom (sorted by layer ASC, seq ASC) */
    for (size_t i = g_num_wl_layers; i > 0; --i) {
        wl_layer_entry_t* le = &g_wl_layers[i - 1];
        if (g_active_session_id != 0u && le->session_id != g_active_session_id) continue;
        if (le->layer < ZWLR_LAYER_TOP) continue; /* Only TOP/OVERLAY intercept above windows */
        if (mx >= le->x && mx < le->x + (int32_t)le->w &&
            my >= le->y && my < le->y + (int32_t)le->h) {
            int32_t lx = mx - le->x;
            int32_t ly = my - le->y;
            if (!is_click && (s_wl_hover_fd != le->client_fd || s_wl_hover_sid != le->surface_id)) {
                if (s_wl_hover_fd >= 0 && s_wl_hover_sid != 0) {
                    wl_server_send_pointer_leave(g_wl_server, s_wl_hover_fd, s_wl_hover_sid);
                }
                s_wl_hover_fd  = le->client_fd;
                s_wl_hover_sid = le->surface_id;
                compositor_set_cursor_shape(WL_CURSOR_ARROW);
            }
            if (is_click) {
                if (pressed) {
                    s_wl_grab_fd  = le->client_fd;
                    s_wl_grab_sid = le->surface_id;
                }
                wl_server_send_pointer_button(g_wl_server, le->client_fd, le->surface_id,
                                              0x110u, pressed ? 1u : 0u, lx, ly);
            } else {
                wl_server_send_pointer_motion(g_wl_server, le->client_fd, le->surface_id, lx, ly);
            }
            return true;
        }
    }

    /* Clicking outside all layer surfaces dismisses any open overlay (Start Menu / context / window picker) */
    if (is_click && pressed) {
        for (size_t i = 0; i < g_num_wl_layers; ++i) {
            if (g_active_session_id != 0u && g_wl_layers[i].session_id != g_active_session_id) continue;
            if (g_wl_layers[i].layer == ZWLR_LAYER_OVERLAY) {
                wl_server_send_pointer_button(g_wl_server, g_wl_layers[i].client_fd,
                                              g_wl_layers[i].surface_id, 0x110u, 1u, -1, -1);
            }
        }
    }

    /* Pointer left all layer surfaces: send pointer_leave once to clear hover highlight */
    if (!is_click && s_wl_hover_fd >= 0 && s_wl_hover_sid != 0) {
        wl_server_send_pointer_leave(g_wl_server, s_wl_hover_fd, s_wl_hover_sid);
        s_wl_hover_fd  = -1;
        s_wl_hover_sid = 0;
    }
    return false;
}

bool wl_compositor_handle_right_click(int32_t mx, int32_t my, bool pressed) {
    if (!g_wl_server) return false;
    for (size_t i = g_num_wl_layers; i > 0; --i) {
        wl_layer_entry_t* le = &g_wl_layers[i - 1];
        if (g_active_session_id != 0u && le->session_id != g_active_session_id) continue;
        if (le->layer < ZWLR_LAYER_TOP) continue;
        if (mx >= le->x && mx < le->x + (int32_t)le->w &&
            my >= le->y && my < le->y + (int32_t)le->h) {
            wl_server_send_pointer_button(g_wl_server, le->client_fd, le->surface_id,
                                          0x111u, pressed ? 1u : 0u,
                                          mx - le->x, my - le->y);
            return true;
        }
    }
    if (pressed) {
        for (size_t i = 0; i < g_num_wl_layers; ++i) {
            if (g_active_session_id != 0u && g_wl_layers[i].session_id != g_active_session_id) continue;
            if (g_wl_layers[i].layer == ZWLR_LAYER_OVERLAY) {
                wl_server_send_pointer_button(g_wl_server, g_wl_layers[i].client_fd,
                                              g_wl_layers[i].surface_id, 0x110u, 1u, -1, -1);
            }
        }
    }
    return false;
}

void wl_compositor_send_window_pointer(comp_window_t* win, int32_t lx, int32_t ly, bool is_click, bool pressed) {
    if (!g_wl_server || !win || !win->is_wayland) return;
    if (is_click) {
        if (pressed) wl_compositor_ping_window(win, false);
        wl_server_send_pointer_button(g_wl_server, win->wl_client_fd, win->wl_surface_id,
                                      0x110u, pressed ? 1u : 0u, lx, ly);
    } else {
        wl_server_send_pointer_motion(g_wl_server, win->wl_client_fd, win->wl_surface_id, lx, ly);
    }
}

void wl_compositor_send_window_leave(comp_window_t* win) {
    if (!g_wl_server || !win || !win->is_wayland) return;
    wl_server_send_pointer_leave(g_wl_server, win->wl_client_fd, win->wl_surface_id);
}

void wl_compositor_send_key_ex(comp_window_t* win, uint32_t keycode, uint32_t state, uint32_t mods, uint32_t ch) {
    if (!g_wl_server || !win || !win->is_wayland) return;
    if (state != 0u) wl_compositor_ping_window(win, false);
    wl_server_send_keyboard_key(g_wl_server, win->wl_client_fd, win->wl_surface_id,
                                keycode, state, mods, ch);
}

/* ==============================================================================
 * Window Table Helpers
 * ============================================================================== */

comp_window_t* find_window(uint32_t window_id, size_t* out_idx) {
    if (window_id == 0) return NULL;
    for (size_t i = 0; i < g_num_windows; ++i) {
        if (g_windows[i].window_id == window_id) {
            if (out_idx) *out_idx = i;
            return &g_windows[i];
        }
    }
    return NULL;
}

void release_window_resources(comp_window_t* win) {
    if (!win) return;
    if (win->client_surface) {
        pixman_image_unref(win->client_surface);
        win->client_surface = NULL;
    }
}

/* ==============================================================================
 * Main Compositor Loop (Event-Driven Zircon Port + 60 FPS Render Tick)
 * ============================================================================== */

zx_handle_t compositor_create_local_client_channel(void) {
    zx_handle_t srv_ep = ZX_HANDLE_INVALID;
    zx_handle_t cli_ep = ZX_HANDLE_INVALID;
    if (zx_channel_create(0, &srv_ep, &cli_ep) != ZX_OK) {
        return ZX_HANDLE_INVALID;
    }
    int slot = comp_alloc_client_slot(1);
    if (slot >= 0) {
        g_comp_clients[slot] = srv_ep;
        g_active_comp_clients++;
        comp_arm_client_port(slot);
        return cli_ep;
    }
    zx_handle_close(srv_ep);
    zx_handle_close(cli_ep);
    return ZX_HANDLE_INVALID;
}

static void run_compositor_loop(void) {
    log_status(STATUS_OKAY, "displayd", "Compositor loop active (Wayland + 60 FPS render tick).");

    if (g_comp_port == ZX_HANDLE_INVALID) {
        zx_port_create(0, &g_comp_port);
    }
    for (int c = 0; c < g_comp_clients_cap; ++c) {
        if (g_comp_clients[c] != ZX_HANDLE_INVALID) {
            comp_arm_client_port(c);
        }
    }

    uint8_t req_buf[1024] __attribute__((aligned(8)));
    uint8_t rep_buf[256]  __attribute__((aligned(8)));
    zx_handle_t handles[IRIS_IPC_MAX_HANDLES];

    bool has_input_polling = (g_num_input_devs > 0 || g_root_resource != ZX_HANDLE_INVALID);

    const zx_duration_t FRAME_PERIOD_NS = 16666667ULL; /* 60 FPS (~16.67 ms) */
    zx_time_t next_frame_deadline = zx_clock_get_monotonic() + FRAME_PERIOD_NS;
    zx_time_t next_mem_check_ns   = zx_clock_get_monotonic() + ZX_SEC(1);

    while (g_active_comp_clients > 0) {
        /* 1. Poll input devices & Wayland clients non-blocking */
        if (has_input_polling) {
            poll_input_devices();
        }
        if (g_wl_server != NULL) {
            wl_server_poll_nonblock(g_wl_server);
        }

        /* 2. Drain control IPC messages from init (`IRIS_PROTO_COMPOSITOR`) */
        bool pending_show_oom = false;
        for (int c = 0; c < g_comp_clients_cap; ++c) {
            zx_handle_t ch = g_comp_clients[c];
            if (ch == ZX_HANDLE_INVALID) continue;

            for (;;) {
                uint32_t act_bytes   = 0;
                uint32_t act_handles = 0;
                zx_status_t st = zx_channel_read(ch, 0,
                                                 req_buf, handles,
                                                 sizeof(req_buf), IRIS_IPC_MAX_HANDLES,
                                                 &act_bytes, &act_handles);
                if (st == ZX_ERR_SHOULD_WAIT) break;
                if (st != ZX_OK) {
                    if (st == ZX_ERR_PEER_CLOSED) {
                        zx_handle_close(ch);
                        g_comp_clients[c] = ZX_HANDLE_INVALID;
                        g_comp_client_armed[c] = false;
                        g_active_comp_clients--;
                    }
                    break;
                }

                if (act_bytes < sizeof(iris_msg_hdr_t)) {
                    for (uint32_t h = 0; h < act_handles; ++h) {
                        if (handles[h] != ZX_HANDLE_INVALID) zx_handle_close(handles[h]);
                    }
                    continue;
                }

                const iris_msg_hdr_t* req_hdr = (const iris_msg_hdr_t*)req_buf;
                if (!iris_msg_hdr_is_valid(req_hdr, IRIS_PROTO_COMPOSITOR)) {
                    for (uint32_t h = 0; h < act_handles; ++h) {
                        if (handles[h] != ZX_HANDLE_INVALID) zx_handle_close(handles[h]);
                    }
                    continue;
                }

                iris_msg_hdr_t* rep_hdr = (iris_msg_hdr_t*)rep_buf;
                uint32_t rep_total_len  = sizeof(iris_msg_hdr_t);
                zx_handle_t rep_handle  = ZX_HANDLE_INVALID;
                uint32_t num_rep_hnds   = 0;

                switch (req_hdr->opcode) {
                    case IRIS_COMPOSITOR_OP_OPEN_CLIENT: {
                        for (uint32_t h = 0; h < act_handles; ++h) {
                            if (handles[h] != ZX_HANDLE_INVALID) zx_handle_close(handles[h]);
                        }
                        zx_handle_t srv_ep = ZX_HANDLE_INVALID;
                        zx_handle_t cli_ep = ZX_HANDLE_INVALID;
                        zx_status_t ch_st = zx_channel_create(0, &srv_ep, &cli_ep);
                        if (ch_st == ZX_OK) {
                            int slot = comp_alloc_client_slot(0);
                            if (slot < 0) {
                                zx_handle_close(srv_ep);
                                zx_handle_close(cli_ep);
                                ch_st = ZX_ERR_NO_MEMORY;
                            } else {
                                g_comp_clients[slot] = srv_ep;
                                g_active_comp_clients++;
                                comp_arm_client_port(slot);
                                rep_handle   = cli_ep;
                                num_rep_hnds = 1;
                            }
                        }
                        iris_msg_hdr_init_reply(rep_hdr, req_hdr, ch_st, 0);
                        break;
                    }

                    case IRIS_COMPOSITOR_OP_SET_BOOT_STAGE: {
                        zx_handle_t opt_h = (act_handles >= 1) ? handles[0] : ZX_HANDLE_INVALID;
                        for (uint32_t h = 1; h < act_handles; ++h) {
                            if (handles[h] != ZX_HANDLE_INVALID) zx_handle_close(handles[h]);
                        }
                        uint32_t stage = 0;
                        if (req_hdr->payload_len >= sizeof(iris_compositor_boot_stage_req_t)) {
                            const iris_compositor_boot_stage_req_t* breq =
                                (const iris_compositor_boot_stage_req_t*)(req_buf + sizeof(iris_msg_hdr_t));
                            stage = breq->stage;
                        }
                        if (stage == 6u) {
                            if (g_net_channel != ZX_HANDLE_INVALID) zx_handle_close(g_net_channel);
                            g_net_channel = opt_h;
                            iris_msg_hdr_init_reply(rep_hdr, req_hdr, ZX_OK, 0);
                            break;
                        }
                        if (opt_h != ZX_HANDLE_INVALID) {
                            iris_set_fshost_channel(opt_h);
                            login_set_fs_channel(opt_h);
                            init_font_subsystem();
                            wl_compositor_try_init();
                        }
                        const zx_duration_t stage_dur = (stage >= 5u) ? 350000000ULL : 260000000ULL;
                        const zx_time_t stage_start   = zx_clock_get_monotonic();
                        for (;;) {
                            if (has_input_polling) poll_input_devices();
                            zx_time_t cur_t = zx_clock_get_monotonic();
                            zx_duration_t el = (cur_t > stage_start) ? (cur_t - stage_start) : 0;
                            if (el >= stage_dur) {
                                render_boot_splash_ex(stage, 256u);
                                g_cursor_dirty = false;
                                break;
                            }
                            uint32_t a = (uint32_t)((el * 256ULL) / stage_dur);
                            render_boot_splash_ex(stage, a);
                            g_cursor_dirty = false;
                            zx_nanosleep(zx_clock_get_monotonic() + FRAME_PERIOD_NS);
                        }

                        if (stage >= 5u) {
                            compositor_capture_boot_splash_frame();
                            g_boot_splash_active = false;
                            init_desktop_wallpaper();
                            login_show();
                            compositor_begin_boot_to_login_crossfade();
                            next_frame_deadline = zx_clock_get_monotonic() + FRAME_PERIOD_NS;
                        }
                        iris_msg_hdr_init_reply(rep_hdr, req_hdr, ZX_OK, 0);
                        break;
                    }

                    case IRIS_COMPOSITOR_OP_SHOW_PANIC: {
                        for (uint32_t h = 0; h < act_handles; ++h) {
                            if (handles[h] != ZX_HANDLE_INVALID) zx_handle_close(handles[h]);
                        }
                        if (req_hdr->payload_len >= sizeof(iris_compositor_panic_req_t)) {
                            const iris_compositor_panic_req_t* preq =
                                (const iris_compositor_panic_req_t*)(req_buf + sizeof(iris_msg_hdr_t));
                            compositor_show_panic_overlay(preq);
                        }
                        iris_msg_hdr_init_reply(rep_hdr, req_hdr, ZX_OK, 0);
                        break;
                    }

                    case IRIS_COMPOSITOR_OP_SHOW_LOGIN: {
                        for (uint32_t h = 0; h < act_handles; ++h) {
                            if (handles[h] != ZX_HANDLE_INVALID) zx_handle_close(handles[h]);
                        }
                        wl_compositor_reset_pointer_state();
                        input_reset_window_state(0);
                        compositor_set_cursor_shape(WL_CURSOR_ARROW);
                        login_show();
                        dirty_rect_union(0, 0, g_fb_width, g_fb_height);
                        continue; /* One-way notification from init; do not queue unread reply */
                    }

                    case IRIS_COMPOSITOR_OP_SHOW_OOM: {
                        for (uint32_t h = 0; h < act_handles; ++h) {
                            if (handles[h] != ZX_HANDLE_INVALID) zx_handle_close(handles[h]);
                        }
                        pending_show_oom = true;
                        continue; /* One-way notification from init; open dialog after draining IPC */
                    }

                    default: {
                        for (uint32_t h = 0; h < act_handles; ++h) {
                            if (handles[h] != ZX_HANDLE_INVALID) zx_handle_close(handles[h]);
                        }
                        iris_msg_hdr_init_reply(rep_hdr, req_hdr, ZX_ERR_NOT_SUPPORTED, 0);
                        break;
                    }
                }

                zx_channel_write(ch, 0, rep_buf, rep_total_len,
                                 num_rep_hnds > 0 ? &rep_handle : NULL, num_rep_hnds);
            }
        }

        if (pending_show_oom) {
            compositor_show_oom_dialog();
        }

        /* 3. Tick wallpaper crossfade & immediate software cursor update */
        compositor_tick_wallpaper_crossfade();
        if (g_cursor_dirty) {
            update_screen(0, 0, 0, 0);
            g_cursor_dirty = false;
        }

        /* 4. Render Tick Pacing (60 FPS) & 1 Hz Proactive Memory Pressure Check */
        zx_time_t now = zx_clock_get_monotonic();
        if (now >= next_mem_check_ns) {
            compositor_check_memory_pressure();
            next_mem_check_ns = now + ZX_SEC(1);
        }
        if (now >= next_frame_deadline) {
            if (login_is_active()) {
                login_tick_caret();
            } else {
                compositor_tick_window_animations();
            }
            if (g_dirty_active) {
                composite_and_flush(g_dirty_rect.x, g_dirty_rect.y, g_dirty_rect.w, g_dirty_rect.h);
                g_dirty_active = false;
                g_cursor_dirty = false;
            } else if (g_cursor_dirty) {
                update_screen(0, 0, 0, 0);
                g_cursor_dirty = false;
            }

            next_frame_deadline += FRAME_PERIOD_NS;
            if (next_frame_deadline <= now) {
                next_frame_deadline = now + FRAME_PERIOD_NS;
            }
        }

        /* 5. Wait on Zircon Port (wakes immediately on Wayland OR control IPC traffic) */
        now = zx_clock_get_monotonic();
        if (next_frame_deadline > now) {
            zx_duration_t wait_dur = next_frame_deadline - now;
            if (g_num_input_devs > 0 && wait_dur > ZX_MSEC(4)) {
                wait_dur = ZX_MSEC(4);
            }
            if (g_comp_port != ZX_HANDLE_INVALID) {
                if (g_wl_server != NULL) {
                    wl_server_arm_port(g_wl_server, (uint32_t)g_comp_port, COMP_PORT_KEY_WAYLAND);
                }
                zx_port_packet_t pkt;
                zx_time_t deadline = zx_clock_get_monotonic() + wait_dur;
                zx_status_t wst = zx_port_wait(g_comp_port, deadline, &pkt);
                if (wst == ZX_OK) {
                    if (g_wl_server != NULL &&
                        wl_server_notify_port_key(g_wl_server, pkt.key, COMP_PORT_KEY_WAYLAND)) {
                        /* Immediate wakeup for Wayland client traffic; drained at top of loop */
                    } else if (pkt.key < COMP_PORT_KEY_WAYLAND) {
                        int slot = (int)pkt.key;
                        if (slot >= 0 && slot < g_comp_clients_cap) {
                            g_comp_client_armed[slot] = false;
                            if (g_comp_clients[slot] != ZX_HANDLE_INVALID) {
                                if ((pkt.signal.observed & ZX_CHANNEL_PEER_CLOSED) &&
                                    !(pkt.signal.observed & ZX_CHANNEL_READABLE)) {
                                    zx_handle_close(g_comp_clients[slot]);
                                    g_comp_clients[slot] = ZX_HANDLE_INVALID;
                                    g_active_comp_clients--;
                                } else {
                                    comp_arm_client_port(slot);
                                }
                            }
                        }
                    }
                } else if (wst != ZX_ERR_TIMED_OUT) {
                    break;
                }
            } else {
                zx_nanosleep(zx_clock_get_monotonic() + wait_dur);
            }
        }
    }
}

/* ==============================================================================
 * Process Entry Point
 * ============================================================================== */

int main(int argc, char* argv[]) {
    g_server_channel = zx_take_startup_handle(PA_HND(PA_USER0, 0));
    g_gpu_channel    = zx_take_startup_handle(PA_HND(PA_USER1, 0));
    g_root_resource  = iris_root_resource();
    if (g_root_resource == ZX_HANDLE_INVALID) {
        g_root_resource = zx_take_startup_handle(PA_HND(PA_RESOURCE, 0));
    }

    if (g_server_channel == ZX_HANDLE_INVALID || g_gpu_channel == ZX_HANDLE_INVALID) {
        log_status(STATUS_FAIL, "displayd", "Missing required startup channel handles.");
        return 1;
    }

    int slot0 = comp_alloc_client_slot(0);
    if (slot0 < 0) return 1;
    g_comp_clients[slot0] = g_server_channel;
    g_server_channel = ZX_HANDLE_INVALID;
    g_active_comp_clients = 1;

    bool show_crash  = false;
    bool boot_splash = false;
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && strcmp(argv[i], "--show-crash-dialog") == 0) {
            show_crash = true;
        } else if (argv[i] && strcmp(argv[i], "--boot-splash") == 0) {
            boot_splash = true;
        }
    }

    extern zx_handle_t iris_get_system_channel(void);
    zx_handle_t sys_ctrl_ch = zx_take_startup_handle(PA_HND(PA_USER2, 1));
    if (sys_ctrl_ch == ZX_HANDLE_INVALID) {
        sys_ctrl_ch = iris_get_system_channel();
    }
    zx_handle_t fs_ch = zx_take_startup_handle(PA_HND(PA_NS_DIR, 0));
    if (fs_ch != ZX_HANDLE_INVALID) {
        iris_set_fshost_channel(fs_ch);
    }
    zx_handle_t pty_ch = zx_take_startup_handle(PA_HND(PA_USER0, 2));
    if (pty_ch != ZX_HANDLE_INVALID) {
        iris_set_pty_channel(pty_ch);
    }
    login_init(fs_ch, sys_ctrl_ch);

    zx_status_t st = connect_to_virtio_gpu();
    if (st != ZX_OK) return 1;

    st = init_cursor_sprite();
    if (st != ZX_OK) {
        log_status(STATUS_FAIL, "displayd", "Failed to initialize cursor sprite (%d).", st);
        return 1;
    }

    if (boot_splash) {
        load_boot_splash_assets_from_vmo();
        g_boot_splash_active = true;
        render_boot_splash(0);
    } else {
        st = init_font_subsystem();
        if (st != ZX_OK) {
            log_status(STATUS_WARN, "displayd", "Font subsystem initialized with fallback.");
        }
        st = init_desktop_wallpaper();
        if (st != ZX_OK) {
            log_status(STATUS_FAIL, "displayd", "Failed to initialize desktop wallpaper (%d).", st);
            return 1;
        }
        /* Always bind /tmp/wayland-0 on crash-recovery restarts as well */
        wl_compositor_try_init();

        char crash_log_buf[512];
        memset(crash_log_buf, 0, sizeof(crash_log_buf));
        FILE* fp = fopen("/tmp/compositor_crash.log", "r");
        if (fp) {
            show_crash = true;
            size_t nr = fread(crash_log_buf, 1, sizeof(crash_log_buf) - 1, fp);
            if (nr > 0) crash_log_buf[nr] = '\0';
            fclose(fp);
            unlink("/tmp/compositor_crash.log");
        }
        if (show_crash) {
            if (crash_log_buf[0] == '\0') {
                snprintf(crash_log_buf, sizeof(crash_log_buf),
                         "Process: bin/iris_compositor\n"
                         "Status: Restarted by supervisor\n"
                         "Action: Auto-recovered\n");
            }
            init_crash_dialog(crash_log_buf);
            log_status(STATUS_OKAY, "displayd", "Spawned modal crash recovery dialog (System Notice).");
        }
        login_show();
        composite_and_flush(0, 0, g_fb_width, g_fb_height);
    }

    init_input_subsystems();
    run_compositor_loop();

    /* Clean teardown */
    g_shutdown = true;
    if (g_crash_dialog_active) close_crash_dialog();
    for (size_t d = 0; d < g_num_input_devs; ++d) {
        virtio_input_teardown(&g_input_devs[d]);
    }
    g_num_input_devs = 0;

    for (size_t i = 0; i < g_num_windows; ++i) {
        release_window_resources(&g_windows[i]);
    }
    g_num_windows = 0;

    if (g_cursor_surface)    pixman_image_unref(g_cursor_surface);
    if (g_cursor_pixels)     free(g_cursor_pixels);
    if (g_wallpaper_surface) pixman_image_unref(g_wallpaper_surface);
    if (g_backbuf_surface)   pixman_image_unref(g_backbuf_surface);
    if (g_backbuf_pixels)    free(g_backbuf_pixels);
    if (g_scanout_surface)   pixman_image_unref(g_scanout_surface);
    if (g_wl_server) {
        wl_server_destroy(g_wl_server);
        g_wl_server = NULL;
    }
    free(g_wl_layers);
    if (g_comp_port != ZX_HANDLE_INVALID) zx_handle_close(g_comp_port);
    if (g_net_channel != ZX_HANDLE_INVALID) zx_handle_close(g_net_channel);
    free(g_windows);
    free(g_comp_clients);

    if (g_fb_vaddr != 0 && g_fb_size > 0) {
        zx_vmar_unmap(zx_vmar_root_self(), g_fb_vaddr, g_fb_size);
    }
    if (g_fb_vmo != ZX_HANDLE_INVALID) zx_handle_close(g_fb_vmo);
    if (g_gpu_channel != ZX_HANDLE_INVALID) zx_handle_close(g_gpu_channel);
    cleanup_font_subsystem();

    log_status(STATUS_OKAY, "displayd", "Daemon exited cleanly.");
    return 0;
}
