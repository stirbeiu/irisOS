/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libwayland/include/wayland-server.h
 * Purpose: Minimal Wayland server library for displayd over POSIX AF_UNIX + SCM_RIGHTS.
 *
 * Licensing: MIT License. Permissive Zone 1 SDK header.
 */

#ifndef WAYLAND_SERVER_H_
#define WAYLAND_SERVER_H_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <wayland-wire.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct wl_server wl_server_t;

typedef struct wl_srv_surface_info {
    int       client_fd;
    uint32_t  surface_id;
    uint32_t  width;
    uint32_t  height;
    uint32_t  stride;
    uint32_t  format;
    uint32_t* pixels;          /* Mapped shared memory pixels (from wl_shm VMO FD) */
    bool      is_layer_surface;
    uint32_t  layer;
    uint32_t  anchor;
    int32_t   exclusive_zone;
    uint32_t  win_caps;
    char      app_id[32];
    char      title[64];
} wl_srv_surface_info_t;

typedef struct wl_server_callbacks {
    void (*on_surface_commit)(void* user, const wl_srv_surface_info_t* surf,
                              int32_t dmg_x, int32_t dmg_y, int32_t dmg_w, int32_t dmg_h);
    void (*on_surface_destroy)(void* user, int client_fd, uint32_t surface_id);
    void (*on_client_disconnect)(void* user, int client_fd);
    void (*on_cursor_change)(void* user, int client_fd, uint32_t surface_id, uint32_t cursor_shape);
    void (*on_activate_app)(void* user, int client_fd, const char* app_name);
    void (*on_activate_window)(void* user, int client_fd, uint32_t window_id, uint32_t action);
    void (*on_list_windows)(void* user, int client_fd);
    void (*on_client_pong)(void* user, int client_fd, uint32_t serial);
} wl_server_callbacks_t;

wl_server_t* wl_server_create(uint32_t output_w, uint32_t output_h,
                              const wl_server_callbacks_t* cb, void* user);
int          wl_server_add_socket(wl_server_t* srv, const char* socket_name);
void         wl_server_poll_nonblock(wl_server_t* srv);
/**
 * @brief Arm one-shot async port waits (`ZX_WAIT_ASYNC_ONCE`) on the listening socket
 *        (`key_base`) and any connected client sockets (`key_base + 1 + client_fd`)
 *        that do not already have an active async wait pending.
 *
 * @param srv         Wayland server instance.
 * @param port_handle Zircon port handle (`zx_handle_t`).
 * @param key_base    Base port packet key reserved for Wayland sockets.
 */
void         wl_server_arm_port(wl_server_t* srv, uint32_t port_handle, uint64_t key_base);

/**
 * @brief Acknowledge a port packet dequeued from `zx_port_wait` so the corresponding
 *        Wayland socket is marked unarmed and ready to be re-armed on the next cycle.
 *
 * @param srv      Wayland server instance.
 * @param pkt_key  `pkt.key` returned by `zx_port_wait`.
 * @param key_base Same `key_base` passed to `wl_server_arm_port`.
 * @return `true` if `pkt_key` belonged to the Wayland server (`>= key_base`).
 */
bool         wl_server_notify_port_key(wl_server_t* srv, uint64_t pkt_key, uint64_t key_base);
void         wl_server_destroy(wl_server_t* srv);

/* Event push helpers from displayd to Wayland clients */
void         wl_server_send_pointer_motion(wl_server_t* srv, int client_fd, uint32_t surface_id,
                                           int32_t local_x, int32_t local_y);
void         wl_server_send_pointer_leave(wl_server_t* srv, int client_fd, uint32_t surface_id);
void         wl_server_send_pointer_button(wl_server_t* srv, int client_fd, uint32_t surface_id,
                                           uint32_t button, uint32_t state,
                                           int32_t local_x, int32_t local_y);
void         wl_server_send_keyboard_key(wl_server_t* srv, int client_fd, uint32_t surface_id,
                                         uint32_t keycode, uint32_t state,
                                         uint32_t mods, uint32_t utf8_ch);
void         wl_server_send_toplevel_close(wl_server_t* srv, int client_fd, uint32_t surface_id);
void         wl_server_send_surface_configure(wl_server_t* srv, int client_fd, uint32_t surface_id,
                                              uint32_t width, uint32_t height);
void         wl_server_send_ping(wl_server_t* srv, int client_fd, uint32_t serial);
void         wl_server_send_window_list(wl_server_t* srv, int client_fd,
                                        const wl_win_summary_t* windows, uint32_t count);
void         wl_server_close_client(wl_server_t* srv, int client_fd);

#ifdef __cplusplus
}
#endif

#endif /* WAYLAND_SERVER_H_ */
