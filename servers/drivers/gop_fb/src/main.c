/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: servers/drivers/gop_fb/src/main.c
 * Purpose: Standalone Ring 3 User-Space UEFI GOP Framebuffer Fallback Driver Daemon (bin/gop_fb).
 *
 * Licensing: MIT License. Permissive Zone 1 / Ring 3 system driver.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/**
 * @file main.c
 * @brief Standalone Ring 3 UEFI GOP Framebuffer Fallback Driver Daemon (bin/gop_fb).
 *
 * ARCHITECTURAL LIFECYCLE & HARDWARE INTERACTIONS:
 *  1. Process Startup & Capability Extraction:
 *     - Spawned by `iris_init` as an isolated user-space Ring 3 driver daemon
 *       under `g_job_drivers` when VirtIO GPU is absent and UEFI GOP is detected.
 *     - Extracts the Root Resource handle (`PA_HND(PA_RESOURCE, 0)`) and the
 *       driver IPC server channel (`PA_HND(PA_USER0, 0)`).
 *  2. Framebuffer Discovery & Kernel Registration:
 *     - Queries display geometry from firmware via `zx_framebuffer_get_info()`.
 *     - Allocates a shared framebuffer VMO (`zx_vmo_create`) matching the screen
 *       dimensions and pitch.
 *     - Registers the shared VMO with the Zircon microkernel via `zx_framebuffer_set_range()`,
 *       binding the user-space VMO to the hardware linear scanout buffer.
 *  3. IPC Server Loop (`IRIS_PROTO_DRIVER`):
 *     - `IRIS_GPU_OP_GET_INFO`: Returns `iris_gpu_info_t` (width, height, pitch,
 *       format, fb_size) along with a duplicated handle to the shared framebuffer VMO.
 *     - `IRIS_GPU_OP_FLUSH`: Executes a memory barrier (`__sync_synchronize()`)
 *       to guarantee write-ordering to the display framebuffer VMO.
 *     - Handles dynamic multi-client registration so both `iris_init` and
 *       `iris_compositor` can interact with the fallback driver simultaneously.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include <zircon/types.h>
#include <zircon/process.h>
#include <zircon/processargs.h>
#include <zircon/syscalls.h>

#include <iris/ipc.h>
#include <iris/gpu_abi.h>
#include <iris/init.h>
#include <iris/log.h>

#define MAX_GPU_CLIENTS 8

static zx_handle_t g_root_resource  = ZX_HANDLE_INVALID;
static zx_handle_t g_server_channel = ZX_HANDLE_INVALID;
static zx_handle_t g_fb_vmo         = ZX_HANDLE_INVALID;

static uint32_t g_display_width  = 0;
static uint32_t g_display_height = 0;
static uint32_t g_display_pitch  = 0;
static uint32_t g_display_format = 0;
static uint64_t g_fb_size        = 0;

/**
 * @brief Primary IPC event loop serving GPU display info and flush requests
 *        over `IRIS_PROTO_DRIVER`.
 */
static void run_ipc_server(void) {
    log_status(STATUS_OKAY, "gop_fb", "IPC server listening on control channel.");

    zx_handle_t clients[MAX_GPU_CLIENTS];
    for (int i = 0; i < MAX_GPU_CLIENTS; ++i) {
        clients[i] = ZX_HANDLE_INVALID;
    }
    clients[0] = g_server_channel;
    g_server_channel = ZX_HANDLE_INVALID;
    int active_clients = 1;

    static uint8_t req_buf[20480] __attribute__((aligned(8)));
    uint8_t rep_buf[512] __attribute__((aligned(8)));
    zx_handle_t handles[IRIS_IPC_MAX_HANDLES];
    uint32_t act_bytes = 0;
    uint32_t act_handles = 0;

    while (active_clients > 0) {
        bool did_work = false;

        for (int c = 0; c < MAX_GPU_CLIENTS; ++c) {
            zx_handle_t ch = clients[c];
            if (ch == ZX_HANDLE_INVALID) {
                continue;
            }

            act_bytes = 0;
            act_handles = 0;
            zx_status_t status = zx_channel_read(
                ch,
                0,
                req_buf,
                handles,
                sizeof(req_buf),
                IRIS_IPC_MAX_HANDLES,
                &act_bytes,
                &act_handles
            );

            if (status == ZX_ERR_SHOULD_WAIT) {
                continue;
            }

            if (status != ZX_OK) {
                if (status == ZX_ERR_PEER_CLOSED) {
                    zx_handle_close(ch);
                    clients[c] = ZX_HANDLE_INVALID;
                    active_clients--;
                }
                continue;
            }

            did_work = true;

            /* Register any newly transferred client channel endpoints */
            for (uint32_t h = 0; h < act_handles; ++h) {
                if (handles[h] != ZX_HANDLE_INVALID) {
                    bool added = false;
                    for (int slot = 0; slot < MAX_GPU_CLIENTS; ++slot) {
                        if (clients[slot] == ZX_HANDLE_INVALID) {
                            clients[slot] = handles[h];
                            active_clients++;
                            added = true;
                            break;
                        }
                    }
                    if (!added) {
                        zx_handle_close(handles[h]);
                    }
                }
            }

            if (act_bytes < sizeof(iris_msg_hdr_t)) {
                continue;
            }

            const iris_msg_hdr_t* req_hdr = (const iris_msg_hdr_t*)req_buf;
            if (!iris_msg_hdr_is_valid(req_hdr, IRIS_PROTO_DRIVER)) {
                continue;
            }

            iris_msg_hdr_t* rep_hdr = (iris_msg_hdr_t*)rep_buf;
            uint32_t rep_total_len = sizeof(iris_msg_hdr_t);
            zx_handle_t rep_handle = ZX_HANDLE_INVALID;
            uint32_t num_rep_handles = 0;

            switch (req_hdr->opcode) {
                case IRIS_GPU_OP_GET_INFO: {
                    iris_gpu_info_t* info = (iris_gpu_info_t*)(rep_buf + sizeof(iris_msg_hdr_t));
                    info->width   = g_display_width;
                    info->height  = g_display_height;
                    info->pitch   = g_display_pitch;
                    info->format  = g_display_format;
                    info->fb_size = g_fb_size;

                    zx_status_t dup_st = zx_handle_duplicate(g_fb_vmo, ZX_RIGHT_SAME_RIGHTS, &rep_handle);
                    if (dup_st == ZX_OK && rep_handle != ZX_HANDLE_INVALID) {
                        num_rep_handles = 1;
                    }

                    iris_msg_hdr_init_reply(rep_hdr, req_hdr, dup_st, sizeof(iris_gpu_info_t));
                    rep_total_len = sizeof(iris_msg_hdr_t) + sizeof(iris_gpu_info_t);
                    break;
                }

                case IRIS_GPU_OP_FLUSH: {
                    /* For UEFI GOP linear framebuffer, ensure all pending memory writes are retired */
                    __sync_synchronize();
                    iris_msg_hdr_init_reply(rep_hdr, req_hdr, ZX_OK, 0);
                    break;
                }

                case IRIS_GPU_OP_MOVE_CURSOR:
                case IRIS_GPU_OP_SET_CURSOR: {
                    /* UEFI GOP does not support hardware cursor overlay */
                    iris_msg_hdr_init_reply(rep_hdr, req_hdr, ZX_ERR_NOT_SUPPORTED, 0);
                    break;
                }

                case IRIS_GPU_OP_GET_CAPS: {
                    iris_gpu_caps_t* caps = (iris_gpu_caps_t*)(rep_buf + sizeof(iris_msg_hdr_t));
                    memset(caps, 0, sizeof(*caps));
                    caps->abi_version  = 1u;
                    caps->backend_type = IRIS_GPU_BACKEND_GOP_FB;
                    caps->caps         = IRIS_GPU_CAP_2D_SCANOUT;
                    caps->max_scanouts = 1u;
                    memcpy(caps->driver_name, "uefi-gop-fb", 12);
                    iris_msg_hdr_init_reply(rep_hdr, req_hdr, ZX_OK, sizeof(*caps));
                    rep_total_len = sizeof(iris_msg_hdr_t) + sizeof(*caps);
                    break;
                }

                default:
                    iris_msg_hdr_init_reply(rep_hdr, req_hdr, ZX_ERR_NOT_SUPPORTED, 0);
                    break;
            }

            zx_channel_write(ch, 0, rep_buf, rep_total_len,
                             num_rep_handles > 0 ? &rep_handle : NULL, num_rep_handles);
        }

        if (!did_work && active_clients > 0) {
            zx_wait_item_t items[MAX_GPU_CLIENTS];
            int item_slots[MAX_GPU_CLIENTS];
            uint32_t nitems = 0;

            for (int c = 0; c < MAX_GPU_CLIENTS; ++c) {
                if (clients[c] != ZX_HANDLE_INVALID) {
                    items[nitems].handle  = clients[c];
                    items[nitems].waitfor = ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED;
                    items[nitems].pending = 0;
                    item_slots[nitems]    = c;
                    nitems++;
                }
            }
            if (nitems == 0) {
                break;
            }

            zx_status_t st = zx_object_wait_many(items, nitems, ZX_TIME_INFINITE);
            if (st != ZX_OK) {
                break;
            }

            for (uint32_t i = 0; i < nitems; ++i) {
                if ((items[i].pending & ZX_CHANNEL_PEER_CLOSED) &&
                    !(items[i].pending & ZX_CHANNEL_READABLE)) {
                    int slot = item_slots[i];
                    zx_handle_close(clients[slot]);
                    clients[slot] = ZX_HANDLE_INVALID;
                    active_clients--;
                }
            }
        }
    }
}

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;

    /* Extract Root Resource capability handle */
    g_root_resource = iris_root_resource();
    if (g_root_resource == ZX_HANDLE_INVALID) {
        g_root_resource = zx_take_startup_handle(PA_HND(PA_RESOURCE, 0));
    }
    if (g_root_resource == ZX_HANDLE_INVALID) {
        log_status(STATUS_FAIL, "gop_fb", "Missing Root Resource capability handle.");
        return 1;
    }

    /* Extract Driver Server channel endpoint */
    g_server_channel = zx_take_startup_handle(PA_HND(PA_USER0, 0));
    if (g_server_channel == ZX_HANDLE_INVALID) {
        log_status(STATUS_FAIL, "gop_fb", "Missing Driver IPC Server channel handle (PA_USER0).");
        return 1;
    }

    /* Query display geometry and format from firmware GOP */
    uint32_t format = 0;
    uint32_t width  = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    zx_status_t status = zx_framebuffer_get_info(g_root_resource, &format, &width, &height, &stride);
    if (status != ZX_OK) {
        log_status(STATUS_FAIL, "gop_fb", "zx_framebuffer_get_info failed (%d).", status);
        return 1;
    }
    if (width == 0 || height == 0) {
        log_status(STATUS_FAIL, "gop_fb", "Invalid framebuffer geometry %ux%u.", width, height);
        return 1;
    }

    if (stride == 0) {
        stride = width;
    }

    g_display_width  = width;
    g_display_height = height;
    g_display_format = format;
    g_display_pitch  = stride * 4u;
    g_fb_size        = (uint64_t)g_display_pitch * g_display_height;
    g_fb_size        = (g_fb_size + 4095u) & ~4095u;

    /* Create shared framebuffer VMO */
    status = zx_vmo_create(g_fb_size, 0, &g_fb_vmo);
    if (status != ZX_OK) {
        log_status(STATUS_FAIL, "gop_fb", "zx_vmo_create failed (%d).", status);
        return 1;
    }

    /* Register VMO range with the kernel display subsystem */
    status = zx_framebuffer_set_range(g_root_resource, g_fb_vmo, (uint32_t)g_fb_size, format, width, height, stride);
    if (status != ZX_OK) {
        log_status(STATUS_FAIL, "gop_fb", "zx_framebuffer_set_range failed (%d).", status);
        zx_handle_close(g_fb_vmo);
        return 1;
    }

    log_status(STATUS_OKAY, "gop_fb",
               "Initialized UEFI GOP fallback scanout (%ux%u, stride %u, pitch %u bytes, format 0x%08x).",
               width, height, stride, g_display_pitch, format);

    /* Run IPC server loop */
    run_ipc_server();

    if (g_fb_vmo != ZX_HANDLE_INVALID) {
        zx_handle_close(g_fb_vmo);
        g_fb_vmo = ZX_HANDLE_INVALID;
    }

    return 0;
}
