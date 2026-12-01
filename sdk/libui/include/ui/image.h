/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libui/include/ui/image.h
 * Purpose: Unified standard image decoding API (PNG, JPEG, BMP, GIF, TGA, SVG)
 *          returning ARGB8888 (0xAARRGGBB) pixel buffers ready for Pixman / Wayland.
 *
 * Licensing: MIT License. Permissive Zone 1 SDK header.
 */

#ifndef UI_IMAGE_H_
#define UI_IMAGE_H_

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Decoded ARGB8888 (0xAARRGGBB) image buffer owned by the caller.
 */
typedef struct ui_image {
    uint32_t  width;   /**< Image width in pixels */
    uint32_t  height;  /**< Image height in pixels */
    uint32_t* pixels;  /**< Heap-allocated ARGB8888 pixels (width * height); release via ui_image_free() */
} ui_image_t;

/**
 * @brief Decode a PNG, JPEG, BMP, GIF, TGA, or SVG image from memory into ARGB8888.
 *
 * @param data Pointer to encoded image bytes.
 * @param len  Byte length of @p data.
 * @param out  Output image descriptor; populated on success.
 * @return true on success, false on invalid/unsupported format or OOM.
 */
bool ui_image_decode_mem(const void* data, size_t len, ui_image_t* out);

/**
 * @brief Rasterize an SVG document from memory into ARGB8888 at an explicit size.
 *
 * @param svg_text Null-terminated or length-bounded SVG XML buffer.
 * @param len      Byte length of @p svg_text.
 * @param target_w Desired output width in pixels (0 = intrinsic SVG width).
 * @param target_h Desired output height in pixels (0 = intrinsic SVG height).
 * @param out      Output image descriptor; populated on success.
 * @return true on success, false on parse failure or OOM.
 */
bool ui_image_decode_svg_mem(const char* svg_text, size_t len,
                             uint32_t target_w, uint32_t target_h, ui_image_t* out);

/**
 * @brief Load and decode an image file (PNG, JPEG, BMP, GIF, TGA, or SVG) from VFS.
 *
 * @param path Absolute VFS path (e.g. "/System/Resources/wallpaper.png").
 * @param out  Output image descriptor; populated on success.
 * @return true on success, false if unreadable or unsupported.
 */
bool ui_image_load(const char* path, ui_image_t* out);

/**
 * @brief Load and rasterize an SVG file from VFS at an explicit pixel size.
 */
bool ui_image_load_svg(const char* path, uint32_t target_w, uint32_t target_h, ui_image_t* out);

/**
 * @brief Release pixel memory owned by @p img and zero its fields.
 */
void ui_image_free(ui_image_t* img);

#ifdef __cplusplus
}
#endif

#endif /* UI_IMAGE_H_ */
