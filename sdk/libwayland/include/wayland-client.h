/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libwayland/include/wayland-client.h
 * Purpose: Standard Wayland client API over POSIX AF_UNIX + wl_shm (VMO mmap).
 *
 * Licensing: MIT License. Permissive Zone 1 SDK header.
 */

#ifndef WAYLAND_CLIENT_H_
#define WAYLAND_CLIENT_H_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <wayland-wire.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct wl_display wl_display_t;

typedef struct wl_client_callbacks {
    void (*on_output_mode)(void* user, uint32_t width, uint32_t height);
    void (*on_surface_configure)(void* user, uint32_t surface_id, uint32_t serial, uint32_t width, uint32_t height);
    void (*on_toplevel_close)(void* user, uint32_t surface_id);
    void (*on_pointer_motion)(void* user, uint32_t surface_id, int32_t x, int32_t y);
    void (*on_pointer_leave)(void* user, uint32_t surface_id);
    void (*on_pointer_button)(void* user, uint32_t surface_id, uint32_t button, uint32_t state, int32_t x, int32_t y);
    void (*on_keyboard_key)(void* user, uint32_t surface_id, uint32_t keycode, uint32_t state, uint32_t mods, uint32_t ch);
    void (*on_window_list)(void* user, const wl_win_summary_t* windows, uint32_t count);
} wl_client_callbacks_t;

/* Connection & event loop */
wl_display_t* wl_display_connect(const char* name);
void          wl_display_disconnect(wl_display_t* dpy);
int           wl_display_get_fd(const wl_display_t* dpy);
void          wl_display_set_callbacks(wl_display_t* dpy, const wl_client_callbacks_t* cb, void* user);
int           wl_display_dispatch(wl_display_t* dpy);
int           wl_display_dispatch_nonblock(wl_display_t* dpy);
int           wl_display_roundtrip(wl_display_t* dpy);
uint32_t      wl_display_alloc_id(wl_display_t* dpy);

/* Registry & globals */
uint32_t      wl_display_bind_global(wl_display_t* dpy, uint32_t global_name);

/* Surfaces & SHM buffers (zero-copy VMO via SCM_RIGHTS) */
uint32_t      wl_compositor_create_surface(wl_display_t* dpy, uint32_t comp_id);
void          wl_compositor_activate_app(wl_display_t* dpy, uint32_t comp_id, const char* app_name);
void          wl_compositor_activate_window(wl_display_t* dpy, uint32_t comp_id, uint32_t window_id, uint32_t action);
void          wl_compositor_list_windows(wl_display_t* dpy, uint32_t comp_id);
uint32_t      wl_shm_create_pool(wl_display_t* dpy, uint32_t shm_id, int shm_fd, uint32_t size);
uint32_t      wl_shm_pool_create_buffer(wl_display_t* dpy, uint32_t pool_id,
                                        uint32_t offset, uint32_t width, uint32_t height,
                                        uint32_t stride, uint32_t format);
void          wl_shm_pool_destroy(wl_display_t* dpy, uint32_t pool_id);
void          wl_buffer_destroy(wl_display_t* dpy, uint32_t buffer_id);

void          wl_surface_attach(wl_display_t* dpy, uint32_t surface_id, uint32_t buffer_id, int32_t x, int32_t y);
void          wl_surface_damage(wl_display_t* dpy, uint32_t surface_id, int32_t x, int32_t y, int32_t w, int32_t h);
void          wl_surface_commit(wl_display_t* dpy, uint32_t surface_id);
void          wl_surface_set_cursor(wl_display_t* dpy, uint32_t surface_id, uint32_t cursor_shape);
void          wl_surface_destroy(wl_display_t* dpy, uint32_t surface_id);

/* xdg_shell toplevel windows */
uint32_t      xdg_wm_base_create_toplevel(wl_display_t* dpy, uint32_t xdg_base_id,
                                          uint32_t surface_id, const char* title);
void          xdg_toplevel_set_caps(wl_display_t* dpy, uint32_t xdg_base_id,
                                    uint32_t surface_id, uint32_t caps);
void          xdg_toplevel_set_app_id(wl_display_t* dpy, uint32_t xdg_base_id,
                                      uint32_t surface_id, const char* app_id);

/* zwlr_layer_shell_v1 panels & overlays (used by standalone shell/taskbar) */
uint32_t      zwlr_layer_shell_create_surface(wl_display_t* dpy, uint32_t layer_shell_id,
                                              uint32_t surface_id, uint32_t layer,
                                              uint32_t anchor, uint32_t width, uint32_t height,
                                              int32_t exclusive_zone, const char* ns);

#ifdef __cplusplus
}
#endif

#endif /* WAYLAND_CLIENT_H_ */
