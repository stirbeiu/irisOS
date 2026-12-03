/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libwayland/src/wayland-client.c
 * Purpose: Wayland client library over POSIX AF_UNIX + SCM_RIGHTS.
 *
 * Licensing: MIT License. Permissive Zone 1 SDK library.
 */

#include <wayland-client.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

struct wl_display {
    int                   fd;
    uint32_t              next_id;
    uint32_t              registry_id;
    uint32_t              xdg_id;
    wl_client_callbacks_t cb;
    void*                 user;
    bool                  sync_done;
    uint32_t              sync_cb_id;
};

wl_display_t* wl_display_connect(const char* name) {
    const char* sock_name = (name && name[0] != '\0') ? name : "wayland-0";
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return NULL;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (sock_name[0] == '/') {
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_name);
    } else {
        snprintf(addr.sun_path, sizeof(addr.sun_path), "/tmp/%s", sock_name);
    }

    if (connect(fd, (const struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(fd);
        return NULL;
    }

    wl_display_t* dpy = (wl_display_t*)calloc(1, sizeof(wl_display_t));
    if (!dpy) {
        close(fd);
        return NULL;
    }
    dpy->fd      = fd;
    dpy->next_id = 2u;

    /* Automatically request wl_registry on object 2 */
    dpy->registry_id = wl_display_alloc_id(dpy);
    wl_wire_send(dpy->fd, WL_OBJ_DISPLAY, WL_DISPLAY_GET_REGISTRY,
                 &dpy->registry_id, sizeof(dpy->registry_id), -1);
    return dpy;
}

void wl_display_disconnect(wl_display_t* dpy) {
    if (!dpy) return;
    if (dpy->fd >= 0) close(dpy->fd);
    free(dpy);
}

int wl_display_get_fd(const wl_display_t* dpy) {
    return dpy ? dpy->fd : -1;
}

void wl_display_set_callbacks(wl_display_t* dpy, const wl_client_callbacks_t* cb, void* user) {
    if (!dpy) return;
    if (cb) dpy->cb = *cb;
    else memset(&dpy->cb, 0, sizeof(dpy->cb));
    dpy->user = user;
}

uint32_t wl_display_alloc_id(wl_display_t* dpy) {
    if (!dpy) return 0;
    return dpy->next_id++;
}

static void dispatch_one_event(wl_display_t* dpy, const wl_wire_hdr_t* hdr,
                               const uint8_t* payload, uint16_t plen) {
    uint16_t op  = wl_wire_opcode(hdr);
    uint32_t oid = hdr->object_id;

    if (dpy->sync_cb_id != 0u && oid == dpy->sync_cb_id && op == WL_CALLBACK_EVT_DONE) {
        dpy->sync_done = true;
        return;
    }

    if (oid == WL_GLOBAL_OUTPUT) {
        if (op == WL_OUTPUT_EVT_MODE && plen >= 12u) {
            uint32_t args[3];
            memcpy(args, payload, sizeof(args));
            if (dpy->cb.on_output_mode) dpy->cb.on_output_mode(dpy->user, args[1], args[2]);
        }
        return;
    }

    if (oid == WL_GLOBAL_SEAT) {
        if (op == WL_POINTER_EVT_LEAVE && plen >= 4u) {
            uint32_t sid = 0;
            memcpy(&sid, payload, 4);
            if (dpy->cb.on_pointer_leave) {
                dpy->cb.on_pointer_leave(dpy->user, sid);
            } else if (dpy->cb.on_pointer_motion) {
                dpy->cb.on_pointer_motion(dpy->user, sid, -1, -1);
            }
        } else if (op == WL_POINTER_EVT_MOTION && plen >= 12u) {
            int32_t args[3];
            memcpy(args, payload, sizeof(args));
            if (dpy->cb.on_pointer_motion) {
                dpy->cb.on_pointer_motion(dpy->user, (uint32_t)args[0], args[1], args[2]);
            }
        } else if (op == WL_POINTER_EVT_BUTTON && plen >= 20u) {
            int32_t args[5];
            memcpy(args, payload, sizeof(args));
            if (dpy->cb.on_pointer_button) {
                dpy->cb.on_pointer_button(dpy->user, (uint32_t)args[0], (uint32_t)args[1],
                                          (uint32_t)args[2], args[3], args[4]);
            }
        } else if (op == WL_KEYBOARD_EVT_KEY && plen >= 20u) {
            uint32_t args[5];
            memcpy(args, payload, sizeof(args));
            if (dpy->cb.on_keyboard_key) {
                dpy->cb.on_keyboard_key(dpy->user, args[0], args[1], args[2], args[3], args[4]);
            }
        }
        return;
    }

    if (oid == WL_GLOBAL_XDG_WM_BASE) {
        if (op == XDG_SURFACE_EVT_CONFIGURE && plen >= 16u) {
            uint32_t args[4];
            memcpy(args, payload, sizeof(args));
            if (dpy->cb.on_surface_configure) {
                dpy->cb.on_surface_configure(dpy->user, args[0], args[1], args[2], args[3]);
            }
        } else if (op == XDG_TOPLEVEL_EVT_CLOSE && plen >= 4u) {
            uint32_t sid = 0;
            memcpy(&sid, payload, 4);
            if (dpy->cb.on_toplevel_close) dpy->cb.on_toplevel_close(dpy->user, sid);
        } else if (op == XDG_WM_BASE_EVT_PING && plen >= 4u) {
            uint32_t serial = 0;
            memcpy(&serial, payload, 4);
            uint32_t target = dpy->xdg_id ? dpy->xdg_id : WL_GLOBAL_XDG_WM_BASE;
            wl_wire_send(dpy->fd, target, XDG_WM_BASE_PONG, &serial, sizeof(serial), -1);
        }
        return;
    }

    if (oid == WL_GLOBAL_LAYER_SHELL) {
        if (op == ZWLR_LAYER_SURFACE_EVT_CONFIGURE && plen >= 16u) {
            uint32_t args[4];
            memcpy(args, payload, sizeof(args));
            if (dpy->cb.on_surface_configure) {
                dpy->cb.on_surface_configure(dpy->user, args[0], args[1], args[2], args[3]);
            }
        }
        return;
    }

    if (oid == WL_GLOBAL_COMPOSITOR) {
        if (op == WL_COMPOSITOR_EVT_WINDOW_LIST && plen >= 4u) {
            uint32_t count = 0;
            memcpy(&count, payload, 4);
            uint32_t max_entries = (uint32_t)((plen - 4u) / sizeof(wl_win_summary_t));
            if (count > max_entries) count = max_entries;
            if (dpy->cb.on_window_list) {
                wl_win_summary_t list[24];
                if (count > 24u) count = 24u;
                if (count > 0) {
                    memcpy(list, payload + 4, count * sizeof(wl_win_summary_t));
                }
                dpy->cb.on_window_list(dpy->user, list, count);
            }
        }
        return;
    }
}

int wl_display_dispatch_nonblock(wl_display_t* dpy) {
    if (!dpy || dpy->fd < 0) return -1;
    int count = 0;
    for (;;) {
        wl_wire_hdr_t hdr;
        uint8_t payload[WL_WIRE_MAX_PAYLOAD];
        int rfd = -1;
        int rc = wl_wire_recv(dpy->fd, &hdr, payload, sizeof(payload), &rfd, true);
        if (rfd >= 0) close(rfd);
        if (rc == 0) break;
        if (rc < 0) return -1;
        uint16_t sz = wl_wire_size(&hdr);
        uint16_t plen = (sz >= sizeof(wl_wire_hdr_t)) ? (uint16_t)(sz - sizeof(wl_wire_hdr_t)) : 0u;
        if (plen > sizeof(payload)) plen = sizeof(payload);
        dispatch_one_event(dpy, &hdr, payload, plen);
        count++;
    }
    return count;
}

int wl_display_dispatch(wl_display_t* dpy) {
    if (!dpy || dpy->fd < 0) return -1;
    wl_wire_hdr_t hdr;
    uint8_t payload[WL_WIRE_MAX_PAYLOAD];
    int rfd = -1;
    int rc = wl_wire_recv(dpy->fd, &hdr, payload, sizeof(payload), &rfd, false);
    if (rfd >= 0) close(rfd);
    if (rc <= 0) return -1;
    uint16_t sz = wl_wire_size(&hdr);
    uint16_t plen = (sz >= sizeof(wl_wire_hdr_t)) ? (uint16_t)(sz - sizeof(wl_wire_hdr_t)) : 0u;
    if (plen > sizeof(payload)) plen = sizeof(payload);
    dispatch_one_event(dpy, &hdr, payload, plen);
    return 1;
}

int wl_display_roundtrip(wl_display_t* dpy) {
    if (!dpy || dpy->fd < 0) return -1;
    uint32_t prev_cb = dpy->sync_cb_id;
    bool prev_done   = dpy->sync_done;

    dpy->sync_done  = false;
    dpy->sync_cb_id = wl_display_alloc_id(dpy);
    if (wl_wire_send(dpy->fd, WL_OBJ_DISPLAY, WL_DISPLAY_SYNC,
                     &dpy->sync_cb_id, sizeof(dpy->sync_cb_id), -1) != 0) {
        dpy->sync_cb_id = prev_cb;
        dpy->sync_done  = prev_done;
        return -1;
    }
    int ret = 0;
    while (!dpy->sync_done) {
        if (wl_display_dispatch(dpy) < 0) {
            ret = -1;
            break;
        }
    }
    dpy->sync_cb_id = prev_cb;
    dpy->sync_done  = prev_done;
    return ret;
}

uint32_t wl_display_bind_global(wl_display_t* dpy, uint32_t global_name) {
    if (!dpy) return 0;
    uint32_t new_id = wl_display_alloc_id(dpy);
    uint32_t args[2] = { global_name, new_id };
    if (global_name == WL_GLOBAL_XDG_WM_BASE) {
        dpy->xdg_id = new_id;
    }
    wl_wire_send(dpy->fd, dpy->registry_id, WL_REGISTRY_BIND, args, sizeof(args), -1);
    return new_id;
}

uint32_t wl_compositor_create_surface(wl_display_t* dpy, uint32_t comp_id) {
    uint32_t sid = wl_display_alloc_id(dpy);
    wl_wire_send(dpy->fd, comp_id, WL_COMPOSITOR_CREATE_SURFACE, &sid, sizeof(sid), -1);
    return sid;
}

void wl_compositor_activate_app(wl_display_t* dpy, uint32_t comp_id, const char* app_name) {
    if (!dpy || !app_name) return;
    char buf[64];
    memset(buf, 0, sizeof(buf));
    snprintf(buf, sizeof(buf), "%s", app_name);
    wl_wire_send(dpy->fd, comp_id, WL_COMPOSITOR_ACTIVATE_APP, buf, (uint16_t)(strlen(buf) + 1u), -1);
}

void wl_compositor_activate_window(wl_display_t* dpy, uint32_t comp_id, uint32_t window_id, uint32_t action) {
    if (!dpy || window_id == 0) return;
    uint32_t args[2] = { window_id, action };
    wl_wire_send(dpy->fd, comp_id, WL_COMPOSITOR_ACTIVATE_WINDOW, args, sizeof(args), -1);
}

void wl_compositor_list_windows(wl_display_t* dpy, uint32_t comp_id) {
    if (!dpy) return;
    wl_wire_send(dpy->fd, comp_id, WL_COMPOSITOR_LIST_WINDOWS, NULL, 0, -1);
}

uint32_t wl_shm_create_pool(wl_display_t* dpy, uint32_t shm_id, int shm_fd, uint32_t size) {
    uint32_t pid = wl_display_alloc_id(dpy);
    uint32_t args[2] = { pid, size };
    wl_wire_send(dpy->fd, shm_id, WL_SHM_CREATE_POOL, args, sizeof(args), shm_fd);
    return pid;
}

uint32_t wl_shm_pool_create_buffer(wl_display_t* dpy, uint32_t pool_id,
                                   uint32_t offset, uint32_t width, uint32_t height,
                                   uint32_t stride, uint32_t format) {
    uint32_t bid = wl_display_alloc_id(dpy);
    uint32_t args[6] = { bid, offset, width, height, stride, format };
    wl_wire_send(dpy->fd, pool_id, WL_SHM_POOL_CREATE_BUFFER, args, sizeof(args), -1);
    return bid;
}

void wl_shm_pool_destroy(wl_display_t* dpy, uint32_t pool_id) {
    wl_wire_send(dpy->fd, pool_id, WL_SHM_POOL_DESTROY, NULL, 0, -1);
}

void wl_buffer_destroy(wl_display_t* dpy, uint32_t buffer_id) {
    wl_wire_send(dpy->fd, buffer_id, WL_BUFFER_DESTROY, NULL, 0, -1);
}

void wl_surface_attach(wl_display_t* dpy, uint32_t surface_id, uint32_t buffer_id, int32_t x, int32_t y) {
    int32_t args[3] = { (int32_t)buffer_id, x, y };
    wl_wire_send(dpy->fd, surface_id, WL_SURFACE_ATTACH, args, sizeof(args), -1);
}

void wl_surface_damage(wl_display_t* dpy, uint32_t surface_id, int32_t x, int32_t y, int32_t w, int32_t h) {
    int32_t args[4] = { x, y, w, h };
    wl_wire_send(dpy->fd, surface_id, WL_SURFACE_DAMAGE, args, sizeof(args), -1);
}

void wl_surface_commit(wl_display_t* dpy, uint32_t surface_id) {
    wl_wire_send(dpy->fd, surface_id, WL_SURFACE_COMMIT, NULL, 0, -1);
}

void wl_surface_set_cursor(wl_display_t* dpy, uint32_t surface_id, uint32_t cursor_shape) {
    wl_wire_send(dpy->fd, surface_id, WL_SURFACE_SET_CURSOR, &cursor_shape, sizeof(cursor_shape), -1);
}

void wl_surface_destroy(wl_display_t* dpy, uint32_t surface_id) {
    wl_wire_send(dpy->fd, surface_id, WL_SURFACE_DESTROY, NULL, 0, -1);
}

uint32_t xdg_wm_base_create_toplevel(wl_display_t* dpy, uint32_t xdg_base_id,
                                     uint32_t surface_id, const char* title) {
    uint32_t xdg_surf_id = wl_display_alloc_id(dpy);
    uint8_t buf[160];
    uint32_t hdr_args[2] = { xdg_surf_id, surface_id };
    memcpy(buf, hdr_args, 8);
    size_t slen = wl_wire_pack_str(buf + 8, sizeof(buf) - 8, title ? title : "");
    wl_wire_send(dpy->fd, xdg_base_id, XDG_WM_BASE_GET_XDG_SURFACE, buf, (uint16_t)(8u + slen), -1);
    return xdg_surf_id;
}

void xdg_toplevel_set_caps(wl_display_t* dpy, uint32_t xdg_base_id,
                           uint32_t surface_id, uint32_t caps) {
    uint32_t args[2] = { surface_id, caps };
    wl_wire_send(dpy->fd, xdg_base_id, XDG_TOPLEVEL_SET_CAPS, args, sizeof(args), -1);
}

void xdg_toplevel_set_app_id(wl_display_t* dpy, uint32_t xdg_base_id,
                             uint32_t surface_id, const char* app_id) {
    if (!dpy || !app_id) return;
    uint8_t buf[96];
    memcpy(buf, &surface_id, 4);
    size_t slen = wl_wire_pack_str(buf + 4, sizeof(buf) - 4, app_id);
    wl_wire_send(dpy->fd, xdg_base_id, XDG_TOPLEVEL_SET_APP_ID, buf, (uint16_t)(4u + slen), -1);
}

uint32_t zwlr_layer_shell_create_surface(wl_display_t* dpy, uint32_t layer_shell_id,
                                         uint32_t surface_id, uint32_t layer,
                                         uint32_t anchor, uint32_t width, uint32_t height,
                                         int32_t exclusive_zone, const char* ns) {
    uint32_t lsid = wl_display_alloc_id(dpy);
    uint8_t buf[160];
    uint32_t args[7] = { lsid, surface_id, layer, anchor, width, height, (uint32_t)exclusive_zone };
    memcpy(buf, args, sizeof(args));
    size_t slen = wl_wire_pack_str(buf + sizeof(args), sizeof(buf) - sizeof(args), ns ? ns : "shell");
    wl_wire_send(dpy->fd, layer_shell_id, ZWLR_LAYER_SHELL_GET_SURFACE,
                 buf, (uint16_t)(sizeof(args) + slen), -1);
    return lsid;
}
