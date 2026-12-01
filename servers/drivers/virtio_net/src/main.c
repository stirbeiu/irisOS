/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: servers/drivers/virtio_net/src/main.c
 * Purpose: Ring 3 / EL0 VirtIO 1.0 PCIe Network Driver (`virtio-net-pci`).
 *          Discovers VirtIO-Net (0x1041 / 0x1000) via unified PCIe ECAM,
 *          allocates physically contiguous RX/TX virtqueues and 2 KB packet
 *          buffers pinned via Zircon BTI (`zx_bti_pin`), and streams raw
 *          Ethernet frames to/from `iris_netstack` over `IRIS_PROTO_DRIVER`.
 *
 * Lifecycle:
 *  - Spawned by `iris_init` inside `g_job_drivers` with:
 *      PA_HND(PA_USER0, 0)    -> IPC server channel (connected to iris_netstack / iris_init)
 *      PA_HND(PA_RESOURCE, 0) -> Root/MMIO resource handle for ECAM & BAR mapping
 *      PA_HND(PA_USER1, 0)    -> Least-privilege BTI handle for DMA pinning
 *  - On shutdown (`IRIS_SYS_OP_SHUTDOWN` or peer close), resets the VirtIO NIC,
 *    unpins all PMT tokens (`zx_pmt_unpin`), and exits cleanly.
 *
 * Licensing: MIT License. Permissive Zone 1 system driver.
 */

#include <iris/ipc.h>
#include <iris/pci.h>
#include <zircon/process.h>
#include <zircon/processargs.h>
#include <zircon/syscalls.h>

#include <servers/drivers/pci/pci.h>

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==============================================================================
 * VirtIO-Net Specification Constants & Structures (VirtIO 1.0 Section 5.1)
 * ============================================================================== */

#define VIRTIO_PCI_DEV_NET_LEGACY   0x1000u
#define VIRTIO_PCI_DEV_NET_MODERN   0x1041u

#define VIRTIO_NET_F_MAC            (1u << 5)
#define VIRTIO_NET_F_STATUS         (1u << 16)
#define VIRTIO_NET_S_LINK_UP        1u

#define NET_NUM_RX_BUFS             32u
#define NET_NUM_TX_BUFS             32u
#define NET_BUF_STRIDE              2048u
#define NET_MAX_FRAME_LEN           1536u

#pragma pack(push, 1)
typedef struct virtio_net_config {
    uint8_t  mac[6];
    uint16_t status;
    uint16_t max_virtqueue_pairs;
    uint16_t mtu;
} virtio_net_config_t;

typedef struct virtio_net_hdr_v1 {
    uint8_t  flags;
    uint8_t  gso_type;
    uint16_t hdr_len;
    uint16_t gso_size;
    uint16_t csum_start;
    uint16_t csum_offset;
    uint16_t num_buffers;
} virtio_net_hdr_v1_t;
#pragma pack(pop)

_Static_assert(sizeof(virtio_net_hdr_v1_t) == 12, "virtio_net_hdr_v1_t must be 12 bytes");

/* ==============================================================================
 * Logging Helper
 * ============================================================================== */

typedef enum {
    STATUS_OKAY = 0,
    STATUS_FAIL = 1,
    STATUS_WARN = 2
} log_level_t;

static void log_status(log_level_t lvl, const char* tag, const char* fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    const char* prefix = (lvl == STATUS_OKAY) ? "[ OKAY ]" :
                         (lvl == STATUS_WARN) ? "[ WARN ]" : "[ FAIL ]";
    char out[320];
    int n = snprintf(out, sizeof(out), "%s %s - %s\n", prefix, tag, msg);
    if (n > 0) {
        zx_debug_write(out, (size_t)n);
    }
}

static inline uint64_t align_page(uint64_t sz) {
    return (sz + 4095ULL) & ~4095ULL;
}

static inline void cpu_relax_pause(void) {
#if defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#endif
}

/* ==============================================================================
 * Driver Global State
 * ============================================================================== */

static zx_handle_t g_server_ch     = ZX_HANDLE_INVALID;
static zx_handle_t g_root_resource = ZX_HANDLE_INVALID;
static zx_handle_t g_bti           = ZX_HANDLE_INVALID;

static virtio_pci_dev_t             g_pci_dev;
static volatile virtio_pci_common_cfg_t* g_common_cfg = NULL;
static uintptr_t                    g_doorbell_vaddr  = 0;
static volatile virtio_net_config_t* g_net_cfg        = NULL;

static uint8_t  g_mac[6]   = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static uint32_t g_mtu      = 1500u;
static uint32_t g_features = 0;

/* Split Virtqueue state */
typedef struct net_vq {
    uint16_t             queue_idx;
    uint16_t             queue_size;
    uint16_t             notify_off;
    uint16_t             last_used_idx;
    uint16_t             avail_idx;
    zx_handle_t          vq_pmt;
    zx_vaddr_t           vq_vaddr;
    size_t               vq_bytes;
    volatile vring_desc_t*  desc;
    volatile vring_avail_t* avail;
    volatile vring_used_t*  used;
} net_vq_t;

static net_vq_t g_rx_vq;
static net_vq_t g_tx_vq;

/* Contiguous DMA buffer pools (RX + TX) */
static zx_handle_t g_rx_buf_pmt   = ZX_HANDLE_INVALID;
static zx_vaddr_t  g_rx_buf_vaddr = 0;
static zx_paddr_t  g_rx_buf_paddr = 0;
static size_t      g_rx_buf_bytes = 0;

static zx_handle_t g_tx_buf_pmt   = ZX_HANDLE_INVALID;
static zx_vaddr_t  g_tx_buf_vaddr = 0;
static zx_paddr_t  g_tx_buf_paddr = 0;
static size_t      g_tx_buf_bytes = 0;
static uint32_t    g_tx_in_flight = 0;
static uint16_t    g_tx_next_slot = 0;

/* ==============================================================================
 * Virtqueue Setup & Doorbell Helpers
 * ============================================================================== */

static inline void vq_notify(const net_vq_t* vq) {
    __sync_synchronize();
    uintptr_t db = g_doorbell_vaddr + ((uintptr_t)vq->notify_off * (uintptr_t)g_pci_dev.notify_mult);
    *(volatile uint16_t*)db = vq->queue_idx;
    __sync_synchronize();
}

static zx_status_t setup_virtqueue(net_vq_t* vq, uint16_t qidx) {
    memset(vq, 0, sizeof(*vq));
    vq->queue_idx = qidx;
    vq->vq_pmt    = ZX_HANDLE_INVALID;

    g_common_cfg->queue_select = qidx;
    __sync_synchronize();

    uint16_t qsz = g_common_cfg->queue_size;
    if (qsz == 0) {
        log_status(STATUS_FAIL, "virtio_net", "Queue %u unavailable on device.", qidx);
        return ZX_ERR_NOT_FOUND;
    }
    if (qsz > 128u) {
        qsz = 128u;
        g_common_cfg->queue_size = qsz;
    }
    vq->queue_size = qsz;
    vq->notify_off = g_common_cfg->queue_notify_off;

    size_t vq_bytes = 16384u;
    zx_handle_t vmo = ZX_HANDLE_INVALID;
    zx_status_t st = zx_vmo_create_contiguous(g_bti, vq_bytes, 0, &vmo);
    if (st != ZX_OK) {
        return st;
    }

    zx_paddr_t paddr = 0;
    st = zx_bti_pin(g_bti, ZX_BTI_PERM_READ | ZX_BTI_PERM_WRITE | ZX_BTI_CONTIGUOUS,
                    vmo, 0, vq_bytes, &paddr, 1, &vq->vq_pmt);
    if (st != ZX_OK) {
        zx_handle_close(vmo);
        return st;
    }

    zx_vaddr_t vaddr = 0;
    st = zx_vmar_map(zx_vmar_root_self(), ZX_VM_PERM_READ | ZX_VM_PERM_WRITE, 0, vmo, 0, vq_bytes, &vaddr);
    zx_handle_close(vmo);
    if (st != ZX_OK) {
        zx_pmt_unpin(vq->vq_pmt);
        vq->vq_pmt = ZX_HANDLE_INVALID;
        return st;
    }
    memset((void*)vaddr, 0, vq_bytes);

    vq->vq_vaddr = vaddr;
    vq->vq_bytes = vq_bytes;

    size_t desc_bytes  = sizeof(vring_desc_t) * qsz;
    size_t avail_off   = desc_bytes;
    size_t avail_bytes = sizeof(uint16_t) * (3u + qsz);
    size_t used_off    = (avail_off + avail_bytes + 4095u) & ~4095u;

    vq->desc  = (volatile vring_desc_t*)(vaddr);
    vq->avail = (volatile vring_avail_t*)(vaddr + avail_off);
    vq->used  = (volatile vring_used_t*)(vaddr + used_off);

    uint64_t desc_pa  = paddr;
    uint64_t avail_pa = paddr + avail_off;
    uint64_t used_pa  = paddr + used_off;

    g_common_cfg->queue_desc   = desc_pa;
    g_common_cfg->queue_driver = avail_pa;
    g_common_cfg->queue_device = used_pa;
    __sync_synchronize();

    g_common_cfg->queue_enable = 1;
    __sync_synchronize();
    return ZX_OK;
}

static zx_status_t alloc_dma_pool(size_t bytes, zx_handle_t* out_pmt,
                                  zx_vaddr_t* out_vaddr, zx_paddr_t* out_paddr) {
    size_t aligned = (size_t)align_page(bytes);
    zx_handle_t vmo = ZX_HANDLE_INVALID;
    zx_status_t st = zx_vmo_create_contiguous(g_bti, aligned, 0, &vmo);
    if (st != ZX_OK) return st;

    st = zx_bti_pin(g_bti, ZX_BTI_PERM_READ | ZX_BTI_PERM_WRITE | ZX_BTI_CONTIGUOUS,
                    vmo, 0, aligned, out_paddr, 1, out_pmt);
    if (st != ZX_OK) {
        zx_handle_close(vmo);
        return st;
    }

    st = zx_vmar_map(zx_vmar_root_self(), ZX_VM_PERM_READ | ZX_VM_PERM_WRITE, 0, vmo, 0, aligned, out_vaddr);
    zx_handle_close(vmo);
    if (st != ZX_OK) {
        zx_pmt_unpin(*out_pmt);
        *out_pmt = ZX_HANDLE_INVALID;
        return st;
    }
    memset((void*)(*out_vaddr), 0, aligned);
    return ZX_OK;
}

/* ==============================================================================
 * Hardware Initialization & Cleanup
 * ============================================================================== */

static void post_rx_descriptor(uint16_t slot) {
    uint64_t pa = g_rx_buf_paddr + ((uint64_t)slot * NET_BUF_STRIDE);
    g_rx_vq.desc[slot].addr  = pa;
    g_rx_vq.desc[slot].len   = NET_BUF_STRIDE;
    g_rx_vq.desc[slot].flags = VRING_DESC_F_WRITE;
    g_rx_vq.desc[slot].next  = 0;

    uint16_t ring_idx = g_rx_vq.avail_idx % g_rx_vq.queue_size;
    g_rx_vq.avail->ring[ring_idx] = slot;
    __sync_synchronize();
    g_rx_vq.avail_idx++;
    g_rx_vq.avail->idx = g_rx_vq.avail_idx;
}

static zx_status_t init_virtio_net_device(void) {
    uint64_t ecam_phys = pci_get_default_ecam_base();
    if (ecam_phys == 0) {
        log_status(STATUS_FAIL, "virtio_net", "Unsupported architecture for ECAM.");
        return ZX_ERR_NOT_SUPPORTED;
    }

    zx_handle_t ecam_vmo = ZX_HANDLE_INVALID;
    zx_status_t st = zx_vmo_create_physical(g_root_resource, ecam_phys, PCI_ECAM_SIZE_16_BUSES, &ecam_vmo);
    if (st != ZX_OK) {
        log_status(STATUS_FAIL, "virtio_net", "Failed to create ECAM physical VMO (%d).", st);
        return st;
    }

    zx_vaddr_t ecam_vaddr = 0;
    st = zx_vmar_map(zx_vmar_root_self(),
                     ZX_VM_PERM_READ | ZX_VM_PERM_WRITE | ZX_VM_MAP_RANGE,
                     0, ecam_vmo, 0, PCI_ECAM_SIZE_16_BUSES, &ecam_vaddr);
    zx_handle_close(ecam_vmo);
    if (st != ZX_OK) {
        log_status(STATUS_FAIL, "virtio_net", "Failed to map ECAM window (%d).", st);
        return st;
    }

    if (!pci_find_virtio_device(ecam_vaddr, 16, VIRTIO_PCI_DEV_NET_MODERN, &g_pci_dev) &&
        !pci_find_virtio_device(ecam_vaddr, 16, VIRTIO_PCI_DEV_NET_LEGACY, &g_pci_dev)) {
        log_status(STATUS_FAIL, "virtio_net", "No VirtIO-Net device found on PCIe bus.");
        return ZX_ERR_NOT_FOUND;
    }

    log_status(STATUS_OKAY, "virtio_net", "Bound to PCI %02x:%02x.%x (Vendor: 0x%04x, Device: 0x%04x).",
               g_pci_dev.bus, g_pci_dev.dev, g_pci_dev.func, g_pci_dev.vendor_id, g_pci_dev.device_id);

    uint8_t bars_to_map[4] = { g_pci_dev.common_bar, g_pci_dev.notify_bar, g_pci_dev.isr_bar, g_pci_dev.device_bar };
    for (int i = 0; i < 4; ++i) {
        uint8_t b = bars_to_map[i];
        if (b > 5 || g_pci_dev.bars[b].vaddr != 0) continue;

        uint64_t bar_phys = g_pci_dev.bars[b].phys_addr;
        if (bar_phys == 0) {
            log_status(STATUS_FAIL, "virtio_net", "BAR %u has invalid physical address 0.", b);
            return ZX_ERR_BAD_STATE;
        }
        uint64_t bar_size = g_pci_dev.bars[b].size ? g_pci_dev.bars[b].size : 65536u;
        uint64_t map_size = align_page(bar_size);

        zx_handle_t bar_vmo = ZX_HANDLE_INVALID;
        st = zx_vmo_create_physical(g_root_resource, bar_phys, map_size, &bar_vmo);
        if (st != ZX_OK) return st;

        zx_vaddr_t bar_vaddr = 0;
        st = zx_vmar_map(zx_vmar_root_self(),
                         ZX_VM_PERM_READ | ZX_VM_PERM_WRITE | ZX_VM_MAP_RANGE,
                         0, bar_vmo, 0, map_size, &bar_vaddr);
        zx_handle_close(bar_vmo);
        if (st != ZX_OK) return st;

        g_pci_dev.bars[b].vaddr = bar_vaddr;
    }

    g_common_cfg     = (volatile virtio_pci_common_cfg_t*)(g_pci_dev.bars[g_pci_dev.common_bar].vaddr + g_pci_dev.common_offset);
    g_doorbell_vaddr = g_pci_dev.bars[g_pci_dev.notify_bar].vaddr + g_pci_dev.notify_offset;
    g_net_cfg        = (volatile virtio_net_config_t*)(g_pci_dev.bars[g_pci_dev.device_bar].vaddr + g_pci_dev.device_offset);

    /* 1. Reset & Acknowledge */
    g_common_cfg->device_status = VIRTIO_STATUS_DEVICE_RESET;
    __sync_synchronize();
    g_common_cfg->device_status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER;
    __sync_synchronize();

    /* 2. Feature negotiation (VIRTIO_F_VERSION_1 + MAC + STATUS) */
    g_common_cfg->device_feature_select = 0;
    __sync_synchronize();
    uint32_t dev_feat_0 = g_common_cfg->device_feature;
    uint32_t drv_feat_0 = dev_feat_0 & (VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS);
    g_features = drv_feat_0;

    g_common_cfg->driver_feature_select = 0;
    g_common_cfg->driver_feature = drv_feat_0;

    g_common_cfg->device_feature_select = 1;
    __sync_synchronize();
    uint32_t dev_feat_1 = g_common_cfg->device_feature;
    g_common_cfg->driver_feature_select = 1;
    g_common_cfg->driver_feature = (dev_feat_1 & 1u); /* VIRTIO_F_VERSION_1 */
    __sync_synchronize();

    g_common_cfg->device_status |= VIRTIO_STATUS_FEATURES_OK;
    __sync_synchronize();
    if (!(g_common_cfg->device_status & VIRTIO_STATUS_FEATURES_OK)) {
        log_status(STATUS_FAIL, "virtio_net", "VirtIO-Net rejected feature negotiation.");
        return ZX_ERR_NOT_SUPPORTED;
    }

    /* Read hardware MAC address */
    if ((drv_feat_0 & VIRTIO_NET_F_MAC) && g_net_cfg != NULL) {
        for (int i = 0; i < 6; ++i) {
            g_mac[i] = g_net_cfg->mac[i];
        }
    }

    if (g_bti == ZX_HANDLE_INVALID) {
        log_status(STATUS_FAIL, "virtio_net", "Missing BTI handle (PA_USER1).");
        return ZX_ERR_BAD_HANDLE;
    }

    /* 3. Set up RX (Queue 0) and TX (Queue 1) virtqueues */
    st = setup_virtqueue(&g_rx_vq, 0);
    if (st != ZX_OK) return st;
    st = setup_virtqueue(&g_tx_vq, 1);
    if (st != ZX_OK) return st;

    /* 4. Allocate contiguous RX and TX packet buffer pools */
    g_rx_buf_bytes = NET_NUM_RX_BUFS * NET_BUF_STRIDE;
    st = alloc_dma_pool(g_rx_buf_bytes, &g_rx_buf_pmt, &g_rx_buf_vaddr, &g_rx_buf_paddr);
    if (st != ZX_OK) return st;

    g_tx_buf_bytes = NET_NUM_TX_BUFS * NET_BUF_STRIDE;
    st = alloc_dma_pool(g_tx_buf_bytes, &g_tx_buf_pmt, &g_tx_buf_vaddr, &g_tx_buf_paddr);
    if (st != ZX_OK) return st;

    /* 5. Mark DRIVER_OK */
    g_common_cfg->device_status |= VIRTIO_STATUS_DRIVER_OK;
    __sync_synchronize();

    /* 6. Pre-populate RX virtqueue with receive buffers */
    uint16_t rx_count = (g_rx_vq.queue_size < NET_NUM_RX_BUFS) ? g_rx_vq.queue_size : (uint16_t)NET_NUM_RX_BUFS;
    for (uint16_t s = 0; s < rx_count; ++s) {
        post_rx_descriptor(s);
    }
    vq_notify(&g_rx_vq);

    log_status(STATUS_OKAY, "virtio_net",
               "VirtIO-Net ready (MAC %02x:%02x:%02x:%02x:%02x:%02x, MTU %u, RX=%u, TX=%u).",
               g_mac[0], g_mac[1], g_mac[2], g_mac[3], g_mac[4], g_mac[5],
               g_mtu, rx_count, (unsigned)NET_NUM_TX_BUFS);
    return ZX_OK;
}

static void cleanup_virtio_net_device(void) {
    if (g_common_cfg) {
        g_common_cfg->device_status = VIRTIO_STATUS_DEVICE_RESET;
        __sync_synchronize();
    }
    if (g_rx_buf_pmt != ZX_HANDLE_INVALID) {
        zx_pmt_unpin(g_rx_buf_pmt);
        g_rx_buf_pmt = ZX_HANDLE_INVALID;
    }
    if (g_tx_buf_pmt != ZX_HANDLE_INVALID) {
        zx_pmt_unpin(g_tx_buf_pmt);
        g_tx_buf_pmt = ZX_HANDLE_INVALID;
    }
    if (g_rx_vq.vq_pmt != ZX_HANDLE_INVALID) {
        zx_pmt_unpin(g_rx_vq.vq_pmt);
        g_rx_vq.vq_pmt = ZX_HANDLE_INVALID;
    }
    if (g_tx_vq.vq_pmt != ZX_HANDLE_INVALID) {
        zx_pmt_unpin(g_tx_vq.vq_pmt);
        g_tx_vq.vq_pmt = ZX_HANDLE_INVALID;
    }
}

/* ==============================================================================
 * Packet TX & RX Datapath
 * ============================================================================== */

static void reclaim_tx_completions(void) {
    __sync_synchronize();
    while (g_tx_vq.last_used_idx != g_tx_vq.used->idx) {
        g_tx_vq.last_used_idx++;
        if (g_tx_in_flight > 0) {
            g_tx_in_flight--;
        }
    }
}

static zx_status_t transmit_ethernet_frame(const uint8_t* frame, uint32_t len) {
    if (!frame || len == 0 || len > NET_MAX_FRAME_LEN) {
        return ZX_ERR_INVALID_ARGS;
    }

    reclaim_tx_completions();

    /* If TX ring is temporarily full, wait briefly for hardware to finish */
    uint16_t max_slots = (g_tx_vq.queue_size < NET_NUM_TX_BUFS) ? g_tx_vq.queue_size : (uint16_t)NET_NUM_TX_BUFS;
    for (int spin = 0; g_tx_in_flight >= max_slots && spin < 2000; ++spin) {
        cpu_relax_pause();
        reclaim_tx_completions();
    }
    if (g_tx_in_flight >= max_slots) {
        return ZX_ERR_SHOULD_WAIT;
    }

    uint16_t slot = g_tx_next_slot;
    g_tx_next_slot = (uint16_t)((g_tx_next_slot + 1u) % max_slots);

    uint8_t* dst = (uint8_t*)(g_tx_buf_vaddr + ((uintptr_t)slot * NET_BUF_STRIDE));
    memset(dst, 0, sizeof(virtio_net_hdr_v1_t));
    memcpy(dst + sizeof(virtio_net_hdr_v1_t), frame, len);

    uint64_t pa = g_tx_buf_paddr + ((uint64_t)slot * NET_BUF_STRIDE);
    g_tx_vq.desc[slot].addr  = pa;
    g_tx_vq.desc[slot].len   = (uint32_t)(sizeof(virtio_net_hdr_v1_t) + len);
    g_tx_vq.desc[slot].flags = 0;
    g_tx_vq.desc[slot].next  = 0;

    uint16_t ring_idx = g_tx_vq.avail_idx % g_tx_vq.queue_size;
    g_tx_vq.avail->ring[ring_idx] = slot;
    __sync_synchronize();
    g_tx_vq.avail_idx++;
    g_tx_vq.avail->idx = g_tx_vq.avail_idx;
    g_tx_in_flight++;

    vq_notify(&g_tx_vq);
    return ZX_OK;
}

static bool poll_and_push_rx(zx_handle_t client_ch) {
    bool pushed = false;
    __sync_synchronize();
    while (g_rx_vq.last_used_idx != g_rx_vq.used->idx) {
        uint16_t used_slot = g_rx_vq.last_used_idx % g_rx_vq.queue_size;
        uint32_t desc_id   = g_rx_vq.used->ring[used_slot].id;
        uint32_t total_len = g_rx_vq.used->ring[used_slot].len;
        g_rx_vq.last_used_idx++;

        if (desc_id < NET_NUM_RX_BUFS && total_len > sizeof(virtio_net_hdr_v1_t)) {
            uint32_t frame_len = total_len - (uint32_t)sizeof(virtio_net_hdr_v1_t);
            if (frame_len <= NET_MAX_FRAME_LEN && client_ch != ZX_HANDLE_INVALID) {
                uint8_t msg[sizeof(iris_msg_hdr_t) + NET_MAX_FRAME_LEN] __attribute__((aligned(8)));
                iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)msg;
                iris_msg_hdr_init(hdr, IRIS_PROTO_DRIVER, IRIS_NET_DRV_EVT_RX, 0, frame_len);
                const uint8_t* src = (const uint8_t*)(g_rx_buf_vaddr + ((uintptr_t)desc_id * NET_BUF_STRIDE));
                memcpy(msg + sizeof(iris_msg_hdr_t), src + sizeof(virtio_net_hdr_v1_t), frame_len);
                (void)zx_channel_write(client_ch, 0, msg, (uint32_t)(sizeof(iris_msg_hdr_t) + frame_len), NULL, 0);
                pushed = true;
            }
        }

        if (desc_id < NET_NUM_RX_BUFS) {
            post_rx_descriptor((uint16_t)desc_id);
        }
    }

    if (pushed) {
        vq_notify(&g_rx_vq);
    }
    return pushed;
}

/* ==============================================================================
 * Main IPC & Polling Loop
 * ============================================================================== */

static void run_ipc_server(void) {
    uint8_t msg_buf[sizeof(iris_msg_hdr_t) + NET_MAX_FRAME_LEN + 64] __attribute__((aligned(8)));
    zx_handle_t in_hnds[4];
    bool running = true;

    while (running) {
        /* 1. Drain any incoming Ethernet frames from VirtIO RX virtqueue */
        bool did_rx = poll_and_push_rx(g_server_ch);
        reclaim_tx_completions();

        /* 2. Drain any pending IPC commands from iris_netstack */
        bool did_ipc = false;
        for (;;) {
            uint32_t ab = 0, ah = 0;
            zx_status_t st = zx_channel_read(g_server_ch, 0, msg_buf, in_hnds,
                                             sizeof(msg_buf), 4, &ab, &ah);
            if (st == ZX_ERR_SHOULD_WAIT) {
                break;
            }
            if (st != ZX_OK) {
                running = false;
                break;
            }
            did_ipc = true;
            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                if (in_hnds[hi] != ZX_HANDLE_INVALID) zx_handle_close(in_hnds[hi]);
            }
            if (ab < sizeof(iris_msg_hdr_t)) {
                continue;
            }

            const iris_msg_hdr_t* req = (const iris_msg_hdr_t*)msg_buf;
            if (req->magic != IRIS_IPC_MAGIC) {
                continue;
            }

            if (req->protocol == IRIS_PROTO_SYSTEM) {
                if (req->opcode == IRIS_SYS_OP_SHUTDOWN) {
                    iris_msg_hdr_t rep;
                    iris_msg_hdr_init_reply(&rep, req, ZX_OK, 0);
                    zx_channel_write(g_server_ch, 0, &rep, sizeof(rep), NULL, 0);
                    running = false;
                    break;
                } else if (req->opcode == IRIS_SYS_OP_PING) {
                    iris_msg_hdr_t rep;
                    iris_msg_hdr_init(&rep, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_PONG, req->txid, 0);
                    zx_channel_write(g_server_ch, 0, &rep, sizeof(rep), NULL, 0);
                }
                continue;
            }

            if (req->protocol != IRIS_PROTO_DRIVER) {
                continue;
            }

            switch (req->opcode) {
                case IRIS_NET_DRV_OP_GET_INFO: {
                    uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_net_drv_info_t)] __attribute__((aligned(8)));
                    iris_msg_hdr_t* rep = (iris_msg_hdr_t*)rep_buf;
                    iris_net_drv_info_t* info = (iris_net_drv_info_t*)(rep_buf + sizeof(iris_msg_hdr_t));
                    memset(info, 0, sizeof(*info));
                    memcpy(info->mac, g_mac, 6);
                    info->link_up = 1;
                    if ((g_features & VIRTIO_NET_F_STATUS) && g_net_cfg != NULL) {
                        info->link_up = (g_net_cfg->status & VIRTIO_NET_S_LINK_UP) ? 1u : 0u;
                    }
                    info->mtu      = g_mtu;
                    info->features = g_features;
                    iris_msg_hdr_init_reply(rep, req, ZX_OK, sizeof(*info));
                    zx_channel_write(g_server_ch, 0, rep_buf, sizeof(rep_buf), NULL, 0);
                    break;
                }

                case IRIS_NET_DRV_OP_TX: {
                    if (ab >= sizeof(iris_msg_hdr_t) + req->payload_len && req->payload_len > 0) {
                        const uint8_t* frame = msg_buf + sizeof(iris_msg_hdr_t);
                        (void)transmit_ethernet_frame(frame, req->payload_len);
                    }
                    break;
                }

                default: {
                    iris_msg_hdr_t rep;
                    iris_msg_hdr_init_reply(&rep, req, ZX_ERR_NOT_SUPPORTED, 0);
                    zx_channel_write(g_server_ch, 0, &rep, sizeof(rep), NULL, 0);
                    break;
                }
            }
        }

        if (!running) break;

        if (!did_rx && !did_ipc) {
            /* Wait up to 2 ms on IPC channel so RX frames are picked up promptly without burning CPU */
            zx_signals_t obs = 0;
            zx_status_t wst = zx_object_wait_one(g_server_ch,
                                                 ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                                                 zx_deadline_after(ZX_MSEC(2)),
                                                 &obs);
            if (wst == ZX_OK && (obs & ZX_CHANNEL_PEER_CLOSED) && !(obs & ZX_CHANNEL_READABLE)) {
                running = false;
            }
        }
    }
}

int main(void) {
    g_server_ch     = zx_take_startup_handle(PA_HND(PA_USER0, 0));
    g_root_resource = zx_take_startup_handle(PA_HND(PA_RESOURCE, 0));
    g_bti           = zx_take_startup_handle(PA_HND(PA_USER1, 0));

    if (g_server_ch == ZX_HANDLE_INVALID || g_root_resource == ZX_HANDLE_INVALID) {
        log_status(STATUS_FAIL, "virtio_net", "Missing required startup handles.");
        return 1;
    }

    if (init_virtio_net_device() != ZX_OK) {
        cleanup_virtio_net_device();
        return 1;
    }

    run_ipc_server();
    cleanup_virtio_net_device();
    return 0;
}
