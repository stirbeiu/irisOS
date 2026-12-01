/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libiris_gui/include/iris/gui.h
 * Purpose: Zero-copy shared-memory client windowing library for irisOS.
 *
 * Licensing: MIT License. Permissive Zone 1 SDK header.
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

#ifndef IRIS_GUI_H_
#define IRIS_GUI_H_

/**
 * @file gui.h
 * @brief Client windowing API for zero-copy VMO surfaces and Pixman 2D rendering.
 *
 * ARCHITECTURAL DESIGN & ZERO-COPY RENDERING:
 *  Under irisOS's microkernel graphics architecture, client applications never
 *  serialize pixel buffers over IPC channels. Instead:
 *   1. `iris_window_create()` allocates a Zircon Virtual Memory Object (VMO)
 *      sized for `width * height * 4` bytes (32-bit ARGB8888 / XRGB8888) and maps
 *      it into the client's virtual address space (`zx_vmar_map()`).
 *   2. The mapped buffer is wrapped in a 32-bit Pixman image (`PIXMAN_a8r8g8b8`)
 *      so the client can render 2D primitives and FreeType glyphs locally in RAM
 *      at native memory speed.
 *   3. A duplicated capability handle to the VMO is transferred once to
 *      `iris_compositor` via `IRIS_COMPOSITOR_OP_CREATE_WINDOW`.
 *   4. Whenever the client updates a region of its surface, `iris_window_damage()`
 *      sends a lightweight 24-byte + 20-byte IPC damage notification to
 *      `iris_compositor`, which composites the shared VMO onto the hardware
 *      scanout buffer and flushes `virtio_gpu`.
 *
 * CAPABILITY LIFECYCLE:
 *  - `iris_window_create()` creates a new VMO capability, maps it into
 *    `zx_vmar_root_self()`, and transfers a duplicated VMO handle (`ZX_RIGHT_SAME_RIGHTS`)
 *    to `iris_compositor` over the process's compositor IPC channel.
 *  - `iris_window_destroy()` sends `IRIS_COMPOSITOR_OP_DESTROY_WINDOW`, unreferences
 *    the Pixman surface, unmaps the VMAR region, and closes the local VMO handle.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <zircon/types.h>
#include <iris/ipc.h>
#include <pixman.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Client window object managing a shared Zircon VMO and Pixman 2D surface.
 */
typedef struct iris_window {
    uint32_t        window_id;       /**< Server-assigned window identifier (> 0) */
    uint32_t        width;           /**< Client surface width in pixels */
    uint32_t        height;          /**< Client surface height in pixels */
    uint32_t        stride;          /**< Row stride in bytes (width * 4) */
    zx_handle_t     vmo;             /**< Shared Zircon VMO handle backing pixel surface(s) */
    zx_vaddr_t      vaddr;           /**< Mapped virtual address in client address space */
    uint64_t        vmo_size;        /**< Page-aligned mapped VMO byte size */
    uint64_t        frame_size;      /**< Page-aligned single frame byte size */
    uint32_t*       pixels;          /**< Pointer to active back-buffer 32-bit ARGB8888 pixels */
    pixman_image_t* surface;         /**< Active back-buffer Pixman image (PIXMAN_a8r8g8b8) */
    uint32_t*       buffers[2];      /**< Double-buffered pixel pointers (0 and 1) */
    pixman_image_t* surfaces[2];     /**< Double-buffered Pixman images (0 and 1) */
    uint32_t        back_idx;        /**< Current back buffer index (0 or 1) */
    bool            double_buffered; /**< True when backed by 2-buffer swapchain VMO */
    zx_handle_t     comp_channel;    /**< Borrowed IPC channel endpoint to iris_compositor */
    zx_handle_t     event_channel;   /**< Dedicated push-event channel from iris_compositor */
    char            title[64];       /**< Null-terminated window title string */
} iris_window_t;

/**
 * @brief Explicitly bind the IPC channel handle used to communicate with `iris_compositor`.
 *
 * If not called explicitly, `libiris_gui` automatically discovers the compositor
 * channel inherited via `PA_HND(PA_USER0, 1)` (or `PA_HND(PA_USER0, 0)`).
 *
 * @param comp_channel Connected channel capability handle to `iris_compositor` (borrowed).
 */
void iris_gui_set_channel(zx_handle_t comp_channel);

/**
 * @brief Retrieve the active IPC channel handle to `iris_compositor`.
 *
 * @return Valid `zx_handle_t` channel if available, or `ZX_HANDLE_INVALID`.
 */
zx_handle_t iris_gui_get_channel(void);

/**
 * @brief Create a new desktop window backed by a zero-copy shared VMO and Pixman surface.
 *
 * Allocates a Zircon VMO of size `width * height * 4` bytes (page-aligned), maps it
 * into the current process address space via `zx_vmar_map()`, wraps the buffer in a
 * 32-bit `PIXMAN_a8r8g8b8` Pixman image, and sends a duplicated VMO handle to
 * `iris_compositor` via `IRIS_COMPOSITOR_OP_CREATE_WINDOW`.
 *
 * @param title  Null-terminated UTF-8 window title string displayed in the 30px title bar.
 * @param width  Client surface width in pixels (must be > 0).
 * @param height Client surface height in pixels (must be > 0).
 *
 * @return Pointer to allocated `iris_window_t` on success, or `NULL` on failure.
 * @note Capability Lifecycle: Creates and retains `win->vmo`, and transfers a duplicate
 *       handle to `iris_compositor`. Caller must eventually release via `iris_window_destroy()`.
 */
iris_window_t* iris_window_create(const char *title, uint32_t width, uint32_t height);

/**
 * @brief Create a new desktop window with explicit creation flags and initial desktop coordinates.
 *
 * @param title  Null-terminated UTF-8 window title string.
 * @param width  Client surface width in pixels (must be > 0).
 * @param height Client surface height in pixels (must be > 0).
 * @param flags  Bitmask of `IRIS_WIN_FLAG_*` (e.g. `IRIS_WIN_FLAG_TRANSLUCENT`).
 * @param x      Initial desktop X coordinate (`-1` for automatic placement).
 * @param y      Initial desktop Y coordinate (`-1` for automatic placement).
 * @return Pointer to allocated `iris_window_t` on success, or `NULL` on failure.
 */
iris_window_t* iris_window_create_ex(const char *title, uint32_t width, uint32_t height,
                                     uint32_t flags, int32_t x, int32_t y);

/**
 * @brief Destroy a client window, unmap its shared VMO, and release its Pixman surface.
 *
 * Issues `IRIS_COMPOSITOR_OP_DESTROY_WINDOW` to `iris_compositor`, unreferences the
 * Pixman image, unmaps the pixel buffer from `zx_vmar_root_self()`, closes the VMO
 * handle, and frees the `iris_window_t` structure.
 *
 * @param win Pointer to the window returned by `iris_window_create()` (safe if NULL).
 */
void iris_window_destroy(iris_window_t *win);

/**
 * @brief Notify `iris_compositor` that a rectangular region of the window surface was modified.
 *
 * Triggers `IRIS_COMPOSITOR_OP_DAMAGE` over IPC so the compositor blends the updated
 * window surface onto the root framebuffer using Pixman and flushes `virtio_gpu`.
 *
 * @param win Pointer to target `iris_window_t`.
 * @param x   Top-left X coordinate of dirty rectangle relative to client surface.
 * @param y   Top-left Y coordinate of dirty rectangle relative to client surface.
 * @param w   Width of dirty rectangle in pixels (0 = full window width).
 * @param h   Height of dirty rectangle in pixels (0 = full window height).
 */
void iris_window_damage(iris_window_t *win, uint32_t x, uint32_t y, uint32_t w, uint32_t h);

/**
 * @brief Retrieve the 32-bit Pixman image (`PIXMAN_a8r8g8b8`) wrapping the window's VMO buffer.
 *
 * @param win Pointer to `iris_window_t`.
 * @return `pixman_image_t*` surface pointer, or `NULL` if `win` is NULL.
 */
pixman_image_t* iris_window_get_surface(iris_window_t *win);

/**
 * @brief Move a window to new desktop coordinates `(x, y)`.
 *
 * Sends `IRIS_COMPOSITOR_OP_MOVE_WINDOW` to `iris_compositor` and triggers a
 * desktop re-composite for both the old and new window bounds.
 *
 * @param win Pointer to target `iris_window_t`.
 * @param x   New desktop X coordinate in pixels.
 * @param y   New desktop Y coordinate in pixels.
 * @return `ZX_OK` on success, or negative `zx_status_t` error code.
 */
zx_status_t iris_window_move(iris_window_t *win, int32_t x, int32_t y);

/**
 * @brief Poll pending keyboard and mouse input events for a client window.
 *
 * @param win       Pointer to target `iris_window_t`.
 * @param out_event Output structure receiving mouse coordinates, buttons, and queued keys.
 * @return `ZX_OK` on success, or negative `zx_status_t` error code.
 */
zx_status_t iris_window_poll_event(iris_window_t *win, iris_compositor_poll_event_resp_t *out_event);

/**
 * @brief Non-blocking read of pushed input events from `win->event_channel` (zero RPC overhead).
 *        Falls back to `iris_window_poll_event()` if no dedicated event channel is present.
 *
 * @param win       Pointer to target `iris_window_t`.
 * @param out_event Output event structure populated on success.
 * @return `ZX_OK` if an event was read, `ZX_ERR_SHOULD_WAIT` if none pending, or negative error.
 */
zx_status_t iris_window_read_event(iris_window_t *win, iris_compositor_poll_event_resp_t *out_event);

/**
 * @brief Block until a pushed input event arrives on `win->event_channel` or `deadline` expires.
 *
 * @param win       Pointer to target `iris_window_t`.
 * @param out_event Output event structure populated on success.
 * @param deadline  Zircon monotonic deadline (e.g. `zx_deadline_after(ZX_MSEC(16))` or `ZX_TIME_INFINITE`).
 * @return `ZX_OK` if an event was received, `ZX_ERR_TIMED_OUT` on timeout, or negative error.
 */
zx_status_t iris_window_wait_event(iris_window_t *win, iris_compositor_poll_event_resp_t *out_event,
                                   zx_time_t deadline);

#ifdef __cplusplus
}
#endif

#endif /* IRIS_GUI_H_ */
