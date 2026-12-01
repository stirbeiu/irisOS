/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libiris_gui/src/gui.c
 * Purpose: Client windowing library implementation (VMO allocation, VMAR mapping,
 *          Pixman surface wrapping, and IRIS_PROTO_COMPOSITOR IPC).
 *
 * Licensing: MIT License. Permissive Zone 1 SDK library.
 */

#include <iris/gui.h>
#include <iris/ipc.h>
#include <iris/channel.h>
#include <iris/init.h>

#include <stdlib.h>
#include <string.h>
#include <zircon/syscalls.h>
#include <zircon/process.h>
#include <zircon/processargs.h>

#define GUI_PAGE_SIZE 4096ULL
#define GUI_PAGE_MASK (~(GUI_PAGE_SIZE - 1ULL))

#ifndef ZX_SEC
#define ZX_SEC(n) ((zx_duration_t)(n) * 1000000000ULL)
#endif

/* Weak reference to mlibc sysdeps compositor channel accessor if linked with mlibc */
__attribute__((weak)) zx_handle_t iris_get_compositor_channel(void);

static zx_handle_t g_comp_channel = ZX_HANDLE_INVALID;
static uint32_t    g_gui_txid     = 1000u;

void iris_gui_set_channel(zx_handle_t comp_channel) {
    g_comp_channel = comp_channel;
}

zx_handle_t iris_gui_get_channel(void) {
    if (g_comp_channel != ZX_HANDLE_INVALID) {
        return g_comp_channel;
    }
    if (iris_get_compositor_channel) {
        g_comp_channel = iris_get_compositor_channel();
        if (g_comp_channel != ZX_HANDLE_INVALID) {
            return g_comp_channel;
        }
    }
    g_comp_channel = zx_take_startup_handle(PA_HND(PA_USER0, 1));
    if (g_comp_channel == ZX_HANDLE_INVALID) {
        g_comp_channel = zx_take_startup_handle(PA_HND(PA_USER0, 0));
    }
    return g_comp_channel;
}

iris_window_t* iris_window_create_ex(const char *title, uint32_t width, uint32_t height,
                                     uint32_t flags, int32_t x, int32_t y) {
    if (width == 0 || height == 0 || width > 8192u || height > 8192u) {
        return NULL;
    }

    zx_handle_t comp_ch = iris_gui_get_channel();
    if (comp_ch == ZX_HANDLE_INVALID) {
        return NULL;
    }

    iris_window_t* win = (iris_window_t*)calloc(1, sizeof(iris_window_t));
    if (!win) {
        return NULL;
    }

    win->width           = width;
    win->height          = height;
    win->stride          = width * 4u;
    win->comp_channel    = comp_ch;
    win->event_channel   = ZX_HANDLE_INVALID;
    win->vmo             = ZX_HANDLE_INVALID;
    win->double_buffered = true;

    flags |= IRIS_WIN_FLAG_DOUBLE_BUFFERED;

    if (title) {
        size_t tlen = strlen(title);
        if (tlen >= sizeof(win->title)) {
            tlen = sizeof(win->title) - 1;
        }
        memcpy(win->title, title, tlen);
        win->title[tlen] = '\0';
    } else {
        memcpy(win->title, "irisOS Window", 14);
    }

    /* 1. Allocate page-aligned double-buffered Zircon VMO (2 * frame_size) */
    uint64_t raw_bytes = (uint64_t)win->stride * (uint64_t)height;
    win->frame_size = (raw_bytes + GUI_PAGE_SIZE - 1ULL) & GUI_PAGE_MASK;
    win->vmo_size   = win->frame_size * 2ULL;

    zx_status_t st = zx_vmo_create(win->vmo_size, 0, &win->vmo);
    if (st != ZX_OK || win->vmo == ZX_HANDLE_INVALID) {
        free(win);
        return NULL;
    }

    /* 2. Map shared VMO into current process address space */
    zx_vaddr_t mapped_va = 0;
    st = zx_vmar_map(zx_vmar_root_self(),
                     ZX_VM_PERM_READ | ZX_VM_PERM_WRITE,
                     0, win->vmo, 0, win->vmo_size, &mapped_va);
    if (st != ZX_OK || mapped_va == 0) {
        zx_handle_close(win->vmo);
        free(win);
        return NULL;
    }

    win->vaddr      = mapped_va;
    win->buffers[0] = (uint32_t*)mapped_va;
    win->buffers[1] = (uint32_t*)(mapped_va + win->frame_size);
    win->back_idx   = 0;
    win->pixels     = win->buffers[0];

    /* Initialize both buffers: translucent premultiplied dark (0xD2121216) or opaque dark (0xFF1E1E2E) */
    uint32_t init_px = (flags & IRIS_WIN_FLAG_TRANSLUCENT) ? 0xD2121216u : 0xFF1E1E2Eu;
    size_t total_px = (size_t)width * (size_t)height;
    for (size_t i = 0; i < total_px; ++i) {
        win->buffers[0][i] = init_px;
        win->buffers[1][i] = init_px;
    }

    /* 3. Wrap both mapped pixel buffers in 32-bit Pixman images (PIXMAN_a8r8g8b8) */
    win->surfaces[0] = pixman_image_create_bits(PIXMAN_a8r8g8b8,
                                                (int)width,
                                                (int)height,
                                                win->buffers[0],
                                                (int)win->stride);
    win->surfaces[1] = pixman_image_create_bits(PIXMAN_a8r8g8b8,
                                                (int)width,
                                                (int)height,
                                                win->buffers[1],
                                                (int)win->stride);
    win->surface = win->surfaces[0];
    if (!win->surfaces[0] || !win->surfaces[1]) {
        if (win->surfaces[0]) pixman_image_unref(win->surfaces[0]);
        if (win->surfaces[1]) pixman_image_unref(win->surfaces[1]);
        zx_vmar_unmap(zx_vmar_root_self(), win->vaddr, win->vmo_size);
        zx_handle_close(win->vmo);
        free(win);
        return NULL;
    }

    /* 4. Duplicate VMO handle and transfer to iris_compositor via IPC */
    zx_handle_t dup_vmo = ZX_HANDLE_INVALID;
    st = zx_handle_duplicate(win->vmo, ZX_RIGHT_SAME_RIGHTS, &dup_vmo);
    if (st != ZX_OK || dup_vmo == ZX_HANDLE_INVALID) {
        pixman_image_unref(win->surfaces[0]);
        pixman_image_unref(win->surfaces[1]);
        zx_vmar_unmap(zx_vmar_root_self(), win->vaddr, win->vmo_size);
        zx_handle_close(win->vmo);
        free(win);
        return NULL;
    }

    iris_compositor_create_window_req_t req;
    memset(&req, 0, sizeof(req));
    req.width  = width;
    req.height = height;
    req.flags  = flags;
    req.x      = x;
    req.y      = y;
    memcpy(req.title, win->title, sizeof(req.title));

    iris_msg_hdr_t req_hdr;
    iris_msg_hdr_t resp_hdr;
    iris_compositor_create_window_resp_t resp;
    memset(&resp, 0, sizeof(resp));

    uint32_t txid = ++g_gui_txid;
    iris_msg_hdr_init(&req_hdr, IRIS_PROTO_COMPOSITOR,
                      IRIS_COMPOSITOR_OP_CREATE_WINDOW, txid, sizeof(req));

    uint32_t act_payload = 0;
    zx_handle_t ev_ch = ZX_HANDLE_INVALID;
    uint32_t act_hnds = 0;
    st = iris_channel_call(comp_ch,
                           &req_hdr, &req,
                           &dup_vmo, 1,
                           &resp_hdr, &resp, sizeof(resp), &act_payload,
                           &ev_ch, 1, &act_hnds,
                           ZX_TIME_INFINITE);
    if (st != ZX_OK || resp_hdr.status != ZX_OK || resp.window_id == 0) {
        if (st != ZX_OK) {
            zx_handle_close(dup_vmo);
        }
        if (ev_ch != ZX_HANDLE_INVALID) {
            zx_handle_close(ev_ch);
        }
        pixman_image_unref(win->surfaces[0]);
        pixman_image_unref(win->surfaces[1]);
        zx_vmar_unmap(zx_vmar_root_self(), win->vaddr, win->vmo_size);
        zx_handle_close(win->vmo);
        free(win);
        return NULL;
    }

    win->window_id     = resp.window_id;
    win->event_channel = (act_hnds >= 1) ? ev_ch : ZX_HANDLE_INVALID;
    return win;
}

iris_window_t* iris_window_create(const char *title, uint32_t width, uint32_t height) {
    return iris_window_create_ex(title, width, height, IRIS_WIN_FLAG_DEFAULT, -1, -1);
}

void iris_window_destroy(iris_window_t *win) {
    if (!win) {
        return;
    }

    if (win->comp_channel != ZX_HANDLE_INVALID && win->window_id != 0) {
        iris_compositor_destroy_window_req_t req;
        req.window_id = win->window_id;

        iris_msg_hdr_t req_hdr;
        iris_msg_hdr_t resp_hdr;
        uint32_t txid = ++g_gui_txid;
        iris_msg_hdr_init(&req_hdr, IRIS_PROTO_COMPOSITOR,
                          IRIS_COMPOSITOR_OP_DESTROY_WINDOW, txid, sizeof(req));

        iris_channel_call(win->comp_channel,
                          &req_hdr, &req,
                          NULL, 0,
                          &resp_hdr, NULL, 0, NULL,
                          NULL, 0, NULL,
                          ZX_TIME_INFINITE);
    }

    if (win->double_buffered) {
        for (int b = 0; b < 2; ++b) {
            if (win->surfaces[b]) {
                pixman_image_unref(win->surfaces[b]);
                win->surfaces[b] = NULL;
            }
        }
        win->surface = NULL;
    } else if (win->surface) {
        pixman_image_unref(win->surface);
        win->surface = NULL;
    }

    if (win->event_channel != ZX_HANDLE_INVALID) {
        zx_handle_close(win->event_channel);
        win->event_channel = ZX_HANDLE_INVALID;
    }

    if (win->vaddr != 0 && win->vmo_size > 0) {
        zx_vmar_unmap(zx_vmar_root_self(), win->vaddr, win->vmo_size);
        win->vaddr  = 0;
        win->pixels = NULL;
    }

    if (win->vmo != ZX_HANDLE_INVALID) {
        zx_handle_close(win->vmo);
        win->vmo = ZX_HANDLE_INVALID;
    }

    free(win);
}

void iris_window_damage(iris_window_t *win, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!win || win->comp_channel == ZX_HANDLE_INVALID || win->window_id == 0) {
        return;
    }

    /* Ensure memory stores to the shared VMO are visible prior to signaling compositor */
    __sync_synchronize();

    uint32_t dw = (w == 0) ? win->width  : w;
    uint32_t dh = (h == 0) ? win->height : h;

    /* Async fire-and-forget commit + zero-tearing double-buffer swap */
    uint8_t msg[sizeof(iris_msg_hdr_t) + sizeof(iris_compositor_commit_req_t)] __attribute__((aligned(8)));
    iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)msg;
    iris_compositor_commit_req_t* com = (iris_compositor_commit_req_t*)(msg + sizeof(iris_msg_hdr_t));
    com->window_id  = win->window_id;
    com->buffer_idx = win->back_idx;
    com->x          = x;
    com->y          = y;
    com->w          = dw;
    com->h          = dh;

    iris_msg_hdr_init(hdr, IRIS_PROTO_COMPOSITOR, IRIS_COMPOSITOR_OP_COMMIT, ++g_gui_txid, sizeof(*com));
    zx_channel_write(win->comp_channel, 0, msg, sizeof(msg), NULL, 0);

    if (win->double_buffered && win->buffers[0] && win->buffers[1]) {
        uint32_t committed = win->back_idx;
        uint32_t next_back = committed ^ 1u;
        /* Preserve committed pixels into the new back buffer so partial-row renderers stay intact */
        memcpy(win->buffers[next_back], win->buffers[committed], (size_t)win->stride * (size_t)win->height);
        win->back_idx = next_back;
        win->pixels   = win->buffers[next_back];
        win->surface  = win->surfaces[next_back];
    }
}

pixman_image_t* iris_window_get_surface(iris_window_t *win) {
    if (!win) {
        return NULL;
    }
    return win->surface;
}

zx_status_t iris_window_move(iris_window_t *win, int32_t x, int32_t y) {
    if (!win || win->comp_channel == ZX_HANDLE_INVALID || win->window_id == 0) {
        return ZX_ERR_INVALID_ARGS;
    }

    iris_compositor_move_window_req_t req;
    req.window_id = win->window_id;
    req.x         = x;
    req.y         = y;

    iris_msg_hdr_t req_hdr;
    iris_msg_hdr_t resp_hdr;
    uint32_t txid = ++g_gui_txid;
    iris_msg_hdr_init(&req_hdr, IRIS_PROTO_COMPOSITOR,
                      IRIS_COMPOSITOR_OP_MOVE_WINDOW, txid, sizeof(req));

    zx_status_t st = iris_channel_call(win->comp_channel,
                                       &req_hdr, &req,
                                       NULL, 0,
                                       &resp_hdr, NULL, 0, NULL,
                                       NULL, 0, NULL,
                                       ZX_TIME_INFINITE);
    if (st != ZX_OK) {
        return st;
    }
    return resp_hdr.status;
}

zx_status_t iris_window_poll_event(iris_window_t *win, iris_compositor_poll_event_resp_t *out_event) {
    if (!win || !out_event || win->comp_channel == ZX_HANDLE_INVALID || win->window_id == 0) {
        return ZX_ERR_INVALID_ARGS;
    }

    iris_compositor_poll_event_req_t req;
    req.window_id = win->window_id;

    iris_msg_hdr_t req_hdr;
    iris_msg_hdr_t resp_hdr;
    uint32_t act_payload = 0;
    uint32_t txid = ++g_gui_txid;
    iris_msg_hdr_init(&req_hdr, IRIS_PROTO_COMPOSITOR,
                      IRIS_COMPOSITOR_OP_POLL_EVENT, txid, sizeof(req));

    zx_status_t st = iris_channel_call(win->comp_channel,
                                       &req_hdr, &req,
                                       NULL, 0,
                                       &resp_hdr, out_event, sizeof(*out_event), &act_payload,
                                       NULL, 0, NULL,
                                       ZX_TIME_INFINITE);
    if (st != ZX_OK) {
        return st;
    }
    return resp_hdr.status;
}

zx_status_t iris_window_read_event(iris_window_t *win, iris_compositor_poll_event_resp_t *out_event) {
    if (!win || !out_event || win->window_id == 0) {
        return ZX_ERR_INVALID_ARGS;
    }
    if (win->event_channel == ZX_HANDLE_INVALID) {
        return iris_window_poll_event(win, out_event);
    }

    memset(out_event, 0, sizeof(*out_event));
    uint8_t buf[sizeof(iris_msg_hdr_t) + sizeof(iris_compositor_poll_event_resp_t)] __attribute__((aligned(8)));
    uint32_t total_chars = 0;
    bool got_any = false;

    /* Drain coalesced pushed events up to sizeof(out_event->chars) with zero RPCs */
    while (total_chars < sizeof(out_event->chars)) {
        uint32_t act_bytes = 0, act_hnds = 0;
        zx_status_t st = zx_channel_read(win->event_channel, 0, buf, NULL, sizeof(buf), 0, &act_bytes, &act_hnds);
        if (st == ZX_ERR_SHOULD_WAIT) {
            break;
        }
        if (st != ZX_OK) {
            return got_any ? ZX_OK : st;
        }
        if (act_bytes >= sizeof(iris_msg_hdr_t) + sizeof(iris_compositor_poll_event_resp_t)) {
            const iris_msg_hdr_t* hdr = (const iris_msg_hdr_t*)buf;
            if (hdr->magic == IRIS_IPC_MAGIC && hdr->opcode == IRIS_COMPOSITOR_EVT_INPUT) {
                const iris_compositor_poll_event_resp_t* ev =
                    (const iris_compositor_poll_event_resp_t*)(buf + sizeof(iris_msg_hdr_t));
                out_event->mouse_x = ev->mouse_x;
                out_event->mouse_y = ev->mouse_y;
                out_event->buttons = ev->buttons;
                for (uint32_t i = 0; i < ev->num_chars && total_chars < sizeof(out_event->chars); ++i) {
                    out_event->chars[total_chars++] = ev->chars[i];
                }
                got_any = true;
            }
        }
    }
    out_event->num_chars = total_chars;
    return got_any ? ZX_OK : ZX_ERR_SHOULD_WAIT;
}

zx_status_t iris_window_wait_event(iris_window_t *win, iris_compositor_poll_event_resp_t *out_event,
                                   zx_time_t deadline) {
    if (!win || !out_event || win->window_id == 0) {
        return ZX_ERR_INVALID_ARGS;
    }
    if (win->event_channel == ZX_HANDLE_INVALID) {
        return iris_window_poll_event(win, out_event);
    }

    zx_status_t st = iris_window_read_event(win, out_event);
    if (st != ZX_ERR_SHOULD_WAIT) {
        return st;
    }

    zx_signals_t obs = 0;
    st = zx_object_wait_one(win->event_channel, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED, deadline, &obs);
    if (st != ZX_OK) {
        return st;
    }
    if (obs & ZX_CHANNEL_READABLE) {
        return iris_window_read_event(win, out_event);
    }
    return ZX_ERR_PEER_CLOSED;
}
