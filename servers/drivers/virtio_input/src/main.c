/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: servers/drivers/virtio_input/src/main.c
 * Purpose: Standalone Ring 3 User-Space VirtIO Input / Keyboard Driver Daemon.
 *
 * Licensing: MIT License. Permissive Zone 1 / Ring 3 system driver.
 */

/**
 * @file main.c
 * @brief Standalone Ring 3 VirtIO Input Driver Daemon (bin/virtio_input).
 *
 * ARCHITECTURAL LIFECYCLE & HARDWARE INTERACTIONS:
 *  1. Process Startup & Capability Extraction:
 *     - Started by iris_init or devmgr as an isolated user-space Ring 3 process.
 *     - Extracts the Root Resource handle (`PA_HND(PA_RESOURCE, 0)`) via
 *       `iris_root_resource()` to map PCIe configuration space and device BARs.
 *     - Extracts the driver IPC server channel endpoint (`PA_HND(PA_USER0, 0)`).
 *  2. PCIe (ECAM) Device Discovery:
 *     - Maps physical ECAM configuration space via `zx_vmo_create_physical()` and
 *       `zx_vmar_map()`.
 *     - Scans PCIe buses for Vendor ID 0x1AF4 and Device ID 0x1052 / 0x1010.
 *  3. Device Initialization:
 *     - Calls virtio_input_init() to initialize the VirtIO input hardware and event queue.
 *  4. IPC Event Loop & Teardown:
 *     - Handles IRIS_PROTO_SYSTEM commands (PING, SHUTDOWN) and client channel registration.
 *     - On exit, calls virtio_input_teardown() to unpin DMA memory and reset hardware.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>

#include <zircon/types.h>
#include <zircon/process.h>
#include <zircon/processargs.h>
#include <zircon/syscalls.h>

#include <iris/ipc.h>
#include <iris/init.h>
#include <iris/pci.h>
#include <iris/log.h>
#include <servers/drivers/pci/pci.h>
#include <servers/drivers/virtio_input/include/virtio_input.h>

#define MAX_INPUT_CLIENTS 16

static zx_handle_t        g_root_resource   = ZX_HANDLE_INVALID;
static zx_handle_t        g_server_channel  = ZX_HANDLE_INVALID;
static virtio_input_dev_t g_input_dev;
static bool               g_dev_initialized = false;
static volatile bool      g_shutdown        = false;

static zx_status_t init_input_hardware(void) {
    uint64_t ecam_base = pci_get_default_ecam_base();
    if (ecam_base == 0) {
        log_status(STATUS_FAIL, "virtio_input", "Unsupported architecture for PCIe ECAM.");
        return ZX_ERR_NOT_SUPPORTED;
    }

    zx_handle_t ecam_vmo = ZX_HANDLE_INVALID;
    zx_status_t status = zx_vmo_create_physical(g_root_resource, ecam_base,
                                                PCI_ECAM_SIZE_16_BUSES, &ecam_vmo);
    if (status != ZX_OK) {
        log_status(STATUS_FAIL, "virtio_input", "Failed to create ECAM physical VMO (%d).", status);
        return status;
    }

    zx_vaddr_t ecam_vaddr = 0;
    status = zx_vmar_map(zx_vmar_root_self(),
                         ZX_VM_PERM_READ | ZX_VM_PERM_WRITE | ZX_VM_MAP_RANGE,
                         0, ecam_vmo, 0, PCI_ECAM_SIZE_16_BUSES, &ecam_vaddr);
    zx_handle_close(ecam_vmo);
    if (status != ZX_OK || ecam_vaddr == 0) {
        log_status(STATUS_FAIL, "virtio_input", "Failed to map ECAM window (%d).", status);
        return status;
    }

    status = virtio_input_init(ecam_vaddr, g_root_resource, &g_input_dev);
    if (status != ZX_OK) {
        log_status(STATUS_WARN, "virtio_input", "VirtIO Input device not detected on PCIe bus (%d).", status);
        return status;
    }

    g_dev_initialized = true;
    log_status(STATUS_OKAY, "virtio_input", "Bound to PCI %02x:%02x.%x (Vendor: 0x%04x, Device: 0x%04x).",
               g_input_dev.pci_dev.bus, g_input_dev.pci_dev.dev, g_input_dev.pci_dev.func,
               g_input_dev.pci_dev.vendor_id, g_input_dev.pci_dev.device_id);
    return ZX_OK;
}

static void run_ipc_server(void) {
    zx_handle_t clients[MAX_INPUT_CLIENTS];
    for (int i = 0; i < MAX_INPUT_CLIENTS; ++i) {
        clients[i] = ZX_HANDLE_INVALID;
    }

    clients[0] = g_server_channel;
    uint32_t active_clients = (g_server_channel != ZX_HANDLE_INVALID) ? 1 : 0;

    log_status(STATUS_OKAY, "virtio_input", "IPC server listening on control channel.");

    uint8_t req_buf[sizeof(iris_msg_hdr_t) + 256];
    uint8_t rep_buf[sizeof(iris_msg_hdr_t) + 256];

    while (!g_shutdown && active_clients > 0) {
        bool did_work = false;

        for (int c = 0; c < MAX_INPUT_CLIENTS; ++c) {
            zx_handle_t ch = clients[c];
            if (ch == ZX_HANDLE_INVALID) continue;

            uint32_t act_bytes = 0;
            uint32_t act_handles = 0;
            zx_handle_t handles[2] = { ZX_HANDLE_INVALID, ZX_HANDLE_INVALID };

            zx_status_t rst = zx_channel_read(
                ch,
                0,
                req_buf,
                handles,
                (uint32_t)sizeof(req_buf),
                2,
                &act_bytes,
                &act_handles
            );

            if (rst == ZX_ERR_SHOULD_WAIT) continue;

            if (rst == ZX_ERR_PEER_CLOSED || rst != ZX_OK) {
                if (c == 0) {
                    clients[0] = ZX_HANDLE_INVALID;
                    active_clients--;
                    g_shutdown = true;
                } else {
                    zx_handle_close(ch);
                    clients[c] = ZX_HANDLE_INVALID;
                    active_clients--;
                }
                continue;
            }

            did_work = true;

            /* Register transferred client channels if received on control channel */
            for (uint32_t h = 0; h < act_handles; ++h) {
                if (handles[h] != ZX_HANDLE_INVALID) {
                    bool added = false;
                    for (int slot = 1; slot < MAX_INPUT_CLIENTS; ++slot) {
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

            if (act_bytes < sizeof(iris_msg_hdr_t)) continue;

            const iris_msg_hdr_t* req_hdr = (const iris_msg_hdr_t*)req_buf;
            iris_msg_hdr_t* rep_hdr = (iris_msg_hdr_t*)rep_buf;
            uint32_t rep_total_len = sizeof(iris_msg_hdr_t);

            if (iris_msg_hdr_is_valid(req_hdr, IRIS_PROTO_SYSTEM)) {
                switch (req_hdr->opcode) {
                    case IRIS_SYS_OP_PING:
                        iris_msg_hdr_init_reply(rep_hdr, req_hdr, ZX_OK, 0);
                        rep_hdr->opcode = IRIS_SYS_OP_PONG;
                        break;
                    case IRIS_SYS_OP_SHUTDOWN:
                        iris_msg_hdr_init_reply(rep_hdr, req_hdr, ZX_OK, 0);
                        g_shutdown = true;
                        break;
                    default:
                        iris_msg_hdr_init_reply(rep_hdr, req_hdr, ZX_ERR_NOT_SUPPORTED, 0);
                        break;
                }
                zx_channel_write(ch, 0, rep_buf, rep_total_len, NULL, 0);
            } else {
                iris_msg_hdr_init_reply(rep_hdr, req_hdr, ZX_ERR_NOT_SUPPORTED, 0);
                zx_channel_write(ch, 0, rep_buf, rep_total_len, NULL, 0);
            }
        }

        if (!did_work && active_clients > 0) {
            zx_wait_item_t items[MAX_INPUT_CLIENTS];
            int item_slots[MAX_INPUT_CLIENTS];
            uint32_t nitems = 0;

            for (int c = 0; c < MAX_INPUT_CLIENTS; ++c) {
                if (clients[c] != ZX_HANDLE_INVALID) {
                    items[nitems].handle  = clients[c];
                    items[nitems].waitfor = ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED;
                    items[nitems].pending = 0;
                    item_slots[nitems]    = c;
                    nitems++;
                }
            }
            if (nitems == 0) break;

            zx_status_t st = zx_object_wait_many(items, nitems, zx_deadline_after(ZX_MSEC(100)));
            if (st != ZX_OK && st != ZX_ERR_TIMED_OUT) {
                break;
            }

            for (uint32_t i = 0; i < nitems; ++i) {
                if ((items[i].pending & ZX_CHANNEL_PEER_CLOSED) &&
                    !(items[i].pending & ZX_CHANNEL_READABLE)) {
                    int slot = item_slots[i];
                    if (slot == 0) {
                        g_shutdown = true;
                    } else {
                        zx_handle_close(clients[slot]);
                        clients[slot] = ZX_HANDLE_INVALID;
                        active_clients--;
                    }
                }
            }
        }
    }
}

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;

    g_root_resource = iris_root_resource();
    if (g_root_resource == ZX_HANDLE_INVALID) {
        g_root_resource = zx_take_startup_handle(PA_HND(PA_RESOURCE, 0));
    }
    if (g_root_resource == ZX_HANDLE_INVALID) {
        log_status(STATUS_FAIL, "virtio_input", "Missing Root Resource capability handle.");
        return 1;
    }

    g_server_channel = zx_take_startup_handle(PA_HND(PA_USER0, 0));

    zx_status_t status = init_input_hardware();
    if (status != ZX_OK) {
        if (g_server_channel != ZX_HANDLE_INVALID) {
            zx_handle_close(g_server_channel);
        }
        return 1;
    }

    if (g_server_channel != ZX_HANDLE_INVALID) {
        run_ipc_server();
    }

    if (g_dev_initialized) {
        virtio_input_teardown(&g_input_dev);
    }
    if (g_server_channel != ZX_HANDLE_INVALID) {
        zx_handle_close(g_server_channel);
        g_server_channel = ZX_HANDLE_INVALID;
    }
    log_status(STATUS_OKAY, "virtio_input", "Unpinned BTI DMA tokens (zx_pmt_unpin) and exited cleanly.");
    return 0;
}
