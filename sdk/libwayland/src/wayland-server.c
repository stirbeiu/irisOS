/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libwayland/src/wayland-server.c
 * Purpose: Minimal Wayland server for displayd over POSIX AF_UNIX + SCM_RIGHTS + mmap.
 *          Features reference-counted SHM pools/buffers (zero FD/VMAR leaks and
 *          zero use-after-unmap on resize), xdg_wm_base ping/pong, and Zircon
 *          port wakeup arming.
 *
 * Licensing: MIT License. Permissive Zone 1 SDK library.
 */

#include <wayland-server.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <zircon/types.h>
#include <zircon/syscalls.h>
#include <zircon/syscalls/port.h>

extern zx_handle_t iris_fd_get_handle(int fd) __attribute__((weak));

typedef struct wl_srv_pool {
    uint32_t id;
    int      fd;
    void*    mapped;
    uint32_t size;
    uint32_t refcount;         /* 1 if !client_destroyed, +1 per live buffer, +1 per pinned surface */
    bool     client_destroyed;
} wl_srv_pool_t;

typedef struct wl_srv_buffer {
    uint32_t id;
    uint32_t pool_id;
    uint32_t offset;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
} wl_srv_buffer_t;

typedef struct wl_srv_surface {
    uint32_t id;
    uint32_t attached_buf;
    uint32_t pinned_pool_id;   /* Pool currently referenced by displayd's pixman_image_t */
    int32_t  dmg_x, dmg_y, dmg_w, dmg_h;
    bool     has_damage;
    bool     is_layer;
    uint32_t layer;
    uint32_t anchor;
    int32_t  exclusive_zone;
    uint32_t win_caps;
    char     app_id[32];
    char     title[64];
} wl_srv_surface_t;

typedef struct wl_srv_client {
    int               fd;
    bool              port_armed;
    uint32_t          registry_id;
    uint32_t          comp_id;
    uint32_t          shm_id;
    uint32_t          xdg_id;
    uint32_t          layer_shell_id;

    wl_srv_pool_t*    pools;
    size_t            num_pools, cap_pools;
    wl_srv_buffer_t*  buffers;
    size_t            num_buffers, cap_buffers;
    wl_srv_surface_t* surfaces;
    size_t            num_surfaces, cap_surfaces;
} wl_srv_client_t;

struct wl_server {
    int                   listen_fd;
    bool                  listen_armed;
    char                  socket_path[108];
    uint32_t              output_w;
    uint32_t              output_h;
    wl_server_callbacks_t cb;
    void*                 user;
    wl_srv_client_t*      clients;
    size_t                num_clients;
    size_t                cap_clients;
};

static wl_srv_pool_t* find_pool(wl_srv_client_t* c, uint32_t id) {
    if (id == 0) return NULL;
    for (size_t i = 0; i < c->num_pools; ++i) {
        if (c->pools[i].id == id) return &c->pools[i];
    }
    return NULL;
}

static wl_srv_buffer_t* find_buffer(wl_srv_client_t* c, uint32_t id) {
    if (id == 0) return NULL;
    for (size_t i = 0; i < c->num_buffers; ++i) {
        if (c->buffers[i].id == id) return &c->buffers[i];
    }
    return NULL;
}

static wl_srv_surface_t* find_surface(wl_srv_client_t* c, uint32_t id) {
    if (id == 0) return NULL;
    for (size_t i = 0; i < c->num_surfaces; ++i) {
        if (c->surfaces[i].id == id) return &c->surfaces[i];
    }
    return NULL;
}

static void pool_unref(wl_srv_client_t* c, uint32_t pool_id) {
    if (pool_id == 0) return;
    for (size_t i = 0; i < c->num_pools; ++i) {
        if (c->pools[i].id == pool_id) {
            if (c->pools[i].refcount > 0) c->pools[i].refcount--;
            if (c->pools[i].refcount == 0) {
                if (c->pools[i].mapped && c->pools[i].size > 0) {
                    munmap(c->pools[i].mapped, c->pools[i].size);
                }
                if (c->pools[i].fd >= 0) close(c->pools[i].fd);
                c->pools[i] = c->pools[c->num_pools - 1];
                c->num_pools--;
            }
            return;
        }
    }
}

static void client_cleanup(wl_server_t* srv, wl_srv_client_t* c) {
    /* Notify displayd FIRST so it unrefs all pixman_image_t wrapping pool->mapped */
    if (srv->cb.on_client_disconnect) {
        srv->cb.on_client_disconnect(srv->user, c->fd);
    }
    for (size_t i = 0; i < c->num_pools; ++i) {
        if (c->pools[i].mapped && c->pools[i].size > 0) {
            munmap(c->pools[i].mapped, c->pools[i].size);
        }
        if (c->pools[i].fd >= 0) close(c->pools[i].fd);
    }
    free(c->pools);
    free(c->buffers);
    free(c->surfaces);
    if (c->fd >= 0) close(c->fd);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

wl_server_t* wl_server_create(uint32_t output_w, uint32_t output_h,
                              const wl_server_callbacks_t* cb, void* user) {
    wl_server_t* srv = (wl_server_t*)calloc(1, sizeof(wl_server_t));
    if (!srv) return NULL;
    srv->listen_fd = -1;
    srv->output_w  = output_w;
    srv->output_h  = output_h;
    if (cb) srv->cb = *cb;
    srv->user = user;
    return srv;
}

int wl_server_add_socket(wl_server_t* srv, const char* socket_name) {
    if (!srv) return -1;
    const char* name = (socket_name && socket_name[0]) ? socket_name : "wayland-0";
    snprintf(srv->socket_path, sizeof(srv->socket_path), "/tmp/%s", name);
    unlink(srv->socket_path);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", srv->socket_path);

    if (bind(fd, (const struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(fd, 16) != 0) {
        close(fd);
        return -1;
    }
    srv->listen_fd = fd;
    return 0;
}

static void handle_client_msg(wl_server_t* srv, wl_srv_client_t* c,
                              const wl_wire_hdr_t* hdr, const uint8_t* payload,
                              uint16_t plen, int in_fd) {
    uint16_t op  = wl_wire_opcode(hdr);
    uint32_t oid = hdr->object_id;

    if (oid == WL_OBJ_DISPLAY) {
        if (op == WL_DISPLAY_SYNC && plen >= 4u) {
            uint32_t cb_id = 0;
            memcpy(&cb_id, payload, 4);
            uint32_t serial = 1u;
            wl_wire_send(c->fd, cb_id, WL_CALLBACK_EVT_DONE, &serial, sizeof(serial), -1);
        } else if (op == WL_DISPLAY_GET_REGISTRY && plen >= 4u) {
            memcpy(&c->registry_id, payload, 4);
            uint32_t mode_args[3] = { 1u, srv->output_w, srv->output_h };
            wl_wire_send(c->fd, WL_GLOBAL_OUTPUT, WL_OUTPUT_EVT_MODE, mode_args, sizeof(mode_args), -1);
        }
        if (in_fd >= 0) close(in_fd);
        return;
    }

    if (oid == c->registry_id && op == WL_REGISTRY_BIND && plen >= 8u) {
        uint32_t args[2];
        memcpy(args, payload, 8);
        if (args[0] == WL_GLOBAL_COMPOSITOR)  c->comp_id        = args[1];
        if (args[0] == WL_GLOBAL_SHM)         c->shm_id         = args[1];
        if (args[0] == WL_GLOBAL_XDG_WM_BASE) c->xdg_id         = args[1];
        if (args[0] == WL_GLOBAL_LAYER_SHELL) c->layer_shell_id = args[1];
        if (in_fd >= 0) close(in_fd);
        return;
    }

    if (c->comp_id != 0u && oid == c->comp_id) {
        if (op == WL_COMPOSITOR_ACTIVATE_APP && plen >= 1u) {
            char name[64];
            size_t n = (plen < sizeof(name) - 1u) ? plen : (sizeof(name) - 1u);
            memcpy(name, payload, n);
            name[n] = '\0';
            if (srv->cb.on_activate_app) {
                srv->cb.on_activate_app(srv->user, c->fd, name);
            }
        } else if (op == WL_COMPOSITOR_ACTIVATE_WINDOW && plen >= 8u) {
            uint32_t args[2];
            memcpy(args, payload, 8);
            if (srv->cb.on_activate_window) {
                srv->cb.on_activate_window(srv->user, c->fd, args[0], args[1]);
            }
        } else if (op == WL_COMPOSITOR_LIST_WINDOWS) {
            if (srv->cb.on_list_windows) {
                srv->cb.on_list_windows(srv->user, c->fd);
            }
        } else if (op == WL_COMPOSITOR_CREATE_SURFACE && plen >= 4u) {
            uint32_t sid = 0;
            memcpy(&sid, payload, 4);
            if (sid != 0u) {
                if (c->num_surfaces >= c->cap_surfaces) {
                    size_t nc = (c->cap_surfaces == 0) ? 4u : c->cap_surfaces * 2u;
                    wl_srv_surface_t* grown = (wl_srv_surface_t*)realloc(c->surfaces, nc * sizeof(wl_srv_surface_t));
                    if (grown) { c->surfaces = grown; c->cap_surfaces = nc; }
                }
                if (c->num_surfaces < c->cap_surfaces) {
                    wl_srv_surface_t* s = &c->surfaces[c->num_surfaces++];
                    memset(s, 0, sizeof(*s));
                    s->id = sid;
                }
            }
        }
        if (in_fd >= 0) close(in_fd);
        return;
    }

    if (c->shm_id != 0u && oid == c->shm_id && op == WL_SHM_CREATE_POOL && plen >= 8u && in_fd >= 0) {
        uint32_t args[2];
        memcpy(args, payload, 8);
        if (args[0] == 0u || args[1] == 0u) {
            close(in_fd);
            return;
        }
        void* mapped = mmap(NULL, args[1], PROT_READ | PROT_WRITE, MAP_SHARED, in_fd, 0);
        if (mapped == MAP_FAILED) {
            close(in_fd);
            return;
        }
        if (c->num_pools >= c->cap_pools) {
            size_t nc = (c->cap_pools == 0) ? 4u : c->cap_pools * 2u;
            wl_srv_pool_t* grown = (wl_srv_pool_t*)realloc(c->pools, nc * sizeof(wl_srv_pool_t));
            if (grown) { c->pools = grown; c->cap_pools = nc; }
        }
        if (c->num_pools < c->cap_pools) {
            wl_srv_pool_t* p = &c->pools[c->num_pools++];
            p->id               = args[0];
            p->fd               = in_fd;
            p->mapped           = mapped;
            p->size             = args[1];
            p->refcount         = 1u;
            p->client_destroyed = false;
        } else {
            munmap(mapped, args[1]);
            close(in_fd);
        }
        return;
    }

    if (in_fd >= 0) close(in_fd);

    /* wl_shm_pool requests */
    wl_srv_pool_t* pool = find_pool(c, oid);
    if (pool) {
        if (op == WL_SHM_POOL_CREATE_BUFFER && plen >= 24u) {
            uint32_t args[6];
            memcpy(args, payload, 24);
            if (args[0] != 0u) {
                if (c->num_buffers >= c->cap_buffers) {
                    size_t nc = (c->cap_buffers == 0) ? 4u : c->cap_buffers * 2u;
                    wl_srv_buffer_t* grown = (wl_srv_buffer_t*)realloc(c->buffers, nc * sizeof(wl_srv_buffer_t));
                    if (grown) { c->buffers = grown; c->cap_buffers = nc; }
                }
                if (c->num_buffers < c->cap_buffers) {
                    wl_srv_buffer_t* b = &c->buffers[c->num_buffers++];
                    b->id      = args[0];
                    b->pool_id = pool->id;
                    b->offset  = args[1];
                    b->width   = args[2];
                    b->height  = args[3];
                    b->stride  = args[4];
                    b->format  = args[5];
                    pool->refcount++;
                }
            }
        } else if (op == WL_SHM_POOL_DESTROY) {
            if (!pool->client_destroyed) {
                pool->client_destroyed = true;
                pool_unref(c, pool->id);
            }
        } else if (op == WL_SHM_POOL_RESIZE && plen >= 4u) {
            uint32_t new_sz = 0;
            memcpy(&new_sz, payload, 4);
            if (new_sz > pool->size) {
                void* nm = mmap(NULL, new_sz, PROT_READ | PROT_WRITE, MAP_SHARED, pool->fd, 0);
                if (nm != MAP_FAILED) {
                    munmap(pool->mapped, pool->size);
                    pool->mapped = nm;
                    pool->size   = new_sz;
                }
            }
        }
        return;
    }

    /* wl_buffer requests */
    for (size_t bi = 0; bi < c->num_buffers; ++bi) {
        if (c->buffers[bi].id == oid) {
            if (op == WL_BUFFER_DESTROY) {
                uint32_t pid = c->buffers[bi].pool_id;
                c->buffers[bi] = c->buffers[c->num_buffers - 1];
                c->num_buffers--;
                pool_unref(c, pid);
            }
            return;
        }
    }

    /* xdg_wm_base toplevel creation, capability declaration & ping/pong */
    if ((c->xdg_id != 0u && oid == c->xdg_id) || oid == WL_GLOBAL_XDG_WM_BASE) {
        if (op == XDG_WM_BASE_GET_XDG_SURFACE && plen >= 8u) {
            uint32_t args[2];
            memcpy(args, payload, 8);
            wl_srv_surface_t* s = find_surface(c, args[1]);
            if (s) {
                s->is_layer = false;
                if (s->win_caps == 0u) s->win_caps = WL_WIN_CAP_ALL;
                wl_wire_unpack_str(payload + 8, plen - 8u, s->title, sizeof(s->title));
            }
            return;
        }
        if (op == XDG_TOPLEVEL_SET_CAPS && plen >= 8u) {
            uint32_t args[2];
            memcpy(args, payload, 8);
            wl_srv_surface_t* s = find_surface(c, args[0]);
            if (s) s->win_caps = args[1];
            return;
        }
        if (op == XDG_TOPLEVEL_SET_APP_ID && plen >= 8u) {
            uint32_t sid = 0;
            memcpy(&sid, payload, 4);
            wl_srv_surface_t* s = find_surface(c, sid);
            if (s) wl_wire_unpack_str(payload + 4, plen - 4u, s->app_id, sizeof(s->app_id));
            return;
        }
        if (op == XDG_WM_BASE_PONG && plen >= 4u) {
            uint32_t serial = 0;
            memcpy(&serial, payload, 4);
            if (srv->cb.on_client_pong) {
                srv->cb.on_client_pong(srv->user, c->fd, serial);
            }
            return;
        }
    }

    /* zwlr_layer_shell_v1 surface creation */
    if (c->layer_shell_id != 0u && oid == c->layer_shell_id &&
        op == ZWLR_LAYER_SHELL_GET_SURFACE && plen >= 28u) {
        uint32_t args[7];
        memcpy(args, payload, 28);
        wl_srv_surface_t* s = find_surface(c, args[1]);
        if (s) {
            s->is_layer       = true;
            s->layer          = args[2];
            s->anchor         = args[3];
            s->exclusive_zone = (int32_t)args[6];
            wl_wire_unpack_str(payload + 28, plen - 28u, s->title, sizeof(s->title));
            uint32_t cw = (args[4] > 0) ? args[4] : srv->output_w;
            uint32_t ch = (args[5] > 0) ? args[5] : srv->output_h;
            uint32_t cfg[4] = { s->id, 1u, cw, ch };
            wl_wire_send(c->fd, WL_GLOBAL_LAYER_SHELL, ZWLR_LAYER_SURFACE_EVT_CONFIGURE, cfg, sizeof(cfg), -1);
        }
        return;
    }

    /* wl_surface requests */
    for (size_t si = 0; si < c->num_surfaces; ++si) {
        if (c->surfaces[si].id != oid) continue;
        wl_srv_surface_t* surf = &c->surfaces[si];
        if (op == WL_SURFACE_ATTACH && plen >= 4u) {
            memcpy(&surf->attached_buf, payload, 4);
        } else if (op == WL_SURFACE_DAMAGE && plen >= 16u) {
            int32_t d[4];
            memcpy(d, payload, 16);
            if (surf->has_damage) {
                int32_t x0 = (d[0] < surf->dmg_x) ? d[0] : surf->dmg_x;
                int32_t y0 = (d[1] < surf->dmg_y) ? d[1] : surf->dmg_y;
                int32_t x1 = (d[0] + d[2] > surf->dmg_x + surf->dmg_w) ? (d[0] + d[2]) : (surf->dmg_x + surf->dmg_w);
                int32_t y1 = (d[1] + d[3] > surf->dmg_y + surf->dmg_h) ? (d[1] + d[3]) : (surf->dmg_y + surf->dmg_h);
                surf->dmg_x = x0; surf->dmg_y = y0;
                surf->dmg_w = x1 - x0; surf->dmg_h = y1 - y0;
            } else {
                surf->dmg_x = d[0]; surf->dmg_y = d[1];
                surf->dmg_w = d[2]; surf->dmg_h = d[3];
                surf->has_damage = true;
            }
        } else if (op == WL_SURFACE_COMMIT) {
            wl_srv_buffer_t* b = find_buffer(c, surf->attached_buf);
            wl_srv_pool_t* bp  = b ? find_pool(c, b->pool_id) : NULL;
            if (b && bp && bp->mapped && srv->cb.on_surface_commit &&
                b->width > 0u && b->height > 0u && b->stride >= b->width * 4u) {
                uint64_t end_off = (uint64_t)b->offset + (uint64_t)b->height * (uint64_t)b->stride;
                if (end_off <= (uint64_t)bp->size) {
                    /* Pin new pool BEFORE callback and release old pinned pool AFTER callback
                     * so displayd's pixman_image_t always points to a valid mapping. */
                    uint32_t new_pool_id = bp->id;
                    uint32_t old_pool_id = surf->pinned_pool_id;
                    bp->refcount++;
                    surf->pinned_pool_id = new_pool_id;

                    wl_srv_surface_info_t info;
                    memset(&info, 0, sizeof(info));
                    info.client_fd        = c->fd;
                    info.surface_id       = surf->id;
                    info.width            = b->width;
                    info.height           = b->height;
                    info.stride           = b->stride;
                    info.format           = b->format;
                    info.pixels           = (uint32_t*)((uint8_t*)bp->mapped + b->offset);
                    info.is_layer_surface = surf->is_layer;
                    info.layer            = surf->layer;
                    info.anchor           = surf->anchor;
                    info.exclusive_zone   = surf->exclusive_zone;
                    info.win_caps         = (surf->win_caps != 0u) ? surf->win_caps : WL_WIN_CAP_ALL;
                    snprintf(info.app_id, sizeof(info.app_id), "%s", surf->app_id);
                    snprintf(info.title,  sizeof(info.title),  "%s", surf->title);

                    int32_t dx = surf->has_damage ? surf->dmg_x : 0;
                    int32_t dy = surf->has_damage ? surf->dmg_y : 0;
                    int32_t dw = surf->has_damage ? surf->dmg_w : (int32_t)b->width;
                    int32_t dh = surf->has_damage ? surf->dmg_h : (int32_t)b->height;
                    surf->has_damage = false;

                    srv->cb.on_surface_commit(srv->user, &info, dx, dy, dw, dh);
                    if (old_pool_id != 0u) {
                        pool_unref(c, old_pool_id);
                    }
                }
            }
        } else if (op == WL_SURFACE_SET_CURSOR && plen >= 4u) {
            uint32_t shape = 0;
            memcpy(&shape, payload, 4);
            if (srv->cb.on_cursor_change) {
                srv->cb.on_cursor_change(srv->user, c->fd, surf->id, shape);
            }
        } else if (op == WL_SURFACE_DESTROY) {
            uint32_t sid = surf->id;
            uint32_t old_pool_id = surf->pinned_pool_id;
            if (srv->cb.on_surface_destroy) {
                srv->cb.on_surface_destroy(srv->user, c->fd, sid);
            }
            c->surfaces[si] = c->surfaces[c->num_surfaces - 1];
            c->num_surfaces--;
            if (old_pool_id != 0u) {
                pool_unref(c, old_pool_id);
            }
        }
        return;
    }
}

void wl_server_poll_nonblock(wl_server_t* srv) {
    if (!srv || srv->listen_fd < 0) return;

    /* 1. Accept any pending Wayland client connections */
    for (;;) {
        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) break;
        if (srv->num_clients >= srv->cap_clients) {
            size_t nc = (srv->cap_clients == 0) ? 8u : srv->cap_clients * 2u;
            wl_srv_client_t* grown = (wl_srv_client_t*)realloc(srv->clients, nc * sizeof(wl_srv_client_t));
            if (!grown) { close(cfd); break; }
            srv->clients = grown;
            srv->cap_clients = nc;
        }
        wl_srv_client_t* c = &srv->clients[srv->num_clients++];
        memset(c, 0, sizeof(*c));
        c->fd = cfd;
    }

    /* 2. Drain non-blocking messages from all connected Wayland clients */
    for (size_t i = 0; i < srv->num_clients; ) {
        wl_srv_client_t* c = &srv->clients[i];
        bool disconnected = false;
        for (;;) {
            wl_wire_hdr_t hdr;
            uint8_t payload[WL_WIRE_MAX_PAYLOAD];
            int in_fd = -1;
            int rc = wl_wire_recv(c->fd, &hdr, payload, sizeof(payload), &in_fd, true);
            if (rc == 0) break;
            if (rc < 0) {
                if (in_fd >= 0) close(in_fd);
                disconnected = true;
                break;
            }
            uint16_t sz = wl_wire_size(&hdr);
            uint16_t plen = (sz >= sizeof(wl_wire_hdr_t)) ? (uint16_t)(sz - sizeof(wl_wire_hdr_t)) : 0u;
            if (plen > sizeof(payload)) plen = sizeof(payload);
            handle_client_msg(srv, c, &hdr, payload, plen, in_fd);
        }
        if (disconnected) {
            client_cleanup(srv, c);
            srv->clients[i] = srv->clients[srv->num_clients - 1];
            srv->num_clients--;
        } else {
            ++i;
        }
    }
}

void wl_server_arm_port(wl_server_t* srv, uint32_t port_handle, uint64_t key_base) {
    if (!srv || port_handle == ZX_HANDLE_INVALID || iris_fd_get_handle == NULL) return;
    if (srv->listen_fd >= 0 && !srv->listen_armed) {
        zx_handle_t lh = iris_fd_get_handle(srv->listen_fd);
        if (lh != ZX_HANDLE_INVALID) {
            if (zx_object_wait_async(lh, (zx_handle_t)port_handle, key_base,
                                     ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                                     ZX_WAIT_ASYNC_ONCE) == ZX_OK) {
                srv->listen_armed = true;
            }
        }
    }
    for (size_t i = 0; i < srv->num_clients; ++i) {
        if (srv->clients[i].fd >= 0 && !srv->clients[i].port_armed) {
            zx_handle_t ch = iris_fd_get_handle(srv->clients[i].fd);
            if (ch != ZX_HANDLE_INVALID) {
                uint64_t ckey = key_base + 1ULL + (uint64_t)(uint32_t)srv->clients[i].fd;
                if (zx_object_wait_async(ch, (zx_handle_t)port_handle, ckey,
                                         ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                                         ZX_WAIT_ASYNC_ONCE) == ZX_OK) {
                    srv->clients[i].port_armed = true;
                }
            }
        }
    }
}

bool wl_server_notify_port_key(wl_server_t* srv, uint64_t pkt_key, uint64_t key_base) {
    if (!srv || pkt_key < key_base) return false;
    if (pkt_key == key_base) {
        srv->listen_armed = false;
        return true;
    }
    int fd = (int)(uint32_t)(pkt_key - key_base - 1ULL);
    for (size_t i = 0; i < srv->num_clients; ++i) {
        if (srv->clients[i].fd == fd) {
            srv->clients[i].port_armed = false;
            break;
        }
    }
    return true;
}

void wl_server_destroy(wl_server_t* srv) {
    if (!srv) return;
    for (size_t i = 0; i < srv->num_clients; ++i) {
        client_cleanup(srv, &srv->clients[i]);
    }
    free(srv->clients);
    if (srv->listen_fd >= 0) close(srv->listen_fd);
    if (srv->socket_path[0] != '\0') unlink(srv->socket_path);
    free(srv);
}

void wl_server_send_pointer_motion(wl_server_t* srv, int client_fd, uint32_t surface_id,
                                   int32_t local_x, int32_t local_y) {
    (void)srv;
    int32_t args[3] = { (int32_t)surface_id, local_x, local_y };
    wl_wire_send(client_fd, WL_GLOBAL_SEAT, WL_POINTER_EVT_MOTION, args, sizeof(args), -1);
}

void wl_server_send_pointer_leave(wl_server_t* srv, int client_fd, uint32_t surface_id) {
    (void)srv;
    wl_wire_send(client_fd, WL_GLOBAL_SEAT, WL_POINTER_EVT_LEAVE, &surface_id, sizeof(surface_id), -1);
}

void wl_server_send_pointer_button(wl_server_t* srv, int client_fd, uint32_t surface_id,
                                   uint32_t button, uint32_t state,
                                   int32_t local_x, int32_t local_y) {
    (void)srv;
    int32_t args[5] = { (int32_t)surface_id, (int32_t)button, (int32_t)state, local_x, local_y };
    wl_wire_send(client_fd, WL_GLOBAL_SEAT, WL_POINTER_EVT_BUTTON, args, sizeof(args), -1);
}

void wl_server_send_keyboard_key(wl_server_t* srv, int client_fd, uint32_t surface_id,
                                 uint32_t keycode, uint32_t state,
                                 uint32_t mods, uint32_t utf8_ch) {
    (void)srv;
    uint32_t args[5] = { surface_id, keycode, state, mods, utf8_ch };
    wl_wire_send(client_fd, WL_GLOBAL_SEAT, WL_KEYBOARD_EVT_KEY, args, sizeof(args), -1);
}

void wl_server_send_toplevel_close(wl_server_t* srv, int client_fd, uint32_t surface_id) {
    (void)srv;
    wl_wire_send(client_fd, WL_GLOBAL_XDG_WM_BASE, XDG_TOPLEVEL_EVT_CLOSE, &surface_id, sizeof(surface_id), -1);
}

void wl_server_send_surface_configure(wl_server_t* srv, int client_fd, uint32_t surface_id,
                                      uint32_t width, uint32_t height) {
    (void)srv;
    static uint32_t s_serial = 10u;
    uint32_t args[4] = { surface_id, ++s_serial, width, height };
    wl_wire_send(client_fd, WL_GLOBAL_XDG_WM_BASE, XDG_SURFACE_EVT_CONFIGURE, args, sizeof(args), -1);
}

void wl_server_send_ping(wl_server_t* srv, int client_fd, uint32_t serial) {
    (void)srv;
    wl_wire_send(client_fd, WL_GLOBAL_XDG_WM_BASE, XDG_WM_BASE_EVT_PING, &serial, sizeof(serial), -1);
}

void wl_server_send_window_list(wl_server_t* srv, int client_fd,
                                const wl_win_summary_t* windows, uint32_t count) {
    (void)srv;
    if (count > 24u) count = 24u;
    uint8_t buf[4 + 24 * sizeof(wl_win_summary_t)];
    memcpy(buf, &count, 4);
    if (count > 0 && windows) {
        memcpy(buf + 4, windows, count * sizeof(wl_win_summary_t));
    }
    wl_wire_send(client_fd, WL_GLOBAL_COMPOSITOR, WL_COMPOSITOR_EVT_WINDOW_LIST,
                 buf, (uint16_t)(4u + count * sizeof(wl_win_summary_t)), -1);
}

void wl_server_close_client(wl_server_t* srv, int client_fd) {
    if (!srv || client_fd < 0) return;
    for (size_t i = 0; i < srv->num_clients; ++i) {
        if (srv->clients[i].fd == client_fd) {
            client_cleanup(srv, &srv->clients[i]);
            srv->clients[i] = srv->clients[srv->num_clients - 1];
            srv->num_clients--;
            return;
        }
    }
}
