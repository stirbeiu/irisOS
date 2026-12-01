/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: servers/iris_fshost/src/ufs_io.c
 * Purpose: Block-device I/O adapter connecting FreeBSD libufs read/write hooks
 *          to irisOS IPC block channels (IRIS_PROTO_DRIVER / iris_msg_hdr_t).
 *
 * Licensing: BSD 2-Clause / MIT (Zone 1 Permissive).
 */

#include <sys/cdefs.h>
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/disk.h>
#include <sys/disklabel.h>
#include <sys/stat.h>

#include <ufs/ufs/extattr.h>
#include <ufs/ufs/quota.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/dinode.h>
#include <ufs/ffs/fs.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libufs.h>
#include "servers/iris_fshost/include/ufs_io.h"

#ifndef IRIS_HOST_BUILD
#include <zircon/types.h>
#include <zircon/process.h>
#include <zircon/syscalls.h>
#include <iris/ipc.h>
#include <iris/blk_ring.h>

typedef struct iris_ufs_blk_dev {
    bool                     in_use;
    bool                     read_only;
    zx_handle_t              channel;
    uint64_t                 start_lba;
    uint64_t                 sector_count;
    iris_ufs_custom_read_fn  custom_read;
    iris_ufs_custom_write_fn custom_write;
    iris_ufs_custom_flush_fn custom_flush;
    /* Zero-copy 256 KB shared VMO + zx_fifo_t ring (optional fast path) */
    zx_handle_t              ring_vmo;
    zx_vaddr_t               ring_vaddr;
    uint64_t                 ring_vmo_size;
    zx_handle_t              ring_fifo;
    uint32_t                 ring_req_id;
} iris_ufs_blk_dev_t;

static iris_ufs_blk_dev_t g_ufs_devs[IRIS_UFS_MAX_DEVS];
static uint32_t g_ufs_txid = 5000u;

/* ==============================================================================
 * 4 MB Write-Through LRU Block Cache (1024 x 4 KB blocks, O(1) hash lookup)
 *  - Reads hit RAM directly with 0 IPCs and 0 disk I/O.
 *  - Writes strictly write-through to disk first, then update cached blocks
 *    in-place so persistence across reboots is 100% guaranteed.
 * ============================================================================== */

#define UFS_CACHE_BLK_SZ        4096u
#define UFS_CACHE_BLK_SECTORS   (UFS_CACHE_BLK_SZ / IRIS_UFS_SECTOR_SZ) /* 8 sectors */
#define UFS_CACHE_SLOTS         1024u  /* 4 MB total cache */
#define UFS_CACHE_HASH_BUCKETS  2048u  /* Power of 2 */

typedef struct ufs_cache_slot {
    bool     valid;
    int      dev_id;
    uint64_t blk_idx;     /* 4 KB block index relative to device start */
    uint32_t last_used;
    int32_t  hash_next;   /* Next slot index in hash chain, or -1 */
} ufs_cache_slot_t;

static ufs_cache_slot_t g_cache_meta[UFS_CACHE_SLOTS];
static int32_t          g_cache_hash[UFS_CACHE_HASH_BUCKETS];
static uint8_t*         g_cache_data = NULL;
static bool             g_cache_inited = false;
static uint32_t         g_cache_clock = 1u;
static uint32_t         g_cache_evict_hand = 0u;

static void ufs_cache_init_once(void) {
    if (g_cache_inited) return;
    g_cache_inited = true;
    for (uint32_t i = 0; i < UFS_CACHE_HASH_BUCKETS; ++i) {
        g_cache_hash[i] = -1;
    }
    g_cache_data = (uint8_t*)malloc((size_t)UFS_CACHE_SLOTS * UFS_CACHE_BLK_SZ);
}

static inline uint32_t ufs_cache_bucket(int dev_id, uint64_t blk_idx) {
    uint64_t h = (blk_idx * 2654435761ULL) ^ ((uint64_t)(uint32_t)dev_id * 11400714819323198485ULL);
    return (uint32_t)(h & (UFS_CACHE_HASH_BUCKETS - 1u));
}

static void ufs_cache_hash_remove(int32_t slot_idx) {
    if (!g_cache_meta[slot_idx].valid) return;
    uint32_t b = ufs_cache_bucket(g_cache_meta[slot_idx].dev_id, g_cache_meta[slot_idx].blk_idx);
    int32_t* pp = &g_cache_hash[b];
    while (*pp >= 0) {
        if (*pp == slot_idx) {
            *pp = g_cache_meta[slot_idx].hash_next;
            g_cache_meta[slot_idx].hash_next = -1;
            return;
        }
        pp = &g_cache_meta[*pp].hash_next;
    }
}

static int32_t ufs_cache_find(int dev_id, uint64_t blk_idx) {
    if (!g_cache_data) return -1;
    uint32_t b = ufs_cache_bucket(dev_id, blk_idx);
    int32_t cur = g_cache_hash[b];
    while (cur >= 0) {
        if (g_cache_meta[cur].valid &&
            g_cache_meta[cur].dev_id == dev_id &&
            g_cache_meta[cur].blk_idx == blk_idx) {
            g_cache_meta[cur].last_used = g_cache_clock++;
            return cur;
        }
        cur = g_cache_meta[cur].hash_next;
    }
    return -1;
}

static int32_t ufs_cache_insert(int dev_id, uint64_t blk_idx, const uint8_t* data) {
    if (!g_cache_data) return -1;
    int32_t existing = ufs_cache_find(dev_id, blk_idx);
    if (existing >= 0) {
        memcpy(g_cache_data + ((size_t)existing * UFS_CACHE_BLK_SZ), data, UFS_CACHE_BLK_SZ);
        return existing;
    }

    /* Pick an invalid slot or approximate-LRU victim via clock scan */
    int32_t victim = (int32_t)g_cache_evict_hand;
    uint32_t oldest = UINT32_MAX;
    for (uint32_t probe = 0; probe < 16u; ++probe) {
        uint32_t idx = (g_cache_evict_hand + probe) & (UFS_CACHE_SLOTS - 1u);
        if (!g_cache_meta[idx].valid) {
            victim = (int32_t)idx;
            break;
        }
        if (g_cache_meta[idx].last_used < oldest) {
            oldest = g_cache_meta[idx].last_used;
            victim = (int32_t)idx;
        }
    }
    g_cache_evict_hand = ((uint32_t)victim + 1u) & (UFS_CACHE_SLOTS - 1u);

    if (g_cache_meta[victim].valid) {
        ufs_cache_hash_remove(victim);
    }

    uint32_t b = ufs_cache_bucket(dev_id, blk_idx);
    g_cache_meta[victim].valid     = true;
    g_cache_meta[victim].dev_id    = dev_id;
    g_cache_meta[victim].blk_idx   = blk_idx;
    g_cache_meta[victim].last_used = g_cache_clock++;
    g_cache_meta[victim].hash_next = g_cache_hash[b];
    g_cache_hash[b]                = victim;
    memcpy(g_cache_data + ((size_t)victim * UFS_CACHE_BLK_SZ), data, UFS_CACHE_BLK_SZ);
    return victim;
}

static void ufs_cache_invalidate_dev(int dev_id) {
    if (!g_cache_inited) return;
    for (uint32_t i = 0; i < UFS_CACHE_SLOTS; ++i) {
        if (g_cache_meta[i].valid && g_cache_meta[i].dev_id == dev_id) {
            ufs_cache_hash_remove((int32_t)i);
            g_cache_meta[i].valid = false;
        }
    }
}

static void dev_try_attach_ring(iris_ufs_blk_dev_t* dev) {
    if (!dev || dev->channel == ZX_HANDLE_INVALID || dev->ring_fifo != ZX_HANDLE_INVALID) return;
    uint64_t sz = IRIS_BLK_RING_DEFAULT_VMO;
    zx_handle_t vmo = ZX_HANDLE_INVALID;
    if (zx_vmo_create(sz, 0, &vmo) != ZX_OK || vmo == ZX_HANDLE_INVALID) return;

    zx_vaddr_t va = 0;
    if (zx_vmar_map(zx_vmar_root_self(), ZX_VM_PERM_READ | ZX_VM_PERM_WRITE,
                    0, vmo, 0, sz, &va) != ZX_OK || va == 0) {
        zx_handle_close(vmo);
        return;
    }

    zx_handle_t dup_vmo = ZX_HANDLE_INVALID;
    if (zx_handle_duplicate(vmo, ZX_RIGHT_SAME_RIGHTS, &dup_vmo) != ZX_OK) {
        zx_vmar_unmap(zx_vmar_root_self(), va, sz);
        zx_handle_close(vmo);
        return;
    }

    uint8_t req_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_blk_attach_vmo_req_t)] __attribute__((aligned(8)));
    iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)req_buf;
    iris_blk_attach_vmo_req_t* areq = (iris_blk_attach_vmo_req_t*)(req_buf + sizeof(iris_msg_hdr_t));
    iris_msg_hdr_init(hdr, IRIS_PROTO_DRIVER, IRIS_BLK_OP_ATTACH_VMO, g_ufs_txid++, sizeof(*areq));
    areq->vmo_size = sz;

    if (zx_channel_write(dev->channel, 0, req_buf, sizeof(req_buf), &dup_vmo, 1) != ZX_OK) {
        zx_handle_close(dup_vmo);
        zx_vmar_unmap(zx_vmar_root_self(), va, sz);
        zx_handle_close(vmo);
        return;
    }

    zx_signals_t obs = 0;
    if (zx_object_wait_one(dev->channel, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                           ZX_TIME_INFINITE, &obs) != ZX_OK || !(obs & ZX_CHANNEL_READABLE)) {
        zx_vmar_unmap(zx_vmar_root_self(), va, sz);
        zx_handle_close(vmo);
        return;
    }

    uint8_t rep_buf[128] __attribute__((aligned(8)));
    zx_handle_t fifo = ZX_HANDLE_INVALID;
    uint32_t act_b = 0, act_h = 0;
    zx_status_t rst = zx_channel_read(dev->channel, 0, rep_buf, &fifo, sizeof(rep_buf), 1, &act_b, &act_h);
    if (rst == ZX_OK && act_b >= sizeof(iris_msg_hdr_t) &&
        ((const iris_msg_hdr_t*)rep_buf)->status == ZX_OK && act_h >= 1 && fifo != ZX_HANDLE_INVALID) {
        dev->ring_vmo      = vmo;
        dev->ring_vaddr    = va;
        dev->ring_vmo_size = sz;
        dev->ring_fifo     = fifo;
        dev->ring_req_id   = 1u;
        return;
    }

    if (fifo != ZX_HANDLE_INVALID) zx_handle_close(fifo);
    zx_vmar_unmap(zx_vmar_root_self(), va, sz);
    zx_handle_close(vmo);
}

static zx_status_t dev_ring_op(iris_ufs_blk_dev_t* dev, uint32_t op, uint64_t abs_lba, uint32_t count) {
    iris_blk_fifo_entry_t req;
    memset(&req, 0, sizeof(req));
    req.opcode       = op;
    req.req_id       = dev->ring_req_id++;
    req.start_sector = abs_lba;
    req.num_sectors  = count;
    req.vmo_offset   = 0;

    size_t actual = 0;
    zx_status_t st = zx_fifo_write(dev->ring_fifo, sizeof(req), &req, 1, &actual);
    if (st != ZX_OK || actual != 1) return (st != ZX_OK) ? st : ZX_ERR_IO;

    zx_signals_t obs = 0;
    st = zx_object_wait_one(dev->ring_fifo, ZX_FIFO_READABLE | ZX_FIFO_PEER_CLOSED, ZX_TIME_INFINITE, &obs);
    if (st != ZX_OK || (obs & ZX_FIFO_PEER_CLOSED)) return ZX_ERR_PEER_CLOSED;

    iris_blk_fifo_entry_t resp;
    st = zx_fifo_read(dev->ring_fifo, sizeof(resp), &resp, 1, &actual);
    if (st != ZX_OK || actual != 1) return (st != ZX_OK) ? st : ZX_ERR_IO;
    return resp.status;
}

int iris_ufs_register_device(int dev_id,
                             zx_handle_t ipc_channel,
                             uint64_t start_lba,
                             uint64_t sector_count,
                             bool read_only) {
    if (dev_id < 0 || dev_id >= IRIS_UFS_MAX_DEVS || ipc_channel == ZX_HANDLE_INVALID) {
        return -1;
    }
    ufs_cache_init_once();
    iris_ufs_unregister_device(dev_id);
    memset(&g_ufs_devs[dev_id], 0, sizeof(g_ufs_devs[dev_id]));
    g_ufs_devs[dev_id].in_use       = true;
    g_ufs_devs[dev_id].read_only    = read_only;
    g_ufs_devs[dev_id].channel      = ipc_channel;
    g_ufs_devs[dev_id].start_lba    = start_lba;
    g_ufs_devs[dev_id].sector_count = sector_count;
    g_ufs_devs[dev_id].ring_vmo     = ZX_HANDLE_INVALID;
    g_ufs_devs[dev_id].ring_fifo    = ZX_HANDLE_INVALID;
    dev_try_attach_ring(&g_ufs_devs[dev_id]);
    return 0;
}

int iris_ufs_register_custom(int dev_id,
                             uint64_t sector_count,
                             bool read_only,
                             iris_ufs_custom_read_fn read_fn,
                             iris_ufs_custom_write_fn write_fn,
                             iris_ufs_custom_flush_fn flush_fn) {
    if (dev_id < 0 || dev_id >= IRIS_UFS_MAX_DEVS || !read_fn) {
        return -1;
    }
    ufs_cache_init_once();
    iris_ufs_unregister_device(dev_id);
    memset(&g_ufs_devs[dev_id], 0, sizeof(g_ufs_devs[dev_id]));
    g_ufs_devs[dev_id].in_use       = true;
    g_ufs_devs[dev_id].read_only    = read_only;
    g_ufs_devs[dev_id].channel      = ZX_HANDLE_INVALID;
    g_ufs_devs[dev_id].sector_count = sector_count;
    g_ufs_devs[dev_id].custom_read  = read_fn;
    g_ufs_devs[dev_id].custom_write = write_fn;
    g_ufs_devs[dev_id].custom_flush = flush_fn;
    g_ufs_devs[dev_id].ring_vmo     = ZX_HANDLE_INVALID;
    g_ufs_devs[dev_id].ring_fifo    = ZX_HANDLE_INVALID;
    return 0;
}

void iris_ufs_unregister_device(int dev_id) {
    if (dev_id < 0 || dev_id >= IRIS_UFS_MAX_DEVS) return;
    ufs_cache_invalidate_dev(dev_id);
    iris_ufs_blk_dev_t* dev = &g_ufs_devs[dev_id];
    if (dev->in_use) {
        if (dev->ring_fifo != ZX_HANDLE_INVALID) {
            zx_handle_close(dev->ring_fifo);
            dev->ring_fifo = ZX_HANDLE_INVALID;
        }
        if (dev->ring_vaddr && dev->ring_vmo_size) {
            zx_vmar_unmap(zx_vmar_root_self(), dev->ring_vaddr, dev->ring_vmo_size);
            dev->ring_vaddr = 0;
        }
        if (dev->ring_vmo != ZX_HANDLE_INVALID) {
            zx_handle_close(dev->ring_vmo);
            dev->ring_vmo = ZX_HANDLE_INVALID;
        }
    }
    memset(dev, 0, sizeof(*dev));
}

static zx_status_t ipc_read_sectors(zx_handle_t ch, uint64_t lba, uint32_t count, void* out_buf);
static zx_status_t ipc_write_sectors(zx_handle_t ch, uint64_t lba, uint32_t count, const void* in_buf);

static inline zx_status_t dev_read_sectors(iris_ufs_blk_dev_t* dev, uint64_t rel_lba, uint32_t count, void* out_buf) {
    if (dev->custom_read) return dev->custom_read(rel_lba, count, out_buf);
    if (dev->ring_fifo != ZX_HANDLE_INVALID &&
        (uint64_t)count * IRIS_UFS_SECTOR_SZ <= dev->ring_vmo_size) {
        zx_status_t st = dev_ring_op(dev, IRIS_BLK_RING_OP_READ, dev->start_lba + rel_lba, count);
        if (st == ZX_OK) {
            memcpy(out_buf, (const void*)dev->ring_vaddr, (size_t)count * IRIS_UFS_SECTOR_SZ);
        }
        return st;
    }
    return ipc_read_sectors(dev->channel, dev->start_lba + rel_lba, count, out_buf);
}

static inline zx_status_t dev_write_sectors(iris_ufs_blk_dev_t* dev, uint64_t rel_lba, uint32_t count, const void* in_buf) {
    if (dev->custom_write) return dev->custom_write(rel_lba, count, in_buf);
    if (dev->ring_fifo != ZX_HANDLE_INVALID &&
        (uint64_t)count * IRIS_UFS_SECTOR_SZ <= dev->ring_vmo_size) {
        memcpy((void*)dev->ring_vaddr, in_buf, (size_t)count * IRIS_UFS_SECTOR_SZ);
        __sync_synchronize();
        return dev_ring_op(dev, IRIS_BLK_RING_OP_WRITE, dev->start_lba + rel_lba, count);
    }
    return ipc_write_sectors(dev->channel, dev->start_lba + rel_lba, count, in_buf);
}

/**
 * @brief Issue a synchronous IRIS_BLK_OP_READ over IPC for up to 64 sectors.
 */
static zx_status_t ipc_read_sectors(zx_handle_t ch, uint64_t lba, uint32_t count, void* out_buf) {
    uint8_t req_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_blk_rw_req_t)] __attribute__((aligned(8)));
    iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)req_buf;
    iris_blk_rw_req_t* rw = (iris_blk_rw_req_t*)(req_buf + sizeof(iris_msg_hdr_t));

    iris_msg_hdr_init(hdr, IRIS_PROTO_DRIVER, IRIS_BLK_OP_READ, g_ufs_txid++, sizeof(iris_blk_rw_req_t));
    rw->start_sector = lba;
    rw->num_sectors  = count;
    rw->flags        = 0;

    zx_status_t st = zx_channel_write(ch, 0, req_buf, sizeof(req_buf), NULL, 0);
    if (st != ZX_OK) {
        return st;
    }

    zx_signals_t obs = 0;
    st = zx_object_wait_one(ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED, ZX_TIME_INFINITE, &obs);
    if (st != ZX_OK || (obs & ZX_CHANNEL_PEER_CLOSED)) {
        return ZX_ERR_PEER_CLOSED;
    }

    static uint8_t rep_buf[IRIS_IPC_MAX_MSG_BYTES] __attribute__((aligned(8)));
    uint32_t act_bytes = 0, act_handles = 0;
    st = zx_channel_read(ch, 0, rep_buf, NULL, sizeof(rep_buf), 0, &act_bytes, &act_handles);
    if (st != ZX_OK) {
        return st;
    }

    uint32_t expected_bytes = count * IRIS_UFS_SECTOR_SZ;
    if (act_bytes < sizeof(iris_msg_hdr_t)) {
        return ZX_ERR_IO;
    }
    const iris_msg_hdr_t* rep_hdr = (const iris_msg_hdr_t*)rep_buf;
    if (rep_hdr->status != ZX_OK) {
        return rep_hdr->status;
    }
    if (act_bytes < sizeof(iris_msg_hdr_t) + expected_bytes) {
        return ZX_ERR_BUFFER_TOO_SMALL;
    }

    memcpy(out_buf, rep_buf + sizeof(iris_msg_hdr_t), expected_bytes);
    return ZX_OK;
}

/**
 * @brief Issue a synchronous IRIS_BLK_OP_WRITE over IPC for up to 64 sectors.
 */
static zx_status_t ipc_write_sectors(zx_handle_t ch, uint64_t lba, uint32_t count, const void* in_buf) {
    uint32_t data_bytes = count * IRIS_UFS_SECTOR_SZ;
    uint32_t total_len = (uint32_t)(sizeof(iris_msg_hdr_t) + sizeof(iris_blk_rw_req_t) + data_bytes);
    if (total_len > IRIS_IPC_MAX_MSG_BYTES) {
        return ZX_ERR_INVALID_ARGS;
    }

    static uint8_t req_buf[IRIS_IPC_MAX_MSG_BYTES] __attribute__((aligned(8)));
    iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)req_buf;
    iris_blk_rw_req_t* rw = (iris_blk_rw_req_t*)(req_buf + sizeof(iris_msg_hdr_t));

    iris_msg_hdr_init(hdr, IRIS_PROTO_DRIVER, IRIS_BLK_OP_WRITE,
                      g_ufs_txid++, (uint32_t)sizeof(iris_blk_rw_req_t) + data_bytes);
    rw->start_sector = lba;
    rw->num_sectors  = count;
    rw->flags        = 0;
    memcpy(rw + 1, in_buf, data_bytes);

    zx_status_t st = zx_channel_write(ch, 0, req_buf, total_len, NULL, 0);
    if (st != ZX_OK) {
        return st;
    }

    zx_signals_t obs = 0;
    st = zx_object_wait_one(ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED, ZX_TIME_INFINITE, &obs);
    if (st != ZX_OK || (obs & ZX_CHANNEL_PEER_CLOSED)) {
        return ZX_ERR_PEER_CLOSED;
    }

    uint8_t rep_buf[128] __attribute__((aligned(8)));
    uint32_t act_bytes = 0, act_handles = 0;
    st = zx_channel_read(ch, 0, rep_buf, NULL, sizeof(rep_buf), 0, &act_bytes, &act_handles);
    if (st != ZX_OK || act_bytes < sizeof(iris_msg_hdr_t)) {
        return ZX_ERR_IO;
    }
    const iris_msg_hdr_t* rep_hdr = (const iris_msg_hdr_t*)rep_buf;
    return rep_hdr->status;
}

ssize_t iris_ufs_pread(int dev_id, void* buf, size_t size, off_t offset) {
    if (dev_id < 0 || dev_id >= IRIS_UFS_MAX_DEVS || !g_ufs_devs[dev_id].in_use || offset < 0) {
        errno = EBADF;
        return -1;
    }
    if (size == 0) {
        return 0;
    }

    iris_ufs_blk_dev_t* dev = &g_ufs_devs[dev_id];
    uint8_t* dst = (uint8_t*)buf;
    size_t remaining = size;
    uint64_t cur_off = (uint64_t)offset;
    uint32_t max_secs = (dev->ring_fifo != ZX_HANDLE_INVALID) ? IRIS_BLK_RING_MAX_SECTORS : 64u;

    uint8_t blk_bounce[UFS_CACHE_BLK_SZ];

    while (remaining > 0) {
        uint64_t blk_idx = cur_off / UFS_CACHE_BLK_SZ;
        uint32_t blk_off = (uint32_t)(cur_off % UFS_CACHE_BLK_SZ);
        uint64_t blk_lba = blk_idx * UFS_CACHE_BLK_SECTORS;

        if (blk_lba >= dev->sector_count) {
            errno = EIO;
            return -1;
        }

        /* 1. Fast path: 4 KB LRU cache hit (0 IPCs, 0 disk I/O) */
        int32_t hit = ufs_cache_find(dev_id, blk_idx);
        if (hit >= 0) {
            size_t chunk = UFS_CACHE_BLK_SZ - blk_off;
            if (chunk > remaining) chunk = remaining;
            memcpy(dst, g_cache_data + ((size_t)hit * UFS_CACHE_BLK_SZ) + blk_off, chunk);
            dst       += chunk;
            cur_off   += chunk;
            remaining -= chunk;
            continue;
        }

        /* 2. Large aligned sequential miss (>= 8 KB): batch-read up to 256 KB via ring */
        if (blk_off == 0 && remaining >= (UFS_CACHE_BLK_SZ * 2u)) {
            uint32_t num_blks = (uint32_t)(remaining / UFS_CACHE_BLK_SZ);
            uint32_t max_blks = max_secs / UFS_CACHE_BLK_SECTORS;
            if (num_blks > max_blks) num_blks = max_blks;
            uint32_t num_secs = num_blks * UFS_CACHE_BLK_SECTORS;
            if (blk_lba + num_secs > dev->sector_count) {
                num_secs = (uint32_t)(dev->sector_count - blk_lba);
                num_blks = num_secs / UFS_CACHE_BLK_SECTORS;
            }
            if (num_blks > 0) {
                if (dev_read_sectors(dev, blk_lba, num_blks * UFS_CACHE_BLK_SECTORS, dst) != ZX_OK) {
                    errno = EIO;
                    return -1;
                }
                for (uint32_t b = 0; b < num_blks; ++b) {
                    ufs_cache_insert(dev_id, blk_idx + b, dst + ((size_t)b * UFS_CACHE_BLK_SZ));
                }
                size_t bytes = (size_t)num_blks * UFS_CACHE_BLK_SZ;
                dst       += bytes;
                cur_off   += bytes;
                remaining -= bytes;
                continue;
            }
        }

        /* 3. Single 4 KB block miss: read aligned 4 KB block and cache it */
        uint32_t secs_avail = (dev->sector_count - blk_lba >= UFS_CACHE_BLK_SECTORS)
                                  ? UFS_CACHE_BLK_SECTORS
                                  : (uint32_t)(dev->sector_count - blk_lba);
        if (secs_avail == 0) {
            errno = EIO;
            return -1;
        }
        memset(blk_bounce, 0, sizeof(blk_bounce));
        if (dev_read_sectors(dev, blk_lba, secs_avail, blk_bounce) != ZX_OK) {
            errno = EIO;
            return -1;
        }
        if (secs_avail == UFS_CACHE_BLK_SECTORS) {
            ufs_cache_insert(dev_id, blk_idx, blk_bounce);
        }

        size_t chunk = ((size_t)secs_avail * IRIS_UFS_SECTOR_SZ) - blk_off;
        if (chunk > remaining) chunk = remaining;
        memcpy(dst, blk_bounce + blk_off, chunk);
        dst       += chunk;
        cur_off   += chunk;
        remaining -= chunk;
    }

    return (ssize_t)size;
}

ssize_t iris_ufs_pwrite(int dev_id, const void* buf, size_t size, off_t offset) {
    if (dev_id < 0 || dev_id >= IRIS_UFS_MAX_DEVS || !g_ufs_devs[dev_id].in_use || offset < 0) {
        errno = EBADF;
        return -1;
    }
    iris_ufs_blk_dev_t* dev = &g_ufs_devs[dev_id];
    if (dev->read_only) {
        errno = EROFS;
        return -1;
    }
    if (size == 0) {
        return 0;
    }

    const uint8_t* src = (const uint8_t*)buf;
    size_t remaining = size;
    uint64_t cur_off = (uint64_t)offset;
    uint32_t max_secs = (dev->ring_fifo != ZX_HANDLE_INVALID) ? IRIS_BLK_RING_MAX_SECTORS : 64u;

    uint8_t sector_bounce[IRIS_UFS_SECTOR_SZ];

    while (remaining > 0) {
        uint64_t rel_sec = cur_off / IRIS_UFS_SECTOR_SZ;
        uint32_t sec_off = (uint32_t)(cur_off % IRIS_UFS_SECTOR_SZ);

        if (rel_sec >= dev->sector_count) {
            errno = ENOSPC;
            return -1;
        }

        if (sec_off != 0 || remaining < IRIS_UFS_SECTOR_SZ) {
            if (dev_read_sectors(dev, rel_sec, 1, sector_bounce) != ZX_OK) {
                errno = EIO;
                return -1;
            }
            size_t chunk = IRIS_UFS_SECTOR_SZ - sec_off;
            if (chunk > remaining) {
                chunk = remaining;
            }
            memcpy(sector_bounce + sec_off, src, chunk);
            if (dev_write_sectors(dev, rel_sec, 1, sector_bounce) != ZX_OK) {
                errno = EIO;
                return -1;
            }
            /* Write-through cache coherence: update cached 4 KB block if resident */
            uint64_t blk_idx = cur_off / UFS_CACHE_BLK_SZ;
            int32_t hit = ufs_cache_find(dev_id, blk_idx);
            if (hit >= 0) {
                uint32_t blk_off = (uint32_t)(cur_off % UFS_CACHE_BLK_SZ);
                memcpy(g_cache_data + ((size_t)hit * UFS_CACHE_BLK_SZ) + blk_off, src, chunk);
            }
            src       += chunk;
            cur_off   += chunk;
            remaining -= chunk;
        } else {
            uint32_t num_secs = (uint32_t)(remaining / IRIS_UFS_SECTOR_SZ);
            if (num_secs > max_secs) {
                num_secs = max_secs;
            }
            if (rel_sec + num_secs > dev->sector_count) {
                num_secs = (uint32_t)(dev->sector_count - rel_sec);
            }
            if (dev_write_sectors(dev, rel_sec, num_secs, src) != ZX_OK) {
                errno = EIO;
                return -1;
            }
            size_t bytes = (size_t)num_secs * IRIS_UFS_SECTOR_SZ;
            /* Write-through cache coherence: update any cached 4 KB blocks overlapped by this write */
            size_t upd_rem = bytes;
            uint64_t upd_off = cur_off;
            const uint8_t* upd_src = src;
            while (upd_rem > 0) {
                uint64_t blk_idx = upd_off / UFS_CACHE_BLK_SZ;
                uint32_t blk_off = (uint32_t)(upd_off % UFS_CACHE_BLK_SZ);
                size_t step = UFS_CACHE_BLK_SZ - blk_off;
                if (step > upd_rem) step = upd_rem;
                int32_t hit = ufs_cache_find(dev_id, blk_idx);
                if (hit >= 0) {
                    memcpy(g_cache_data + ((size_t)hit * UFS_CACHE_BLK_SZ) + blk_off, upd_src, step);
                } else if (blk_off == 0 && step == UFS_CACHE_BLK_SZ) {
                    ufs_cache_insert(dev_id, blk_idx, upd_src);
                }
                upd_src += step;
                upd_off += step;
                upd_rem -= step;
            }
            src       += bytes;
            cur_off   += bytes;
            remaining -= bytes;
        }
    }

    return (ssize_t)size;
}

zx_status_t iris_ufs_flush_device(int dev_id) {
    if (dev_id < 0 || dev_id >= IRIS_UFS_MAX_DEVS || !g_ufs_devs[dev_id].in_use) {
        return ZX_ERR_BAD_HANDLE;
    }
    const iris_ufs_blk_dev_t* dev = &g_ufs_devs[dev_id];
    if (dev->custom_flush) {
        return dev->custom_flush();
    }
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_DRIVER, IRIS_BLK_OP_FLUSH, g_ufs_txid++, 0);
    zx_status_t st = zx_channel_write(dev->channel, 0, &req, sizeof(req), NULL, 0);
    if (st != ZX_OK) {
        return st;
    }
    zx_signals_t obs = 0;
    st = zx_object_wait_one(dev->channel, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED, ZX_TIME_INFINITE, &obs);
    if (st != ZX_OK || (obs & ZX_CHANNEL_PEER_CLOSED)) {
        return ZX_ERR_PEER_CLOSED;
    }
    iris_msg_hdr_t rep;
    uint32_t act_bytes = 0, act_handles = 0;
    st = zx_channel_read(dev->channel, 0, &rep, NULL, sizeof(rep), 0, &act_bytes, &act_handles);
    if (st != ZX_OK || act_bytes < sizeof(iris_msg_hdr_t)) {
        return ZX_ERR_IO;
    }
    return rep.status;
}

#endif /* !IRIS_HOST_BUILD */

/* ==============================================================================
 * libufs Disk Lifecycle Hooks & Castagnoli CRC-32C
 * ============================================================================== */

#define MINE_NAME  0x01
#define MINE_WRITE 0x02

int ufs_disk_write(struct uufsd* disk) {
    if (!disk) {
        return -1;
    }
    if (disk->d_mine & MINE_WRITE) {
        return 0;
    }
    errno = EROFS;
    return -1;
}

int ufs_disk_close(struct uufsd* disk) {
    if (!disk) {
        return -1;
    }
    if (disk->d_inoblock != NULL) {
        free(disk->d_inoblock);
        disk->d_inoblock = NULL;
    }
    if (disk->d_si != NULL) {
        free(disk->d_si->si_csp);
        free(disk->d_si);
        disk->d_si = NULL;
    }
    disk->d_fd = -1;
    return 0;
}

/**
 * @brief Castagnoli CRC-32C (polynomial 0x82F63B78) matching FreeBSD sys/libkern/gsb_crc32.c.
 */
uint32_t calculate_crc32c(uint32_t crc32c, const void* buffer, size_t length) {
    const uint8_t* p = (const uint8_t*)buffer;
    uint32_t crc = crc32c;
    for (size_t i = 0; i < length; ++i) {
        crc ^= (uint32_t)p[i];
        for (int b = 0; b < 8; ++b) {
            if (crc & 1u) {
                crc = (crc >> 1) ^ 0x82F63B78u;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}
