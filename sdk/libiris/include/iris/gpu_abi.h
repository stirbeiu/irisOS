/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libiris/include/iris/gpu_abi.h
 * Purpose: Unified Hardware-Accelerated GPU & Display Driver ABI (IRIS_PROTO_GPU).
 *
 * Licensing: MIT License. Permissive Zone 1 SDK header.
 */

#ifndef IRIS_GPU_ABI_H_
#define IRIS_GPU_ABI_H_

/**
 * @file gpu_abi.h
 * @brief Hardware-agnostic GPU & KMS Display Driver ABI shared by VirtIO-GPU 2D/3D
 *        (VirGL / Venus), UEFI GOP fallback, and future bare-metal PCIe GPU drivers
 *        (Intel Xe/i915, AMD RDNA).
 *
 * ARCHITECTURAL OVERVIEW:
 *  - Control Plane (`zx_channel_t`): Capability discovery, KMS modesetting,
 *    buffer/texture VMO allocation, and hardware cursor updates.
 *  - Data Plane (`zx_vmo_t` + `zx_fifo_t`): Zero-copy command-buffer submission
 *    and fence completion ring so `iris_compositor` and 3D clients offload
 *    compositing, frosted-glass shaders, and rendering without IPC payload copies.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief GPU driver capability bitmask returned in iris_gpu_caps_t::caps. */
#define IRIS_GPU_CAP_2D_SCANOUT     (1u << 0) /**< 2D linear/host-backed scanout framebuffer */
#define IRIS_GPU_CAP_HW_CURSOR      (1u << 1) /**< Dedicated hardware cursor overlay plane */
#define IRIS_GPU_CAP_VIRGL_3D       (1u << 2) /**< VirtIO-GPU 3D VirGL Gallium command stream */
#define IRIS_GPU_CAP_VULKAN_VENUS   (1u << 3) /**< VirtIO-GPU Vulkan Venus context passthrough */
#define IRIS_GPU_CAP_KMS_MODESET    (1u << 4) /**< Hardware KMS mode/EDID enumeration & pageflip */
#define IRIS_GPU_CAP_BLOB_RESOURCES (1u << 5) /**< Zero-copy host-visible DMA-BUF / blob VMOs */
#define IRIS_GPU_CAP_CMD_FIFO       (1u << 6) /**< Async zx_fifo_t GPU command submission ring */

/** @brief GPU backend driver family identifier. */
#define IRIS_GPU_BACKEND_GOP_FB     0u /**< UEFI GOP linear framebuffer fallback */
#define IRIS_GPU_BACKEND_VIRTIO_2D  1u /**< VirtIO-GPU 2D scanout + cursorq */
#define IRIS_GPU_BACKEND_VIRTIO_3D  2u /**< VirtIO-GPU 3D (VirGL / Venus) */
#define IRIS_GPU_BACKEND_NATIVE_KMS 3u /**< Bare-metal PCIe GPU (Intel Xe / AMD RDNA) */

#pragma pack(push, 4)

/**
 * @brief Extended GPU capability descriptor returned by IRIS_GPU_OP_GET_CAPS.
 */
typedef struct iris_gpu_caps {
    uint32_t abi_version;      /**< Must equal 1 */
    uint32_t backend_type;     /**< IRIS_GPU_BACKEND_* */
    uint32_t caps;             /**< Bitmask of IRIS_GPU_CAP_* */
    uint32_t max_scanouts;     /**< Number of hardware display outputs */
    uint32_t cursor_width;     /**< Hardware cursor plane width (e.g. 64, or 0 if unsupported) */
    uint32_t cursor_height;    /**< Hardware cursor plane height (e.g. 64, or 0 if unsupported) */
    uint32_t num_capsets;      /**< Number of 3D capsets (VirGL/Venus) advertised by hardware */
    uint32_t reserved;         /**< Reserved (0) */
    char     driver_name[32];  /**< Null-terminated driver identifier (e.g. "virtio-gpu-2d") */
} iris_gpu_caps_t;

/**
 * @brief Zero-copy GPU command ring submission entry (32 bytes, zx_fifo_t element).
 */
typedef struct iris_gpu_cmd_entry {
    uint32_t opcode;           /**< Command type (pageflip, 3D submit, blit, fence) */
    uint32_t flags;            /**< Execution flags (sync/fence) */
    uint64_t fence_id;         /**< Monotonic completion fence ID */
    uint64_t cmd_vmo_offset;   /**< Byte offset into shared command-buffer VMO */
    uint32_t cmd_length;       /**< Byte length of GPU command payload */
    uint32_t resource_id;      /**< Target surface/texture resource ID */
} iris_gpu_cmd_entry_t;

#pragma pack(pop)

#ifdef __cplusplus
}
#endif

#endif /* IRIS_GPU_ABI_H_ */
