/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libiris/include/iris/blk_ring.h
 * Purpose: Zero-copy shared VMO + zx_fifo_t block storage transport protocol.
 *
 * Licensing: MIT License. Permissive Zone 1 SDK header.
 */

#ifndef IRIS_BLK_RING_H_
#define IRIS_BLK_RING_H_

/**
 * @file blk_ring.h
 * @brief Zero-copy block I/O ring protocol shared by `virtio_blk`, `iris_crypt`,
 *        and `iris_fshost`.
 *
 * PROTOCOL FLOW:
 *  1. Client creates a shared data VMO (e.g. 256 KB) and maps it locally.
 *  2. Client sends `IRIS_BLK_OP_ATTACH_VMO` (`iris_blk_attach_vmo_req_t`) with a
 *     duplicated VMO handle at `handles[0]` over its `IRIS_PROTO_DRIVER` channel.
 *  3. Server maps the shared VMO, creates a bidirectional `zx_fifo_t` pair
 *     (`IRIS_BLK_RING_DEPTH` entries of `sizeof(iris_blk_fifo_entry_t)` = 32 bytes),
 *     and returns the client FIFO endpoint at `handles[0]`.
 *  4. Client submits `iris_blk_fifo_entry_t` requests via `zx_fifo_write()` and
 *     reads completions via `zx_fifo_read()` with zero `zx_channel` payload copies.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IRIS_BLK_RING_DEPTH         64u     /**< FIFO ring depth in entries */
#define IRIS_BLK_RING_MAX_SECTORS   512u    /**< Max 512-byte sectors per ring op (256 KB) */
#define IRIS_BLK_RING_DEFAULT_VMO   262144u /**< Default shared data VMO size (256 KB) */

#define IRIS_BLK_RING_OP_READ       1u      /**< Read sectors into shared VMO at vmo_offset */
#define IRIS_BLK_RING_OP_WRITE      2u      /**< Write sectors from shared VMO at vmo_offset */
#define IRIS_BLK_RING_OP_FLUSH      3u      /**< Flush non-volatile device cache */

#pragma pack(push, 4)

/**
 * @brief Control-channel request payload for IRIS_BLK_OP_ATTACH_VMO.
 *        Accompanied by duplicated shared data VMO handle at handles[0].
 */
typedef struct iris_blk_attach_vmo_req {
    uint64_t vmo_size;     /**< Byte size of the attached shared VMO */
} iris_blk_attach_vmo_req_t;

/**
 * @brief Bidirectional 32-byte zx_fifo_t block ring submission/completion entry.
 */
typedef struct iris_blk_fifo_entry {
    uint32_t opcode;       /**< IRIS_BLK_RING_OP_{READ,WRITE,FLUSH} */
    uint32_t req_id;       /**< Client correlation ID echoed in completion */
    uint64_t start_sector; /**< Starting 512-byte LBA */
    uint32_t num_sectors;  /**< Sector count (1..512 for READ/WRITE, 0 for FLUSH) */
    uint32_t vmo_offset;   /**< Byte offset inside attached shared data VMO */
    int32_t  status;       /**< Completion status (zx_status_t: ZX_OK or negative) */
    uint32_t flags;        /**< Reserved flags (0) */
} iris_blk_fifo_entry_t;

#pragma pack(pop)

_Static_assert(sizeof(iris_blk_fifo_entry_t) == 32, "iris_blk_fifo_entry_t must be 32 bytes");

#ifdef __cplusplus
}
#endif

#endif /* IRIS_BLK_RING_H_ */
