/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libwayland/include/wayland-wire.h
 * Purpose: Standard Wayland binary wire framing over POSIX AF_UNIX + SCM_RIGHTS.
 *
 * Licensing: MIT License. Permissive Zone 1 SDK header.
 */

#ifndef WAYLAND_WIRE_H_
#define WAYLAND_WIRE_H_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Standard Wayland 8-byte message header */
typedef struct wl_wire_hdr {
    uint32_t object_id;
    uint32_t size_opcode; /* (byte_size << 16) | (opcode & 0xFFFF) */
} wl_wire_hdr_t;

#define WL_WIRE_MAX_PAYLOAD 2048u

static inline uint16_t wl_wire_size(const wl_wire_hdr_t* h)   { return (uint16_t)(h->size_opcode >> 16); }
static inline uint16_t wl_wire_opcode(const wl_wire_hdr_t* h) { return (uint16_t)(h->size_opcode & 0xFFFFu); }
static inline uint32_t wl_wire_pack(uint16_t size, uint16_t opcode) {
    return ((uint32_t)size << 16) | (uint32_t)opcode;
}

/* Well-known global interface names */
#define WL_IFACE_DISPLAY          "wl_display"
#define WL_IFACE_REGISTRY         "wl_registry"
#define WL_IFACE_COMPOSITOR       "wl_compositor"
#define WL_IFACE_SHM              "wl_shm"
#define WL_IFACE_SEAT             "wl_seat"
#define WL_IFACE_OUTPUT           "wl_output"
#define WL_IFACE_XDG_WM_BASE      "xdg_wm_base"
#define WL_IFACE_LAYER_SHELL      "zwlr_layer_shell_v1"

/* Well-known static global IDs advertised by displayd */
#define WL_OBJ_DISPLAY            1u
#define WL_GLOBAL_COMPOSITOR      1u
#define WL_GLOBAL_SHM             2u
#define WL_GLOBAL_SEAT            3u
#define WL_GLOBAL_OUTPUT          4u
#define WL_GLOBAL_XDG_WM_BASE     5u
#define WL_GLOBAL_LAYER_SHELL     6u

/* Standard Wayland opcodes */
/* wl_display requests */
#define WL_DISPLAY_SYNC               0u
#define WL_DISPLAY_GET_REGISTRY       1u
/* wl_display events */
#define WL_DISPLAY_EVT_ERROR          0u
#define WL_DISPLAY_EVT_DELETE_ID      1u

/* wl_callback events */
#define WL_CALLBACK_EVT_DONE          0u

/* wl_registry requests & events */
#define WL_REGISTRY_BIND              0u
#define WL_REGISTRY_EVT_GLOBAL        0u
#define WL_REGISTRY_EVT_GLOBAL_REMOVE 1u

/* wl_compositor requests & events */
#define WL_COMPOSITOR_CREATE_SURFACE  0u
#define WL_COMPOSITOR_ACTIVATE_APP    1u
#define WL_COMPOSITOR_ACTIVATE_WINDOW 2u
#define WL_COMPOSITOR_LIST_WINDOWS    3u
#define WL_COMPOSITOR_EVT_WINDOW_LIST 0u

/* Window summary entry returned by WL_COMPOSITOR_EVT_WINDOW_LIST */
#define WL_WIN_FLAG_FOCUSED           (1u << 0)
#define WL_WIN_FLAG_MINIMIZED         (1u << 1)
#define WL_WIN_FLAG_UNRESPONSIVE      (1u << 2)

#define WL_ACTIVATE_FOCUS             0u
#define WL_ACTIVATE_TOGGLE_MINIMIZE   1u

typedef struct wl_win_summary {
    uint32_t window_id;
    uint32_t flags;
    char     app_id[24];
    char     title[48];
} wl_win_summary_t;

/* wl_shm requests */
#define WL_SHM_CREATE_POOL            0u
/* wl_shm_pool requests */
#define WL_SHM_POOL_CREATE_BUFFER     0u
#define WL_SHM_POOL_DESTROY           1u
#define WL_SHM_POOL_RESIZE            2u
/* wl_buffer requests & events */
#define WL_BUFFER_DESTROY             0u
#define WL_BUFFER_EVT_RELEASE         0u

/* wl_surface requests */
#define WL_SURFACE_DESTROY            0u
#define WL_SURFACE_ATTACH             1u
#define WL_SURFACE_DAMAGE             2u
#define WL_SURFACE_COMMIT             6u
#define WL_SURFACE_SET_CURSOR         7u

/* Standard cursor shapes */
#define WL_CURSOR_ARROW               0u
#define WL_CURSOR_HAND                1u
#define WL_CURSOR_RESIZE_EW           2u
#define WL_CURSOR_RESIZE_NS           3u
#define WL_CURSOR_RESIZE_NWSE         4u
#define WL_CURSOR_RESIZE_NESW         5u
#define WL_CURSOR_IBEAM               6u
#define WL_CURSOR_WAIT                7u
#define WL_CURSOR_COUNT               8u

/* Keyboard modifier bitmasks */
#define WL_MOD_SHIFT                  (1u << 0)
#define WL_MOD_CTRL                   (1u << 1)
#define WL_MOD_ALT                    (1u << 2)
#define WL_MOD_CAPS                   (1u << 3)

/* wl_seat requests & events */
#define WL_SEAT_GET_POINTER           0u
#define WL_SEAT_GET_KEYBOARD          1u
#define WL_SEAT_EVT_CAPABILITIES      0u

/* wl_pointer events (sent on WL_GLOBAL_SEAT) */
#define WL_POINTER_EVT_ENTER          0u
#define WL_POINTER_EVT_LEAVE          1u
#define WL_POINTER_EVT_MOTION         2u
#define WL_POINTER_EVT_BUTTON         3u

/* wl_keyboard events (sent on WL_GLOBAL_SEAT) */
#define WL_KEYBOARD_EVT_KEY           4u

/* wl_output events (sent on WL_GLOBAL_OUTPUT) */
#define WL_OUTPUT_EVT_MODE            1u

/* xdg_wm_base / xdg_surface / xdg_toplevel (events sent on WL_GLOBAL_XDG_WM_BASE) */
#define XDG_WM_BASE_GET_XDG_SURFACE   2u
#define XDG_WM_BASE_PONG              3u
#define XDG_SURFACE_GET_TOPLEVEL      1u
#define XDG_SURFACE_ACK_CONFIGURE     4u
#define XDG_SURFACE_EVT_CONFIGURE     0u
#define XDG_TOPLEVEL_DESTROY          0u
#define XDG_TOPLEVEL_SET_TITLE        2u
#define XDG_TOPLEVEL_SET_CAPS         3u
#define XDG_TOPLEVEL_SET_APP_ID       4u
#define XDG_TOPLEVEL_EVT_CONFIGURE    0u
#define XDG_TOPLEVEL_EVT_CLOSE        1u
#define XDG_WM_BASE_EVT_PING          2u

/* Window capability bitmask (declared via XDG_TOPLEVEL_SET_CAPS) */
#define WL_WIN_CAP_RESIZABLE          (1u << 0)
#define WL_WIN_CAP_MINIMIZABLE        (1u << 1)
#define WL_WIN_CAP_MAXIMIZABLE        (1u << 2)
#define WL_WIN_CAP_CLOSABLE           (1u << 3)
#define WL_WIN_CAP_ALL                (WL_WIN_CAP_RESIZABLE | WL_WIN_CAP_MINIMIZABLE | \
                                       WL_WIN_CAP_MAXIMIZABLE | WL_WIN_CAP_CLOSABLE)

/* zwlr_layer_shell_v1 / zwlr_layer_surface_v1 (events sent on WL_GLOBAL_LAYER_SHELL) */
#define ZWLR_LAYER_SHELL_GET_SURFACE          0u
#define ZWLR_LAYER_SURFACE_SET_SIZE           0u
#define ZWLR_LAYER_SURFACE_SET_ANCHOR         1u
#define ZWLR_LAYER_SURFACE_SET_EXCLUSIVE_ZONE 2u
#define ZWLR_LAYER_SURFACE_ACK_CONFIGURE      6u
#define ZWLR_LAYER_SURFACE_DESTROY            7u
#define ZWLR_LAYER_SURFACE_EVT_CONFIGURE      0u
#define ZWLR_LAYER_SURFACE_EVT_CLOSED         1u

/* Layer & anchor bitmasks (matching wlr-layer-shell-unstable-v1) */
#define ZWLR_LAYER_BACKGROUND 0u
#define ZWLR_LAYER_BOTTOM     1u
#define ZWLR_LAYER_TOP        2u
#define ZWLR_LAYER_OVERLAY    3u

#define ZWLR_ANCHOR_TOP       1u
#define ZWLR_ANCHOR_BOTTOM    2u
#define ZWLR_ANCHOR_LEFT      4u
#define ZWLR_ANCHOR_RIGHT     8u

/* wl_shm pixel formats */
#define WL_SHM_FORMAT_ARGB8888 0u
#define WL_SHM_FORMAT_XRGB8888 1u

/* Wire transport helpers over AF_UNIX + SCM_RIGHTS */
int wl_wire_send(int fd, uint32_t obj_id, uint16_t opcode,
                 const void* payload, uint16_t payload_len, int opt_fd);
int wl_wire_recv(int fd, wl_wire_hdr_t* out_hdr,
                 void* payload_buf, uint16_t max_payload, int* out_fd, bool nonblock);

/* Wayland string packing (uint32 len including NUL + NUL-terminated bytes padded to 4) */
size_t wl_wire_pack_str(void* dst, size_t cap, const char* str);
size_t wl_wire_unpack_str(const void* src, size_t len, char* out, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* WAYLAND_WIRE_H_ */
