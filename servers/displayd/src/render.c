/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: servers/displayd/src/render.c
 * Purpose: GPU scanout connection, 18x24 macOS cursor, wallpaper, window compositing,
 *          and dirty-region screen presentation.
 *
 * Licensing: MIT License. Permissive Zone 1 / Ring 3 system server.
 */

#include <iris/gpu_abi.h>
#include "compositor.h"
#include "login.h"

/* ==============================================================================
 * 24x24 8x8-MSAA Vector Pointer Cursor with Anti-Aliased Outline & Drop Shadow
 * ============================================================================== */

typedef struct vec2f {
    float x;
    float y;
} vec2f_t;

static const vec2f_t k_cursor_poly[7] = {
    {  2.0f,  2.0f }, /* 0: Tip */
    {  2.0f, 17.8f }, /* 1: Left vertical wing tip */
    {  5.8f, 14.0f }, /* 2: Inner-left wing-to-stem notch */
    {  8.3f, 20.0f }, /* 3: Stem bottom-left */
    { 10.5f, 19.1f }, /* 4: Stem bottom-right */
    {  8.0f, 13.2f }, /* 5: Inner-right stem-to-wing notch */
    { 13.2f, 13.2f }  /* 6: Right wing tip */
};

static bool point_in_cursor_poly(float px, float py) {
    bool inside = false;
    for (int i = 0, j = 6; i < 7; j = i++) {
        float xi = k_cursor_poly[i].x, yi = k_cursor_poly[i].y;
        float xj = k_cursor_poly[j].x, yj = k_cursor_poly[j].y;
        if (((yi > py) != (yj > py)) &&
            (px < (xj - xi) * (py - yi) / (yj - yi) + xi)) {
            inside = !inside;
        }
    }
    return inside;
}

static float min_dist_sq_to_cursor_poly(float px, float py) {
    float min_d2 = 1e9f;
    for (int i = 0, j = 6; i < 7; j = i++) {
        float ax = k_cursor_poly[j].x, ay = k_cursor_poly[j].y;
        float bx = k_cursor_poly[i].x, by = k_cursor_poly[i].y;
        float vx = bx - ax, vy = by - ay;
        float wx = px - ax, wy = py - ay;
        float len2 = vx * vx + vy * vy;
        float t = (len2 > 0.0f) ? ((wx * vx + wy * vy) / len2) : 0.0f;
        if (t < 0.0f) t = 0.0f;
        else if (t > 1.0f) t = 1.0f;
        float dx = px - (ax + t * vx);
        float dy = py - (ay + t * vy);
        float d2 = dx * dx + dy * dy;
        if (d2 < min_d2) {
            min_d2 = d2;
        }
    }
    return min_d2;
}

zx_status_t init_cursor_sprite(void) {
    g_cursor_pixels = (uint32_t*)calloc((size_t)CURSOR_SPRITE_W * CURSOR_SPRITE_H, sizeof(uint32_t));
    if (!g_cursor_pixels) {
        return ZX_ERR_NO_MEMORY;
    }

    const float border_r2      = 1.30f * 1.30f; /* 1.30px crisp white outline */
    const float shadow_core_r2 = 1.15f * 1.15f;
    const float shadow_max_r2  = 2.35f * 2.35f;

    for (uint32_t y = 0; y < CURSOR_SPRITE_H; ++y) {
        for (uint32_t x = 0; x < CURSOR_SPRITE_W; ++x) {
            uint32_t sum_r = 0;
            uint32_t sum_g = 0;
            uint32_t sum_b = 0;
            uint32_t sum_a = 0;

            /* 8x8 (64x) subpixel supersampling in premultiplied ARGB8888 */
            for (uint32_t sy = 0; sy < 8; ++sy) {
                float fy = (float)y + ((float)sy + 0.5f) * 0.125f;
                for (uint32_t sx = 0; sx < 8; ++sx) {
                    float fx = (float)x + ((float)sx + 0.5f) * 0.125f;

                    if (point_in_cursor_poly(fx, fy)) {
                        /* Deep obsidian pointer body (#101016, A=255) */
                        sum_r += 16u;
                        sum_g += 16u;
                        sum_b += 22u;
                        sum_a += 255u;
                    } else {
                        float d2 = min_dist_sq_to_cursor_poly(fx, fy);
                        if (d2 <= border_r2) {
                            /* Pure white anti-aliased border (#FFFFFF, A=255) */
                            sum_r += 255u;
                            sum_g += 255u;
                            sum_b += 255u;
                            sum_a += 255u;
                        } else {
                            /* Soft offset drop shadow at (-0.85, -1.35) */
                            float sh_x = fx - 0.85f;
                            float sh_y = fy - 1.35f;
                            if (point_in_cursor_poly(sh_x, sh_y)) {
                                sum_a += 72u;
                            } else {
                                float sh_d2 = min_dist_sq_to_cursor_poly(sh_x, sh_y);
                                if (sh_d2 <= shadow_core_r2) {
                                    sum_a += 72u;
                                } else if (sh_d2 < shadow_max_r2) {
                                    float t = (shadow_max_r2 - sh_d2) / (shadow_max_r2 - shadow_core_r2);
                                    sum_a += (uint32_t)(72.0f * t);
                                }
                            }
                        }
                    }
                }
            }

            uint32_t r = (sum_r + 32u) >> 6;
            uint32_t g = (sum_g + 32u) >> 6;
            uint32_t b = (sum_b + 32u) >> 6;
            uint32_t a = (sum_a + 32u) >> 6;
            if (r > a) r = a;
            if (g > a) g = a;
            if (b > a) b = a;

            g_cursor_pixels[y * CURSOR_SPRITE_W + x] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }

    g_cursor_surface = pixman_image_create_bits(PIXMAN_a8r8g8b8,
                                                CURSOR_SPRITE_W,
                                                CURSOR_SPRITE_H,
                                                g_cursor_pixels,
                                                CURSOR_SPRITE_W * 4);
    if (!g_cursor_surface) {
        free(g_cursor_pixels);
        g_cursor_pixels = NULL;
        return ZX_ERR_NO_MEMORY;
    }

    g_cursor_x       = (int32_t)(g_fb_width  / 2u);
    g_cursor_y       = (int32_t)(g_fb_height / 2u);
    g_last_cursor_x  = g_cursor_x;
    g_last_cursor_y  = g_cursor_y;
    g_cursor_visible = false;
    g_cursor_dirty   = false;
    return ZX_OK;
}

/* ==============================================================================
 * Pixman Primitive Helpers & Boundary Clamping
 * ============================================================================== */

inline pixman_color_t argb_to_pixman_color(uint32_t argb) {
    uint16_t a = (uint16_t)(((argb >> 24) & 0xFFu) * 257u);
    uint16_t r = (uint16_t)(((argb >> 16) & 0xFFu) * 257u);
    uint16_t g = (uint16_t)(((argb >>  8) & 0xFFu) * 257u);
    uint16_t b = (uint16_t)(((argb >>  0) & 0xFFu) * 257u);
    pixman_color_t c = { r, g, b, a };
    return c;
}

void fill_rect_pixman(pixman_image_t* dst, int32_t x, int32_t y,
                      uint32_t w, uint32_t h, uint32_t argb) {
    if (!dst || w == 0 || h == 0) {
        return;
    }
    int32_t dst_w = pixman_image_get_width(dst);
    int32_t dst_h = pixman_image_get_height(dst);

    int32_t rw = (int32_t)w;
    int32_t rh = (int32_t)h;

    /* Clamp left */
    if (x < 0) {
        int32_t off = -x;
        if (off >= rw) return;
        rw -= off;
        x = 0;
    }
    /* Clamp top */
    if (y < 0) {
        int32_t off = -y;
        if (off >= rh) return;
        rh -= off;
        y = 0;
    }
    /* Off-screen right or bottom */
    if (x >= dst_w || y >= dst_h) {
        return;
    }
    /* Clamp right */
    if (x + rw > dst_w) {
        rw = dst_w - x;
    }
    /* Clamp bottom */
    if (y + rh > dst_h) {
        rh = dst_h - y;
    }
    if (rw <= 0 || rh <= 0) {
        return;
    }

    pixman_color_t col = argb_to_pixman_color(argb);
    pixman_rectangle16_t rect = {
        (int16_t)x,
        (int16_t)y,
        (uint16_t)rw,
        (uint16_t)rh
    };
    pixman_image_fill_rectangles(PIXMAN_OP_SRC, dst, &col, 1, &rect);
}

static void fill_rect_pixman_over(pixman_image_t* dst, int32_t x, int32_t y,
                                  uint32_t w, uint32_t h, uint32_t argb) {
    if (!dst || w == 0 || h == 0) {
        return;
    }
    uint32_t a8 = (argb >> 24) & 0xFFu;
    if (a8 == 0) {
        return;
    }
    if (a8 >= 255u) {
        fill_rect_pixman(dst, x, y, w, h, argb);
        return;
    }

    int32_t dst_w = pixman_image_get_width(dst);
    int32_t dst_h = pixman_image_get_height(dst);
    int32_t rw = (int32_t)w;
    int32_t rh = (int32_t)h;
    if (x < 0) {
        if (-x >= rw) return;
        rw += x;
        x = 0;
    }
    if (y < 0) {
        if (-y >= rh) return;
        rh += y;
        y = 0;
    }
    if (x >= dst_w || y >= dst_h) return;
    if (x + rw > dst_w) rw = dst_w - x;
    if (y + rh > dst_h) rh = dst_h - y;
    if (rw <= 0 || rh <= 0) return;

    /* Pixman PIXMAN_OP_OVER requires premultiplied 16-bit RGBA color channels */
    uint32_t r8 = (((argb >> 16) & 0xFFu) * a8 + 127u) / 255u;
    uint32_t g8 = (((argb >>  8) & 0xFFu) * a8 + 127u) / 255u;
    uint32_t b8 = (((argb >>  0) & 0xFFu) * a8 + 127u) / 255u;
    pixman_color_t col = {
        (uint16_t)(r8 * 257u),
        (uint16_t)(g8 * 257u),
        (uint16_t)(b8 * 257u),
        (uint16_t)(a8 * 257u)
    };
    pixman_rectangle16_t rect = { (int16_t)x, (int16_t)y, (uint16_t)rw, (uint16_t)rh };
    pixman_image_fill_rectangles(PIXMAN_OP_OVER, dst, &col, 1, &rect);
}

static inline uint32_t alpha_blend_pixel(uint32_t bg, uint32_t a, uint32_t r, uint32_t g, uint32_t b) {
    if (a == 0) return bg;
    if (a >= 255u) return 0xFF000000u | (r << 16) | (g << 8) | b;
    uint32_t bg_a = (bg >> 24) & 0xFFu;
    uint32_t bg_r = (bg >> 16) & 0xFFu;
    uint32_t bg_g = (bg >>  8) & 0xFFu;
    uint32_t bg_b = (bg >>  0) & 0xFFu;
    uint32_t inv  = 255u - a;
    uint32_t ta   = 255u * a + bg_a * inv + 128u;
    uint32_t tr   = r * a + bg_r * inv + 128u;
    uint32_t tg   = g * a + bg_g * inv + 128u;
    uint32_t tb   = b * a + bg_b * inv + 128u;
    return (((ta + (ta >> 8)) >> 8) << 24) |
           (((tr + (tr >> 8)) >> 8) << 16) |
           (((tg + (tg >> 8)) >> 8) <<  8) |
           (((tb + (tb >> 8)) >> 8));
}

static void compute_pixel_clip(const uint32_t* dst_pixels, uint32_t buf_w, uint32_t buf_h,
                               int32_t* cx0, int32_t* cy0, int32_t* cx1, int32_t* cy1) {
    *cx0 = 0;
    *cy0 = 0;
    *cx1 = (int32_t)buf_w;
    *cy1 = (int32_t)buf_h;
    if (dst_pixels == g_backbuf_pixels && g_active_clip.w > 0 && g_active_clip.h > 0) {
        if (g_active_clip.x > *cx0) *cx0 = g_active_clip.x;
        if (g_active_clip.y > *cy0) *cy0 = g_active_clip.y;
        int32_t ax1 = g_active_clip.x + (int32_t)g_active_clip.w;
        int32_t ay1 = g_active_clip.y + (int32_t)g_active_clip.h;
        if (ax1 < *cx1) *cx1 = ax1;
        if (ay1 < *cy1) *cy1 = ay1;
    }
}

void fill_rect_vgradient_over(uint32_t* dst_pixels, uint32_t buf_w, uint32_t buf_h,
                              int32_t x, int32_t y, uint32_t w, uint32_t h,
                              uint32_t top_argb, uint32_t bot_argb) {
    if (!dst_pixels || w == 0 || h == 0) {
        return;
    }

    int32_t cx0, cy0, cx1, cy1;
    compute_pixel_clip(dst_pixels, buf_w, buf_h, &cx0, &cy0, &cx1, &cy1);

    int32_t x0 = (x > cx0) ? x : cx0;
    int32_t y0 = (y > cy0) ? y : cy0;
    int32_t x1 = (x + (int32_t)w < cx1) ? (x + (int32_t)w) : cx1;
    int32_t y1 = (y + (int32_t)h < cy1) ? (y + (int32_t)h) : cy1;
    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    int32_t ta = (int32_t)((top_argb >> 24) & 0xFFu);
    int32_t tr = (int32_t)((top_argb >> 16) & 0xFFu);
    int32_t tg = (int32_t)((top_argb >>  8) & 0xFFu);
    int32_t tb = (int32_t)((top_argb >>  0) & 0xFFu);

    int32_t ba = (int32_t)((bot_argb >> 24) & 0xFFu);
    int32_t br = (int32_t)((bot_argb >> 16) & 0xFFu);
    int32_t bg = (int32_t)((bot_argb >>  8) & 0xFFu);
    int32_t bb = (int32_t)((bot_argb >>  0) & 0xFFu);

    int32_t denom = (h > 1u) ? (int32_t)(h - 1u) : 1;

    for (int32_t py = y0; py < y1; ++py) {
        int32_t rel_y = py - y;
        uint32_t a = (uint32_t)(ta + ((ba - ta) * rel_y) / denom);
        uint32_t r = (uint32_t)(tr + ((br - tr) * rel_y) / denom);
        uint32_t g = (uint32_t)(tg + ((bg - tg) * rel_y) / denom);
        uint32_t b = (uint32_t)(tb + ((bb - tb) * rel_y) / denom);
        uint32_t* dst_row = dst_pixels + ((size_t)py * buf_w);

        if (a >= 255u) {
            uint32_t solid = 0xFF000000u | (r << 16) | (g << 8) | b;
            for (int32_t px = x0; px < x1; ++px) {
                dst_row[px] = solid;
            }
        } else if (a > 0) {
            for (int32_t px = x0; px < x1; ++px) {
                dst_row[px] = alpha_blend_pixel(dst_row[px], a, r, g, b);
            }
        }
    }
}

void fill_rounded_rect_over(uint32_t* dst_pixels, uint32_t buf_w, uint32_t buf_h,
                            int32_t x, int32_t y, uint32_t w, uint32_t h,
                            uint32_t radius, uint32_t argb) {
    if (!dst_pixels || w == 0 || h == 0) {
        return;
    }

    uint32_t a = (argb >> 24) & 0xFFu;
    uint32_t r = (argb >> 16) & 0xFFu;
    uint32_t g = (argb >>  8) & 0xFFu;
    uint32_t b = (argb >>  0) & 0xFFu;
    if (a == 0) return;

    int32_t rad = (int32_t)radius;
    if (rad * 2 > (int32_t)w) rad = (int32_t)w / 2;
    if (rad * 2 > (int32_t)h) rad = (int32_t)h / 2;
    if (rad <= 0) {
        if (dst_pixels == g_backbuf_pixels && g_backbuf_surface) {
            fill_rect_pixman_over(g_backbuf_surface, x, y, w, h, argb);
        } else {
            fill_rect_vgradient_over(dst_pixels, buf_w, buf_h, x, y, w, h, argb, argb);
        }
        return;
    }

    int32_t cx0, cy0, cx1, cy1;
    compute_pixel_clip(dst_pixels, buf_w, buf_h, &cx0, &cy0, &cx1, &cy1);

    int32_t x0 = (x > cx0) ? x : cx0;
    int32_t y0 = (y > cy0) ? y : cy0;
    int32_t x1 = (x + (int32_t)w < cx1) ? (x + (int32_t)w) : cx1;
    int32_t y1 = (y + (int32_t)h < cy1) ? (y + (int32_t)h) : cy1;
    if (x0 >= x1 || y0 >= y1) return;

    /* Fast path: fill the 3 rectangular interior bands with SIMD Pixman,
     * and only run per-pixel anti-aliasing on the 4 small rad x rad corners. */
    if (dst_pixels == g_backbuf_pixels && g_backbuf_surface) {
        int32_t inner_w = (int32_t)w - (2 * rad);
        int32_t inner_h = (int32_t)h - (2 * rad);
        if (inner_w > 0) {
            fill_rect_pixman_over(g_backbuf_surface, x + rad, y, (uint32_t)inner_w, (uint32_t)rad, argb);
            fill_rect_pixman_over(g_backbuf_surface, x + rad, y + (int32_t)h - rad, (uint32_t)inner_w, (uint32_t)rad, argb);
        }
        if (inner_h > 0) {
            fill_rect_pixman_over(g_backbuf_surface, x, y + rad, w, (uint32_t)inner_h, argb);
        }

        int32_t r2 = rad * rad;
        int32_t r_outer2 = (rad + 1) * (rad + 1);
        const int32_t corner_x[4] = { x, x + (int32_t)w - rad, x, x + (int32_t)w - rad };
        const int32_t corner_y[4] = { y, y, y + (int32_t)h - rad, y + (int32_t)h - rad };

        for (int c = 0; c < 4; ++c) {
            int32_t bx0 = (corner_x[c] > x0) ? corner_x[c] : x0;
            int32_t by0 = (corner_y[c] > y0) ? corner_y[c] : y0;
            int32_t bx1 = (corner_x[c] + rad < x1) ? (corner_x[c] + rad) : x1;
            int32_t by1 = (corner_y[c] + rad < y1) ? (corner_y[c] + rad) : y1;
            if (bx0 >= bx1 || by0 >= by1) continue;

            for (int32_t py = by0; py < by1; ++py) {
                int32_t ly = py - y;
                int32_t dy = (ly < rad) ? (rad - ly) : (ly - ((int32_t)h - rad - 1));
                uint32_t* dst_row = dst_pixels + ((size_t)py * buf_w);
                for (int32_t px = bx0; px < bx1; ++px) {
                    int32_t lx = px - x;
                    int32_t dx = (lx < rad) ? (rad - lx) : (lx - ((int32_t)w - rad - 1));
                    int32_t d2 = dx * dx + dy * dy;
                    if (d2 <= r2) {
                        dst_row[px] = alpha_blend_pixel(dst_row[px], a, r, g, b);
                    } else if (d2 < r_outer2) {
                        uint32_t fringe = (uint32_t)(((r_outer2 - d2) * 255) / (r_outer2 - r2));
                        uint32_t eff_a = (a * fringe + 128u) >> 8;
                        dst_row[px] = alpha_blend_pixel(dst_row[px], eff_a, r, g, b);
                    }
                }
            }
        }
        return;
    }

    int32_t r2 = rad * rad;
    int32_t r_outer2 = (rad + 1) * (rad + 1);

    for (int32_t py = y0; py < y1; ++py) {
        int32_t ly = py - y;
        int32_t dy = 0;
        if (ly < rad) {
            dy = rad - ly;
        } else if (ly >= (int32_t)h - rad) {
            dy = ly - ((int32_t)h - rad - 1);
        }
        uint32_t* dst_row = dst_pixels + ((size_t)py * buf_w);

        for (int32_t px = x0; px < x1; ++px) {
            int32_t lx = px - x;
            int32_t dx = 0;
            if (lx < rad) {
                dx = rad - lx;
            } else if (lx >= (int32_t)w - rad) {
                dx = lx - ((int32_t)w - rad - 1);
            }
            if (dx == 0 || dy == 0) {
                dst_row[px] = alpha_blend_pixel(dst_row[px], a, r, g, b);
                continue;
            }
            int32_t d2 = dx * dx + dy * dy;
            if (d2 <= r2) {
                dst_row[px] = alpha_blend_pixel(dst_row[px], a, r, g, b);
            } else if (d2 < r_outer2) {
                uint32_t fringe = (uint32_t)(((r_outer2 - d2) * 255) / (r_outer2 - r2));
                uint32_t eff_a = (a * fringe + 128u) >> 8;
                dst_row[px] = alpha_blend_pixel(dst_row[px], eff_a, r, g, b);
            }
        }
    }
}

void fill_circle_over(uint32_t* dst_pixels, uint32_t buf_w, uint32_t buf_h,
                      int32_t cx, int32_t cy, int32_t radius, uint32_t argb) {
    if (!dst_pixels || radius <= 0) return;

    uint32_t a = (argb >> 24) & 0xFFu;
    uint32_t r = (argb >> 16) & 0xFFu;
    uint32_t g = (argb >>  8) & 0xFFu;
    uint32_t b = (argb >>  0) & 0xFFu;
    if (a == 0) return;

    int32_t clip_x0, clip_y0, clip_x1, clip_y1;
    compute_pixel_clip(dst_pixels, buf_w, buf_h, &clip_x0, &clip_y0, &clip_x1, &clip_y1);

    int32_t x0 = (cx - radius > clip_x0) ? (cx - radius) : clip_x0;
    int32_t y0 = (cy - radius > clip_y0) ? (cy - radius) : clip_y0;
    int32_t x1 = (cx + radius + 1 < clip_x1) ? (cx + radius + 1) : clip_x1;
    int32_t y1 = (cy + radius + 1 < clip_y1) ? (cy + radius + 1) : clip_y1;
    if (x0 >= x1 || y0 >= y1) return;

    int32_t r2 = radius * radius;
    int32_t r_inner2 = (radius > 1) ? ((radius - 1) * (radius - 1)) : 0;

    for (int32_t py = y0; py < y1; ++py) {
        int32_t dy = py - cy;
        uint32_t* dst_row = dst_pixels + ((size_t)py * buf_w);
        for (int32_t px = x0; px < x1; ++px) {
            int32_t dx = px - cx;
            int32_t d2 = dx * dx + dy * dy;
            if (d2 <= r_inner2) {
                dst_row[px] = alpha_blend_pixel(dst_row[px], a, r, g, b);
            } else if (d2 <= r2) {
                int32_t span = (r2 > r_inner2) ? (r2 - r_inner2) : 1;
                uint32_t fringe = (uint32_t)(((r2 - d2) * 255) / span);
                uint32_t eff_a = (a * fringe + 128u) >> 8;
                dst_row[px] = alpha_blend_pixel(dst_row[px], eff_a, r, g, b);
            }
        }
    }
}

void blit_surface_clamped(pixman_image_t* src, int32_t src_w, int32_t src_h,
                         pixman_image_t* dst, int32_t dst_w, int32_t dst_h,
                         int32_t dst_x, int32_t dst_y, pixman_op_t op) {
    if (!src || !dst || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) {
        return;
    }

    int32_t src_x = 0;
    int32_t src_y = 0;
    int32_t w = src_w;
    int32_t h = src_h;

    /* Trim left if dst_x < 0 */
    if (dst_x < 0) {
        int32_t off = -dst_x;
        if (off >= w) return;
        src_x += off;
        w -= off;
        dst_x = 0;
    }
    /* Trim top if dst_y < 0 */
    if (dst_y < 0) {
        int32_t off = -dst_y;
        if (off >= h) return;
        src_y += off;
        h -= off;
        dst_y = 0;
    }
    /* Completely off-screen right or bottom */
    if (dst_x >= dst_w || dst_y >= dst_h) {
        return;
    }
    /* Trim right if overflowing dst_w */
    if (dst_x + w > dst_w) {
        w = dst_w - dst_x;
    }
    /* Trim bottom if overflowing dst_h */
    if (dst_y + h > dst_h) {
        h = dst_h - dst_y;
    }

    if (w <= 0 || h <= 0) {
        return;
    }

    pixman_image_composite32(op,
                             src, NULL, dst,
                             src_x, src_y,
                             0, 0,
                             dst_x, dst_y,
                             w, h);
}

/* ==============================================================================
 * VirtIO GPU Driver IPC Helpers
 * ============================================================================== */

zx_status_t connect_to_virtio_gpu(void) {
    if (g_gpu_channel == ZX_HANDLE_INVALID) {
        return ZX_ERR_BAD_HANDLE;
    }

    iris_msg_hdr_t req_hdr;
    iris_msg_hdr_t resp_hdr;
    iris_gpu_info_t info;
    memset(&info, 0, sizeof(info));

    iris_msg_hdr_init(&req_hdr, IRIS_PROTO_DRIVER, IRIS_GPU_OP_GET_INFO, ++g_gpu_txid, 0);

    uint32_t act_bytes = 0;
    uint32_t act_handles = 0;
    zx_handle_t fb_vmo = ZX_HANDLE_INVALID;

    zx_status_t st = iris_channel_call(g_gpu_channel,
                                       &req_hdr, NULL,
                                       NULL, 0,
                                       &resp_hdr, &info, sizeof(info), &act_bytes,
                                       &fb_vmo, 1, &act_handles,
                                       ZX_TIME_INFINITE);
    if (st != ZX_OK || resp_hdr.status != ZX_OK || fb_vmo == ZX_HANDLE_INVALID) {
        log_status(STATUS_FAIL, "displayd", "Failed to query virtio_gpu scanout info (st=%d, resp=%d).",
                   st, resp_hdr.status);
        return (st != ZX_OK) ? st : resp_hdr.status;
    }

    g_fb_width  = (info.width  > 0) ? info.width  : 1024u;
    g_fb_height = (info.height > 0) ? info.height : 768u;
    g_fb_pitch  = (info.pitch  > 0) ? info.pitch  : (g_fb_width * 4u);
    g_fb_size   = (info.fb_size > 0) ? info.fb_size : ((uint64_t)g_fb_pitch * g_fb_height);
    g_fb_vmo    = fb_vmo;

    st = zx_vmar_map(zx_vmar_root_self(),
                     ZX_VM_PERM_READ | ZX_VM_PERM_WRITE,
                     0, g_fb_vmo, 0, g_fb_size, &g_fb_vaddr);
    if (st != ZX_OK || g_fb_vaddr == 0) {
        log_status(STATUS_FAIL, "displayd", "zx_vmar_map for scanout VMO failed (%d).", st);
        zx_handle_close(g_fb_vmo);
        g_fb_vmo = ZX_HANDLE_INVALID;
        return st;
    }

    g_scanout_surface = pixman_image_create_bits(PIXMAN_x8r8g8b8,
                                                 (int)g_fb_width,
                                                 (int)g_fb_height,
                                                 (uint32_t*)g_fb_vaddr,
                                                 (int)g_fb_pitch);

    g_backbuf_pixels = (uint32_t*)calloc((size_t)g_fb_width * g_fb_height, sizeof(uint32_t));
    if (!g_backbuf_pixels) {
        return ZX_ERR_NO_MEMORY;
    }
    g_backbuf_surface = pixman_image_create_bits(PIXMAN_x8r8g8b8,
                                                 (int)g_fb_width,
                                                 (int)g_fb_height,
                                                 g_backbuf_pixels,
                                                 (int)g_fb_pitch);

    if (!g_scanout_surface || !g_backbuf_surface) {
        return ZX_ERR_NO_MEMORY;
    }

    log_status(STATUS_OKAY, "displayd", "Connected to virtio_gpu scanout (%ux%u, pitch %u, mapped shared VMO).",
               g_fb_width, g_fb_height, g_fb_pitch);

    /* Query unified GPU driver capabilities via IRIS_GPU_OP_GET_CAPS */
    iris_gpu_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    iris_msg_hdr_init(&req_hdr, IRIS_PROTO_DRIVER, IRIS_GPU_OP_GET_CAPS, ++g_gpu_txid, 0);
    act_bytes = 0;
    if (iris_channel_call(g_gpu_channel, &req_hdr, NULL, NULL, 0,
                          &resp_hdr, &caps, sizeof(caps), &act_bytes,
                          NULL, 0, NULL, ZX_TIME_INFINITE) == ZX_OK &&
        resp_hdr.status == ZX_OK && act_bytes >= sizeof(caps)) {
        log_status(STATUS_OKAY, "displayd", "GPU ABI v%u backend='%s' caps=0x%x cursor=%ux%u.",
                   caps.abi_version, caps.driver_name, caps.caps, caps.cursor_width, caps.cursor_height);
    }
    return ZX_OK;
}

static bool g_hw_cursor_active   = false;
static bool g_hw_cursor_uploaded = false;

static zx_status_t upload_hw_cursor(void) {
    if (g_gpu_channel == ZX_HANDLE_INVALID || !g_cursor_pixels) {
        return ZX_ERR_BAD_STATE;
    }

    const size_t pixel_bytes = (size_t)CURSOR_SPRITE_W * CURSOR_SPRITE_H * sizeof(uint32_t);
    const size_t payload_len = sizeof(iris_gpu_set_cursor_req_t) + pixel_bytes;
    uint8_t buf[sizeof(iris_gpu_set_cursor_req_t) + (CURSOR_SPRITE_W * CURSOR_SPRITE_H * 4u)];

    iris_gpu_set_cursor_req_t* sreq = (iris_gpu_set_cursor_req_t*)buf;
    sreq->width  = CURSOR_SPRITE_W;
    sreq->height = CURSOR_SPRITE_H;
    sreq->hot_x  = CURSOR_HOTSPOT_X;
    sreq->hot_y  = CURSOR_HOTSPOT_Y;
    sreq->x      = (g_cursor_x >= 0) ? (uint32_t)g_cursor_x : 0u;
    sreq->y      = (g_cursor_y >= 0) ? (uint32_t)g_cursor_y : 0u;
    memcpy(buf + sizeof(iris_gpu_set_cursor_req_t), g_cursor_pixels, pixel_bytes);

    iris_msg_hdr_t req_hdr;
    iris_msg_hdr_t resp_hdr;
    iris_msg_hdr_init(&req_hdr, IRIS_PROTO_DRIVER, IRIS_GPU_OP_SET_CURSOR,
                      ++g_gpu_txid, (uint32_t)payload_len);

    zx_status_t st = iris_channel_call(g_gpu_channel,
                                       &req_hdr, buf,
                                       NULL, 0,
                                       &resp_hdr, NULL, 0, NULL,
                                       NULL, 0, NULL,
                                       ZX_TIME_INFINITE);
    if (st != ZX_OK) {
        return st;
    }
    return resp_hdr.status;
}

static zx_status_t move_hw_cursor(int32_t x, int32_t y) {
    if (g_gpu_channel == ZX_HANDLE_INVALID) {
        return ZX_ERR_BAD_HANDLE;
    }

    iris_gpu_move_cursor_req_t creq;
    creq.x     = (x >= 0) ? (uint32_t)x : 0u;
    creq.y     = (y >= 0) ? (uint32_t)y : 0u;
    creq.hot_x = CURSOR_HOTSPOT_X;
    creq.hot_y = CURSOR_HOTSPOT_Y;

    iris_msg_hdr_t req_hdr;
    iris_msg_hdr_t resp_hdr;
    iris_msg_hdr_init(&req_hdr, IRIS_PROTO_DRIVER, IRIS_GPU_OP_MOVE_CURSOR,
                      ++g_gpu_txid, sizeof(creq));

    zx_status_t st = iris_channel_call(g_gpu_channel,
                                       &req_hdr, &creq,
                                       NULL, 0,
                                       &resp_hdr, NULL, 0, NULL,
                                       NULL, 0, NULL,
                                       ZX_TIME_INFINITE);
    if (st != ZX_OK) {
        return st;
    }
    return resp_hdr.status;
}

zx_status_t flush_gpu_scanout(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (g_gpu_channel == ZX_HANDLE_INVALID) {
        return ZX_ERR_BAD_HANDLE;
    }

    __sync_synchronize();

    iris_gpu_flush_req_t freq;
    freq.x      = x;
    freq.y      = y;
    freq.width  = w;
    freq.height = h;

    iris_msg_hdr_t req_hdr;
    iris_msg_hdr_t resp_hdr;
    iris_msg_hdr_init(&req_hdr, IRIS_PROTO_DRIVER, IRIS_GPU_OP_FLUSH, ++g_gpu_txid, sizeof(freq));

    return iris_channel_call(g_gpu_channel,
                             &req_hdr, &freq,
                             NULL, 0,
                             &resp_hdr, NULL, 0, NULL,
                             NULL, 0, NULL,
                             ZX_TIME_INFINITE);
}

/* ==============================================================================
 * Dirty Damage Rect Tracking Helpers
 * ============================================================================== */

void dirty_rect_union(int32_t x, int32_t y, uint32_t w, uint32_t h) {
    if (w == 0 || h == 0) return;
    if (!g_dirty_active) {
        g_dirty_rect.x = x;
        g_dirty_rect.y = y;
        g_dirty_rect.w = w;
        g_dirty_rect.h = h;
        g_dirty_active = true;
        return;
    }

    int32_t r1_x2 = g_dirty_rect.x + (int32_t)g_dirty_rect.w;
    int32_t r1_y2 = g_dirty_rect.y + (int32_t)g_dirty_rect.h;
    int32_t r2_x2 = x + (int32_t)w;
    int32_t r2_y2 = y + (int32_t)h;

    int32_t min_x = (x < g_dirty_rect.x) ? x : g_dirty_rect.x;
    int32_t min_y = (y < g_dirty_rect.y) ? y : g_dirty_rect.y;
    int32_t max_x = (r2_x2 > r1_x2) ? r2_x2 : r1_x2;
    int32_t max_y = (r2_y2 > r1_y2) ? r2_y2 : r1_y2;

    g_dirty_rect.x = min_x;
    g_dirty_rect.y = min_y;
    g_dirty_rect.w = (uint32_t)(max_x - min_x);
    g_dirty_rect.h = (uint32_t)(max_y - min_y);
}

void dirty_rect_union_window(const comp_window_t* win) {
    if (!win) return;
    uint32_t fw = win->client_w + (2u * IRIS_WIN_BORDER_PX);
    uint32_t fh = win->client_h + IRIS_WIN_TITLEBAR_H + (2u * IRIS_WIN_BORDER_PX);
    dirty_rect_union(win->x, win->y, fw, fh);
}

/* ==============================================================================
 * Desktop Wallpaper, Welcome Window & Crash Dialog
 * ============================================================================== */

/* ==============================================================================
 * Modal Error & Out-of-Memory Dialogs (Light Metro Style)
 * ============================================================================== */

static char                g_dialog_headline[128] = "The display server restarted because of a problem.";
static iris_sys_app_info_t g_oom_apps[16];
static uint32_t            g_oom_app_count = 0;

void close_crash_dialog(void) {
    if (!g_crash_dialog_active) return;
    g_crash_dialog_active = false;
    g_oom_dialog_active   = false;
    g_oom_app_count       = 0;
    g_drag_crash          = false;
    if (g_crash_surface) {
        pixman_image_unref(g_crash_surface);
        g_crash_surface = NULL;
    }
    if (g_crash_pixels) {
        free(g_crash_pixels);
        g_crash_pixels = NULL;
    }
    dirty_rect_union(0, 0, g_fb_width, g_fb_height);
}

void render_crash_dialog_contents(void) {
    if (!g_crash_surface || !g_crash_pixels) return;
    uint32_t cw = g_crash_win.client_w;
    uint32_t ch = g_crash_win.client_h;

    /* Flat Light Metro background (#FFFFFF) */
    fill_rect_pixman(g_crash_surface, 0, 0, cw, ch, 0xFFFFFFFFu);

    /* Accent bar / warning badge */
    uint32_t badge_col = g_oom_dialog_active ? 0xFFD97706u : 0xFFDC2626u;
    fill_rect_pixman(g_crash_surface, 20, 18, 20, 20, badge_col);
    draw_text_ft_styled(g_crash_pixels, cw, ch, 27, 20, 14, FONT_STYLE_BOLD, "!", 0xFFFFFFFFu);

    /* Message header */
    draw_text_ft_styled(g_crash_pixels, cw, ch, 50, 19, 15,
                        FONT_STYLE_BOLD, g_dialog_headline, 0xFF111827u);

    if (g_oom_dialog_active) {
        draw_text_ft(g_crash_pixels, cw, ch, 20, 48, 12,
                     "Close one or more applications below to free up memory and continue.",
                     0xFF4B5563u);

        /* Running apps list box */
        uint32_t box_x = 20u;
        uint32_t box_y = 74u;
        uint32_t box_w = cw - 40u;
        uint32_t box_h = ch - 134u;
        fill_rect_pixman(g_crash_surface, (int32_t)box_x, (int32_t)box_y, box_w, box_h, 0xFFF9FAFBu);
        fill_rect_pixman(g_crash_surface, (int32_t)box_x, (int32_t)box_y, box_w, 1u, 0xFFD1D5DBu);
        fill_rect_pixman(g_crash_surface, (int32_t)box_x, (int32_t)(box_y + box_h - 1u), box_w, 1u, 0xFFD1D5DBu);
        fill_rect_pixman(g_crash_surface, (int32_t)box_x, (int32_t)box_y, 1u, box_h, 0xFFD1D5DBu);
        fill_rect_pixman(g_crash_surface, (int32_t)(box_x + box_w - 1u), (int32_t)box_y, 1u, box_h, 0xFFD1D5DBu);

        if (g_oom_app_count == 0) {
            draw_text_ft(g_crash_pixels, cw, ch, (int32_t)box_x + 14, (int32_t)box_y + 16, 12,
                         "No running applications found.", 0xFF6B7280u);
        } else {
            uint32_t max_rows = (box_h - 8u) / 34u;
            for (uint32_t i = 0; i < g_oom_app_count && i < max_rows; ++i) {
                int32_t ry = (int32_t)box_y + 4 + (int32_t)(i * 34u);
                if (i > 0) {
                    fill_rect_pixman(g_crash_surface, (int32_t)box_x + 8, ry - 1, box_w - 16u, 1u, 0xFFE5E7EBu);
                }
                const char* label = (g_oom_apps[i].name[0] != '\0') ? g_oom_apps[i].name : g_oom_apps[i].path;
                draw_text_ft_styled(g_crash_pixels, cw, ch, (int32_t)box_x + 12, ry + 8, 13,
                                    FONT_STYLE_BOLD, label, 0xFF111827u);

                /* Flat "Force Quit" button */
                int32_t qx = (int32_t)(box_x + box_w) - 96;
                int32_t qy = ry + 4;
                fill_rect_pixman(g_crash_surface, qx, qy, 86u, 24u, 0xFFDC2626u);
                draw_text_ft_styled(g_crash_pixels, cw, ch, qx + 12, qy + 5, 11,
                                    FONT_STYLE_BOLD, "Force Quit", 0xFFFFFFFFu);
            }
        }

        /* "Close" Button at bottom right */
        int32_t btn_x = (int32_t)cw - 110;
        int32_t btn_y = (int32_t)ch - 44;
        fill_rect_pixman(g_crash_surface, btn_x, btn_y, 90u, 28u, 0xFF2563EBu);
        draw_text_ft_styled(g_crash_pixels, cw, ch, btn_x + 26, btn_y + 7, 13,
                            FONT_STYLE_BOLD, "Close", 0xFFFFFFFFu);
        return;
    }

    /* Clean details container (#F9FAFB with 1px #D1D5DB border) */
    uint32_t box_x = 20u;
    uint32_t box_y = 50u;
    uint32_t box_w = cw - 40u;
    uint32_t box_h = ch - 110u;
    fill_rect_pixman(g_crash_surface, (int32_t)box_x, (int32_t)box_y, box_w, box_h, 0xFFF9FAFBu);
    fill_rect_pixman(g_crash_surface, (int32_t)box_x, (int32_t)box_y, box_w, 1u, 0xFFD1D5DBu);
    fill_rect_pixman(g_crash_surface, (int32_t)box_x, (int32_t)(box_y + box_h - 1u), box_w, 1u, 0xFFD1D5DBu);
    fill_rect_pixman(g_crash_surface, (int32_t)box_x, (int32_t)box_y, 1u, box_h, 0xFFD1D5DBu);
    fill_rect_pixman(g_crash_surface, (int32_t)(box_x + box_w - 1u), (int32_t)box_y, 1u, box_h, 0xFFD1D5DBu);

    /* Render details text line by line using FreeType UI font */
    char line[128];
    const char* ptr = g_crash_details;
    int32_t line_y = (int32_t)box_y + 12;
    while (*ptr != '\0' && (uint32_t)line_y + 16u < box_y + box_h) {
        size_t len = 0;
        while (ptr[len] != '\0' && ptr[len] != '\n' && len < sizeof(line) - 1) {
            line[len] = ptr[len];
            len++;
        }
        line[len] = '\0';
        draw_text_ft(g_crash_pixels, cw, ch, (int32_t)box_x + 14, line_y, 13, line, 0xFF374151u);
        line_y += 20;
        if (ptr[len] == '\n') len++;
        ptr += len;
    }

    /* "OK" Button at bottom right */
    int32_t btn_x = (int32_t)cw - 110;
    int32_t btn_y = (int32_t)ch - 44;
    uint32_t btn_w = 90u;
    uint32_t btn_h = 28u;
    fill_rect_pixman(g_crash_surface, btn_x, btn_y, btn_w, btn_h, 0xFF2563EBu);
    draw_text_ft_styled(g_crash_pixels, cw, ch, btn_x + 34, btn_y + 7, 13,
                        FONT_STYLE_BOLD, "OK", 0xFFFFFFFFu);
}

void compositor_show_error_dialog(const char* title, const char* headline, const char* details) {
    if (g_crash_dialog_active) {
        close_crash_dialog();
    }
    uint32_t cw = 520u;
    uint32_t ch = 220u;
    g_crash_pixels = (uint32_t*)calloc((size_t)cw * ch, sizeof(uint32_t));
    if (!g_crash_pixels) return;
    g_crash_surface = pixman_image_create_bits(PIXMAN_a8r8g8b8, (int)cw, (int)ch, g_crash_pixels, (int)(cw * 4u));
    if (!g_crash_surface) {
        free(g_crash_pixels);
        g_crash_pixels = NULL;
        return;
    }

    memset(&g_crash_win, 0, sizeof(g_crash_win));
    g_crash_win.window_id = 0xFFFEu;
    g_crash_win.client_w = cw;
    g_crash_win.client_h = ch;
    g_crash_win.x = (int32_t)(g_fb_width - (cw + 2u * IRIS_WIN_BORDER_PX)) / 2;
    g_crash_win.y = (int32_t)(g_fb_height - (ch + IRIS_WIN_TITLEBAR_H + 2u * IRIS_WIN_BORDER_PX)) / 2;
    g_crash_win.client_surface = g_crash_surface;
    snprintf(g_crash_win.title, sizeof(g_crash_win.title), "%s",
             (title && title[0] != '\0') ? title : "System Notice");
    snprintf(g_dialog_headline, sizeof(g_dialog_headline), "%s",
             (headline && headline[0] != '\0') ? headline : "An error occurred.");
    snprintf(g_crash_details, sizeof(g_crash_details), "%s",
             (details && details[0] != '\0') ? details : "No additional details available.");

    g_oom_dialog_active = false;
    render_crash_dialog_contents();
    g_crash_dialog_active = true;
    dirty_rect_union(g_crash_win.x, g_crash_win.y,
                     cw + 2u * IRIS_WIN_BORDER_PX,
                     ch + IRIS_WIN_TITLEBAR_H + 2u * IRIS_WIN_BORDER_PX);
}

void compositor_show_oom_dialog(void) {
    if (g_crash_dialog_active) {
        close_crash_dialog();
    }
    g_oom_app_count = 0;
    login_list_running_apps(g_oom_apps, 16u, &g_oom_app_count);

    uint32_t cw = 520u;
    uint32_t ch = 320u;
    g_crash_pixels = (uint32_t*)calloc((size_t)cw * ch, sizeof(uint32_t));
    if (!g_crash_pixels) return;
    g_crash_surface = pixman_image_create_bits(PIXMAN_a8r8g8b8, (int)cw, (int)ch, g_crash_pixels, (int)(cw * 4u));
    if (!g_crash_surface) {
        free(g_crash_pixels);
        g_crash_pixels = NULL;
        return;
    }

    memset(&g_crash_win, 0, sizeof(g_crash_win));
    g_crash_win.window_id = 0xFFFEu;
    g_crash_win.client_w = cw;
    g_crash_win.client_h = ch;
    g_crash_win.x = (int32_t)(g_fb_width - (cw + 2u * IRIS_WIN_BORDER_PX)) / 2;
    g_crash_win.y = (int32_t)(g_fb_height - (ch + IRIS_WIN_TITLEBAR_H + 2u * IRIS_WIN_BORDER_PX)) / 2;
    g_crash_win.client_surface = g_crash_surface;
    snprintf(g_crash_win.title, sizeof(g_crash_win.title), "Force Quit Applications");
    snprintf(g_dialog_headline, sizeof(g_dialog_headline), "Your system has run out of application memory.");

    g_oom_dialog_active = true;
    render_crash_dialog_contents();
    g_crash_dialog_active = true;
    dirty_rect_union(g_crash_win.x, g_crash_win.y,
                     cw + 2u * IRIS_WIN_BORDER_PX,
                     ch + IRIS_WIN_TITLEBAR_H + 2u * IRIS_WIN_BORDER_PX);
}

bool oom_dialog_handle_click(int32_t local_x, int32_t local_y) {
    if (!g_oom_dialog_active) return false;
    uint32_t cw = g_crash_win.client_w;
    uint32_t ch = g_crash_win.client_h;
    uint32_t box_x = 20u;
    uint32_t box_y = 74u;
    uint32_t box_w = cw - 40u;
    uint32_t box_h = ch - 134u;
    uint32_t max_rows = (box_h - 8u) / 34u;
    int32_t qx = (int32_t)(box_x + box_w) - 96;

    for (uint32_t i = 0; i < g_oom_app_count && i < max_rows; ++i) {
        int32_t qy = (int32_t)box_y + 8 + (int32_t)(i * 34u);
        if (local_x >= qx && local_x < qx + 86 && local_y >= qy && local_y < qy + 24) {
            login_kill_app(g_oom_apps[i].pid);
            for (uint32_t j = i; j + 1 < g_oom_app_count; ++j) {
                g_oom_apps[j] = g_oom_apps[j + 1];
            }
            if (g_oom_app_count > 0) g_oom_app_count--;
            render_crash_dialog_contents();
            dirty_rect_union_window(&g_crash_win);
            return true;
        }
    }
    return false;
}

void init_crash_dialog(const char* details) {
    compositor_show_error_dialog("System Notice",
                                 "The display server restarted because of a problem.",
                                 (details && details[0] != '\0')
                                     ? details
                                     : "The display server recovered automatically.");
}

void compositor_show_panic_overlay(const iris_compositor_panic_req_t* req) {
    if (!req || !g_backbuf_surface || !g_backbuf_pixels || !g_scanout_surface) return;

    /* 1. Re-render current desktop into backbuffer cleanly, then apply OS X semi-transparent dark curtain */
    update_screen(0, 0, g_fb_width, g_fb_height);
    fill_rect_pixman_over(g_backbuf_surface, 0, 0, g_fb_width, g_fb_height, 0xB8000000u);

    /* 2. Centered solid black panic box (560x232, crisp 1px border) */
    uint32_t bw = 560u;
    uint32_t bh = 232u;
    if (bw + 40u > g_fb_width)  bw = (g_fb_width > 40u) ? (g_fb_width - 40u) : g_fb_width;
    if (bh + 40u > g_fb_height) bh = (g_fb_height > 40u) ? (g_fb_height - 40u) : g_fb_height;
    int32_t bx = (int32_t)(g_fb_width - bw) / 2;
    int32_t by = (int32_t)(g_fb_height - bh) / 2;

    fill_rect_pixman(g_backbuf_surface, bx, by, bw, bh, 0xFF0A0A0Eu);
    fill_rect_pixman(g_backbuf_surface, bx, by, bw, 1u, 0xFF374151u);
    fill_rect_pixman(g_backbuf_surface, bx, by + (int32_t)bh - 1, bw, 1u, 0xFF374151u);
    fill_rect_pixman(g_backbuf_surface, bx, by, 1u, bh, 0xFF374151u);
    fill_rect_pixman(g_backbuf_surface, bx + (int32_t)bw - 1, by, 1u, bh, 0xFF374151u);

    /* Top red accent strip */
    fill_rect_pixman(g_backbuf_surface, bx, by, bw, 3u, 0xFFDC2626u);

    /* Headline */
    draw_text_ft_styled(g_backbuf_pixels, g_fb_width, g_fb_height,
                        bx + 28, by + 28, 16, FONT_STYLE_BOLD,
                        "Your computer ran into a problem and needs to restart.",
                        0xFFFFFFFFu);

    /* Failing service & reason */
    char svc_line[128];
    snprintf(svc_line, sizeof(svc_line), "Critical service stopped: %s",
             (req->service[0] != '\0') ? req->service : "system");
    draw_text_ft(g_backbuf_pixels, g_fb_width, g_fb_height,
                 bx + 28, by + 64, 13, svc_line, 0xFFD1D5DBu);

    const char* reason = (req->reason[0] != '\0')
                             ? req->reason
                             : "A required system component terminated unexpectedly.";
    draw_text_ft(g_backbuf_pixels, g_fb_width, g_fb_height,
                 bx + 28, by + 88, 12, reason, 0xFF9CA3AFu);

    /* Progress bar + percentage */
    uint32_t pct = (req->progress_pct > 100u) ? 100u : req->progress_pct;
    int32_t bar_x = bx + 28;
    int32_t bar_y = by + 148;
    uint32_t bar_w = bw - 56u;
    uint32_t bar_h = 6u;
    fill_rect_pixman(g_backbuf_surface, bar_x, bar_y, bar_w, bar_h, 0xFF1F2937u);
    uint32_t fill_w = (bar_w * pct) / 100u;
    if (fill_w > 0) {
        fill_rect_pixman(g_backbuf_surface, bar_x, bar_y, fill_w, bar_h, 0xFFE5E7EBu);
    }

    char prog_line[96];
    if (pct >= 100u) {
        snprintf(prog_line, sizeof(prog_line), "Crash log collected (100%%). Restarting now...");
    } else {
        snprintf(prog_line, sizeof(prog_line), "Collecting crash information... %u%%", pct);
    }
    draw_text_ft(g_backbuf_pixels, g_fb_width, g_fb_height,
                 bx + 28, by + 168, 12, prog_line, 0xFF9CA3AFu);

    /* 3. Copy backbuffer directly to scanout and flush GPU immediately */
    pixman_image_composite32(PIXMAN_OP_SRC,
                             g_backbuf_surface, NULL, g_scanout_surface,
                             0, 0, 0, 0, 0, 0,
                             (int32_t)g_fb_width, (int32_t)g_fb_height);
    flush_gpu_scanout(0, 0, g_fb_width, g_fb_height);
}

/* ==============================================================================
 * Haiku-Style 5-Stage Boot Splash & Wallpaper Cross-Fade State
 * ============================================================================== */

bool     g_boot_splash_active = false;
uint32_t g_boot_stage         = 0;

static char*  g_boot_eye_svg_mem = NULL;
static size_t g_boot_eye_svg_len = 0;

void set_boot_splash_eye_svg(const char* data, size_t len) {
    if (g_boot_eye_svg_mem) {
        free(g_boot_eye_svg_mem);
        g_boot_eye_svg_mem = NULL;
        g_boot_eye_svg_len = 0;
    }
    if (data && len > 0) {
        g_boot_eye_svg_mem = (char*)malloc(len + 1);
        if (g_boot_eye_svg_mem) {
            memcpy(g_boot_eye_svg_mem, data, len);
            g_boot_eye_svg_mem[len] = '\0';
            g_boot_eye_svg_len = len;
        }
    }
}

static void render_boot_logo_svg(uint32_t* dst_pixels, uint32_t fb_w, uint32_t fb_h,
                                 int32_t dst_x, int32_t dst_y, uint32_t dst_w, uint32_t dst_h);

static uint32_t g_last_full_boot_stage  = 0xFFFFFFFFu;
static bool     g_suppress_screen_flush = false;

void render_boot_splash_ex(uint32_t stage, uint32_t stage_alpha) {
    if (!g_backbuf_pixels || !g_backbuf_surface) return;
    g_boot_stage = stage;
    if (stage_alpha > 256u) stage_alpha = 256u;

    const uint32_t card_w = 580u;
    const uint32_t card_h = 390u;
    const int32_t  card_x = ((int32_t)g_fb_width  - (int32_t)card_w) / 2;
    const int32_t  card_y = ((int32_t)g_fb_height - (int32_t)card_h) / 2;
    const uint32_t q1     = card_h / 4u;
    const uint32_t q3     = (card_h * 3u) / 4u;

    static const uint32_t k_boot_icons[5] = {
        0xE322u, /* Stage 1: memory (Kernel/PCIe) */
        0xE30Cu, /* Stage 2: desktop_windows (GPU/Input/PTY) */
        0xE1DBu, /* Stage 3: storage (VirtIO Block) */
        0xE32Au, /* Stage 4: security (iris_crypt + VFS) */
        0xEB9Bu  /* Stage 5: rocket_launch (Session Ready) */
    };

    const int32_t icon_size = 32;
    const int32_t spacing   = 68;
    const int32_t start_x   = card_x + ((int32_t)card_w / 2) - (2 * spacing) - (icon_size / 2);
    const int32_t icon_y    = card_y + 280;

    /* Fast-path 60 FPS partial update when only the active stage icon's fade-in alpha changes */
    if (stage == g_last_full_boot_stage && stage >= 1u && stage <= 5u) {
        uint32_t idx = stage - 1u;
        int32_t ix = start_x + (int32_t)(idx * (uint32_t)spacing);
        for (int32_t row = 0; row < icon_size; row++) {
            int32_t sy = icon_y + row;
            uint32_t rel_y = (uint32_t)(sy - card_y);
            uint32_t bg = 0xFFFFFFFFu;
            if (rel_y > q3) {
                uint32_t d = card_h - q3;
                uint32_t t = ((rel_y - q3) * (255u - 0xCCu)) / (d ? d : 1u);
                uint32_t c = 255u - t;
                bg = 0xFF000000u | (c << 16) | (c << 8) | c;
            }
            uint32_t* dst_row = g_backbuf_pixels + (size_t)sy * g_fb_width + (size_t)ix;
            for (int32_t col_x = 0; col_x < icon_size; col_x++) {
                dst_row[col_x] = bg;
            }
        }
        uint32_t inv = 256u - stage_alpha;
        uint32_t r = (0xB0u * inv + 0x11u * stage_alpha) >> 8;
        uint32_t g = (0xB6u * inv + 0x11u * stage_alpha) >> 8;
        uint32_t b = (0xC0u * inv + 0x11u * stage_alpha) >> 8;
        uint32_t col = 0xFF000000u | (r << 16) | (g << 8) | b;
        draw_material_icon(g_backbuf_pixels, g_fb_width, g_fb_height,
                           ix, icon_y, (uint32_t)icon_size, k_boot_icons[idx], col);
        update_screen(ix, icon_y, (uint32_t)icon_size, (uint32_t)icon_size);
        return;
    }

    g_last_full_boot_stage = stage;

    /* 1. Pure black full-screen backdrop */
    fill_rect_pixman(g_backbuf_surface, 0, 0, g_fb_width, g_fb_height, 0xFF000000u);

    /* 2. Centered frosted-white card matching the login window design (580x390) */
    fill_rect_vgradient_over(g_backbuf_pixels, g_fb_width, g_fb_height, card_x, card_y,
                             card_w, q1, 0xCCFFFFFFu, 0xFFFFFFFFu);
    fill_rect_vgradient_over(g_backbuf_pixels, g_fb_width, g_fb_height, card_x, card_y + (int32_t)q1,
                             card_w, q3 - q1, 0xFFFFFFFFu, 0xFFFFFFFFu);
    fill_rect_vgradient_over(g_backbuf_pixels, g_fb_width, g_fb_height, card_x, card_y + (int32_t)q3,
                             card_w, card_h - q3, 0xFFFFFFFFu, 0xCCFFFFFFu);

    /* 3. irisOS vertical logo + wordmark (light_text_vertical.svg, 505:605) */
    const uint32_t logo_w = 176u;
    const uint32_t logo_h = 211u;
    const int32_t  logo_x = card_x + ((int32_t)card_w - (int32_t)logo_w) / 2;
    const int32_t  logo_y = card_y + 48;
    if (g_boot_eye_svg_mem && g_boot_eye_svg_len > 0) {
        render_boot_logo_svg(g_backbuf_pixels, g_fb_width, g_fb_height, logo_x, logo_y, logo_w, logo_h);
    } else {
        render_eye_svg(g_backbuf_pixels, g_fb_width, g_fb_height,
                       card_x + ((int32_t)card_w - 190) / 2, card_y + 56, 190u, 124u, false);
    }

    /* 4. 5 Haiku-style Material Icons (smoothly fading from muted gray to black at 60 FPS) */
    for (uint32_t i = 0; i < 5; i++) {
        uint32_t col = 0xFFB0B6C0u;
        if (stage > 0 && i + 1u < stage) {
            col = 0xFF111111u;
        } else if (stage > 0 && i + 1u == stage) {
            uint32_t inv = 256u - stage_alpha;
            uint32_t r = (0xB0u * inv + 0x11u * stage_alpha) >> 8;
            uint32_t g = (0xB6u * inv + 0x11u * stage_alpha) >> 8;
            uint32_t b = (0xC0u * inv + 0x11u * stage_alpha) >> 8;
            col = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
        draw_material_icon(g_backbuf_pixels, g_fb_width, g_fb_height,
                           start_x + (int32_t)(i * (uint32_t)spacing), icon_y,
                           (uint32_t)icon_size, k_boot_icons[i], col);
    }

    /* 5. Current boot process label below the icons in Inter Display 13px */
    static const char* const k_boot_stage_labels[6] = {
        "Starting Window Compositor...",
        "Initializing VirtIO GPU & Display...",
        "Starting Terminal & Input Subsystem...",
        "Probing VirtIO Block Storage...",
        "Unlocking Encrypted Volume & Mounting VFS...",
        "Preparing Login Session..."
    };
    const char* status_lbl = k_boot_stage_labels[(stage <= 5u) ? stage : 5u];
    int32_t lbl_w = measure_text_ft_ex(FONT_FAMILY_INTER_DISPLAY, FONT_WEIGHT_REGULAR, false, 13, status_lbl);
    draw_text_ft_ex(g_backbuf_pixels, g_fb_width, g_fb_height,
                    card_x + ((int32_t)card_w - lbl_w) / 2, card_y + 334,
                    13, FONT_FAMILY_INTER_DISPLAY, FONT_WEIGHT_REGULAR, false,
                    status_lbl, 0xFF374151u);

    update_screen(0, 0, g_fb_width, g_fb_height);
}

void render_boot_splash(uint32_t stage) {
    render_boot_splash_ex(stage, 256u);
}

static uint32_t*       g_wallpaper_prev_pixels    = NULL;
static bool            g_wallpaper_fade_active    = false;
static uint64_t        g_wallpaper_fade_start     = 0;
#define WALLPAPER_FADE_NS 350000000ULL /* 350 ms */

static uint32_t*       g_boot_login_target_pixels = NULL;
static size_t          g_boot_login_cached_wins   = 0;
static bool            g_boot_login_fade_active   = false;
static uint64_t        g_boot_login_fade_start    = 0;
#define BOOT_LOGIN_FADE_NS 750000000ULL /* 750 ms (~45 frames at 60 FPS) */

static void blend_crossfade_rect(const uint32_t* prev_px, const uint32_t* next_px,
                                 uint32_t* dst_px, int32_t dmg_x, int32_t dmg_y,
                                 uint32_t dmg_w, uint32_t dmg_h, uint32_t alpha_256) {
    if (alpha_256 > 256u) alpha_256 = 256u;
    uint32_t inv = 256u - alpha_256;
    for (uint32_t row = 0; row < dmg_h; row++) {
        int32_t sy = dmg_y + (int32_t)row;
        if (sy < 0 || (uint32_t)sy >= g_fb_height) continue;
        size_t row_off = (size_t)sy * g_fb_width;
        for (uint32_t col = 0; col < dmg_w; col++) {
            int32_t sx = dmg_x + (int32_t)col;
            if (sx < 0 || (uint32_t)sx >= g_fb_width) continue;
            size_t idx = row_off + (size_t)sx;
            uint32_t p0 = prev_px[idx];
            uint32_t p1 = next_px[idx];
            uint32_t rb = (((p0 & 0x00FF00FFu) * inv + (p1 & 0x00FF00FFu) * alpha_256) >> 8) & 0x00FF00FFu;
            uint32_t g  = (((p0 & 0x0000FF00u) * inv + (p1 & 0x0000FF00u) * alpha_256) >> 8) & 0x0000FF00u;
            dst_px[idx] = 0xFF000000u | rb | g;
        }
    }
}

void compositor_capture_boot_splash_frame(void) {
    if (!g_backbuf_pixels || g_fb_width == 0 || g_fb_height == 0) return;
    if (!g_wallpaper_prev_pixels) {
        g_wallpaper_prev_pixels = (uint32_t*)malloc((size_t)g_fb_width * g_fb_height * 4u);
    }
    if (g_wallpaper_prev_pixels) {
        memcpy(g_wallpaper_prev_pixels, g_backbuf_pixels, (size_t)g_fb_width * g_fb_height * 4u);
    }
}

void compositor_invalidate_crossfade_target(void) {
    if (g_boot_login_fade_active) {
        g_boot_login_cached_wins = (size_t)-1;
    }
}

void compositor_begin_boot_to_login_crossfade(void) {
    if (!g_backbuf_pixels || !g_wallpaper_prev_pixels || g_fb_width == 0 || g_fb_height == 0) return;
    if (!g_boot_login_target_pixels) {
        g_boot_login_target_pixels = (uint32_t*)malloc((size_t)g_fb_width * g_fb_height * 4u);
    }
    if (!g_boot_login_target_pixels) return;

    /* Render the initial target screen once offscreen into backbuffer, then snapshot it into target buffer */
    g_boot_login_fade_active = false;
    g_suppress_screen_flush  = true;
    composite_and_flush(0, 0, g_fb_width, g_fb_height);
    g_suppress_screen_flush  = false;
    memcpy(g_boot_login_target_pixels, g_backbuf_pixels, (size_t)g_fb_width * g_fb_height * 4u);
    g_boot_login_cached_wins = g_num_windows;

    /* Keep previous frame in backbuffer at t=0 and start 60 FPS crossfade clock NOW (after all disk I/O) */
    memcpy(g_backbuf_pixels, g_wallpaper_prev_pixels, (size_t)g_fb_width * g_fb_height * 4u);
    g_boot_login_fade_active = true;
    g_boot_login_fade_start  = zx_clock_get_monotonic();
    dirty_rect_union(0, 0, g_fb_width, g_fb_height);
}

void compositor_start_wallpaper_crossfade(const char* new_wallpaper_path) {
    if (!g_wallpaper_surface || !new_wallpaper_path) return;
    compositor_capture_boot_splash_frame();
    if (!load_qoi_wallpaper_aspect_fill(new_wallpaper_path, g_wallpaper_surface, g_fb_width, g_fb_height)) {
        load_qoi_wallpaper_aspect_fill(WALLPAPER_QOI_PATH, g_wallpaper_surface, g_fb_width, g_fb_height);
    }
    compositor_begin_boot_to_login_crossfade();
}

void compositor_tick_wallpaper_crossfade(void) {
    if (!g_wallpaper_fade_active && !g_boot_login_fade_active) return;
    dirty_rect_union(0, 0, g_fb_width, g_fb_height);
}

/* ==============================================================================
 * Lossless QOI Decoder & Dynamic Aspect-Fill Wallpaper Scaler
 * ============================================================================== */

bool load_qoi_wallpaper_aspect_fill(const char* path, pixman_image_t* dst_surface,
                                    uint32_t dst_w, uint32_t dst_h) {
    if (!path || !dst_surface || dst_w == 0 || dst_h == 0) {
        return false;
    }

    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return false;
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long fsize = ftell(fp);
    if (fsize < 22 || fsize > 16 * 1024 * 1024) {
        fclose(fp);
        return false;
    }
    rewind(fp);

    uint8_t* data = (uint8_t*)malloc((size_t)fsize);
    if (!data) {
        fclose(fp);
        return false;
    }

    size_t nread = fread(data, 1, (size_t)fsize, fp);
    fclose(fp);
    if (nread != (size_t)fsize) {
        free(data);
        return false;
    }

    /* Validate 14-byte QOI header ("qoif") */
    if (data[0] != 'q' || data[1] != 'o' || data[2] != 'i' || data[3] != 'f') {
        free(data);
        return false;
    }

    uint32_t src_w = ((uint32_t)data[4] << 24) | ((uint32_t)data[5] << 16) |
                     ((uint32_t)data[6] << 8)  |  (uint32_t)data[7];
    uint32_t src_h = ((uint32_t)data[8] << 24) | ((uint32_t)data[9] << 16) |
                     ((uint32_t)data[10] << 8) |  (uint32_t)data[11];
    uint8_t channels = data[12];

    if (src_w == 0 || src_h == 0 || src_w > 8192u || src_h > 8192u || (channels != 3 && channels != 4)) {
        free(data);
        return false;
    }

    size_t total_px = (size_t)src_w * (size_t)src_h;
    uint32_t* src_pixels = (uint32_t*)malloc(total_px * sizeof(uint32_t));
    if (!src_pixels) {
        free(data);
        return false;
    }

    uint32_t index[64];
    memset(index, 0, sizeof(index));

    uint8_t r = 0, g = 0, b = 0, a = 255;
    size_t pos = 14;
    size_t end_pos = (size_t)fsize - 8;
    uint32_t run = 0;

    for (size_t px = 0; px < total_px; ++px) {
        if (run > 0) {
            run--;
        } else if (pos < end_pos) {
            uint8_t b1 = data[pos++];
            if (b1 == 0xFEu) { /* QOI_OP_RGB */
                if (pos + 3 <= end_pos) {
                    r = data[pos++];
                    g = data[pos++];
                    b = data[pos++];
                }
            } else if (b1 == 0xFFu) { /* QOI_OP_RGBA */
                if (pos + 4 <= end_pos) {
                    r = data[pos++];
                    g = data[pos++];
                    b = data[pos++];
                    a = data[pos++];
                }
            } else if ((b1 & 0xC0u) == 0x00u) { /* QOI_OP_INDEX */
                uint32_t c = index[b1 & 63u];
                r = (uint8_t)((c >> 16) & 0xFFu);
                g = (uint8_t)((c >> 8)  & 0xFFu);
                b = (uint8_t)(c & 0xFFu);
                a = (uint8_t)((c >> 24) & 0xFFu);
            } else if ((b1 & 0xC0u) == 0x40u) { /* QOI_OP_DIFF */
                r = (uint8_t)(r + ((int)((b1 >> 4) & 0x03u) - 2));
                g = (uint8_t)(g + ((int)((b1 >> 2) & 0x03u) - 2));
                b = (uint8_t)(b + ((int)(b1 & 0x03u) - 2));
            } else if ((b1 & 0xC0u) == 0x80u) { /* QOI_OP_LUMA */
                if (pos < end_pos) {
                    uint8_t b2 = data[pos++];
                    int vg = (int)(b1 & 0x3Fu) - 32;
                    r = (uint8_t)(r + vg - 8 + ((int)((b2 >> 4) & 0x0Fu)));
                    g = (uint8_t)(g + vg);
                    b = (uint8_t)(b + vg - 8 + ((int)(b2 & 0x0Fu)));
                }
            } else if ((b1 & 0xC0u) == 0xC0u) { /* QOI_OP_RUN */
                run = (uint32_t)(b1 & 0x3Fu);
            }
            uint32_t hash = ((uint32_t)r * 3u + (uint32_t)g * 5u + (uint32_t)b * 7u + (uint32_t)a * 11u) & 63u;
            index[hash] = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
        src_pixels[px] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    }

    free(data);

    pixman_image_t* src_img = pixman_image_create_bits(PIXMAN_x8r8g8b8,
                                                       (int)src_w, (int)src_h,
                                                       src_pixels, (int)(src_w * 4u));
    if (!src_img) {
        free(src_pixels);
        return false;
    }

    /* Compute dynamic aspect-fill ("cover") transform from dst (dst_w x dst_h) -> src (src_w x src_h) */
    double scale_x = (double)src_w / (double)dst_w;
    double scale_y = (double)src_h / (double)dst_h;
    double scale   = (scale_x < scale_y) ? scale_x : scale_y;
    double off_x   = ((double)src_w - (double)dst_w * scale) * 0.5;
    double off_y   = ((double)src_h - (double)dst_h * scale) * 0.5;

    pixman_transform_t xform;
    pixman_transform_init_identity(&xform);
    xform.matrix[0][0] = pixman_double_to_fixed(scale);
    xform.matrix[1][1] = pixman_double_to_fixed(scale);
    xform.matrix[0][2] = pixman_double_to_fixed(off_x);
    xform.matrix[1][2] = pixman_double_to_fixed(off_y);

    pixman_image_set_transform(src_img, &xform);
    pixman_image_set_filter(src_img, PIXMAN_FILTER_BILINEAR, NULL, 0);
    pixman_image_set_repeat(src_img, PIXMAN_REPEAT_PAD);

    pixman_image_composite32(PIXMAN_OP_SRC,
                             src_img, NULL, dst_surface,
                             0, 0, 0, 0, 0, 0,
                             (int)dst_w, (int)dst_h);

    pixman_image_unref(src_img);
    free(src_pixels);
    return true;
}

/* ==============================================================================
 * SVG Cubic-Bezier Path Rasterizer for /System/Resources/eye_light.svg
 * ============================================================================== */

typedef struct svg_seg {
    float x0, y0, x1, y1;
} svg_seg_t;

#define MAX_SVG_SEGS  2048
#define MAX_SVG_POLYS 16

typedef struct svg_path_poly {
    svg_seg_t segs[MAX_SVG_SEGS];
    size_t    num_segs;
    bool      is_gradient;
} svg_path_poly_t;

static const char* const k_eye_light_paths[9] = {
    "M329.845 58.8253L315.171 68.016C315.171 68.016 312.978 64.7302 307.943 59.7036C310.791 55.5469 313.195 51.6085 315.171 47.6765C324.586 54.2416 329.845 58.8253 329.845 58.8253Z",
    "M323.053 0C323.053 0 328.088 22.0868 315.171 47.6766C311.444 45.051 306.846 42.2081 301.812 38.9297C312.541 28.209 320.641 15.3045 323.053 0Z",
    "M315.171 47.6766C313.195 51.6085 310.79 55.547 307.943 59.7037C304.216 56.2071 298.964 51.8258 291.953 47.2421C295.455 44.8337 298.739 41.9898 301.812 38.9297C306.846 42.208 311.444 45.0509 315.171 47.6766Z",
    "M307.943 59.7038C298.964 72.1645 285.168 84.6335 263.92 95.3468C250.117 89.4429 234.353 84.6335 216.831 81.3626C228.44 78.5113 264.791 68.2334 291.954 47.2422C298.964 51.8259 304.216 56.2073 307.943 59.7038Z",
    "M290.421 108.251C307.29 109.781 349.99 108.912 380 67.5808C380 67.5808 373.869 122.903 318.455 128.59C311.009 121.808 301.812 114.816 290.421 108.251Z",
    "M178.722 129.25C180.254 136.242 184.199 142.153 189.895 145.867C192.081 151.337 193.178 157.459 193.178 163.791C193.178 188.075 175.874 207.964 154.85 207.964C133.601 207.964 116.305 188.075 116.305 163.791C116.305 139.303 133.601 119.617 154.85 119.617C163.829 119.617 172.154 123.338 178.722 129.25Z",
    "M160.546 11.8154C221.212 0.435396 272.02 21.6513 301.812 38.9297C298.739 41.9898 295.456 44.8337 291.954 47.2421C273.778 35.4257 243.332 22.5222 195.147 19.0257C104.471 12.469 28.2584 98.6325 23.6603 103.877C37.6733 86.1644 73.815 28.2089 160.546 11.8154Z",
    "M242.236 107.816C263.92 206.876 203.908 245.153 146.308 245.153C143.46 245.153 140.837 245.153 138.208 244.935C79.2919 241.215 73.815 153.302 87.3919 120.937C109.076 103.877 132.505 90.5308 153.753 88.5644C180.473 85.9462 213.33 95.1294 242.236 107.816ZM229.537 123.338C229.537 108.686 218.146 96.6669 203.908 96.6669C189.676 96.6669 178.061 108.686 178.061 123.338C178.061 125.304 178.278 127.277 178.722 129.25C172.154 123.338 163.829 119.617 154.85 119.617C133.601 119.617 116.305 139.303 116.305 163.791C116.305 188.075 133.601 207.964 154.85 207.964C175.874 207.964 193.178 188.075 193.178 163.791C193.178 157.459 192.081 151.337 189.895 145.867C193.832 148.704 198.649 150.241 203.908 150.241C218.146 150.241 229.537 138.207 229.537 123.338Z",
    "M318.454 128.59C331.378 139.956 338.164 150.459 338.606 155.928C340.14 172.981 290.421 232.249 282.096 236.181C273.996 239.901 262.605 231.154 262.605 231.154C262.605 231.154 293.704 201.632 308.161 178.893C312.977 171.233 316.043 164.24 315.171 159.424C313.639 148.486 281.216 124.869 242.236 107.816C213.33 95.1295 180.473 85.9462 153.753 88.5645C132.505 90.5309 109.076 103.877 87.3919 120.938C56.2853 145.643 28.913 177.79 16.8676 194.85C12.0445 201.414 9.42226 205.999 9.42226 207.529C9.85743 214.754 38.5529 229.841 38.5529 229.841C38.5529 229.841 0 227.868 0 210.38C0 192.877 42.9334 76.3285 159.667 75.8782C180.473 75.8782 199.535 77.8586 216.831 81.3625C234.353 84.6334 250.117 89.4428 263.92 95.3468C273.777 99.2852 282.539 103.659 290.421 108.251C301.812 114.815 311.009 121.807 318.454 128.59Z"
};

static const char* svg_skip_ws(const char* p) {
    while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static float svg_parse_float(const char** io_p) {
    const char* p = svg_skip_ws(*io_p);
    float sign = 1.0f;
    if (*p == '-') { sign = -1.0f; p++; }
    else if (*p == '+') { p++; }
    float val = 0.0f;
    while (*p >= '0' && *p <= '9') {
        val = val * 10.0f + (float)(*p - '0');
        p++;
    }
    if (*p == '.') {
        p++;
        float frac = 0.1f;
        while (*p >= '0' && *p <= '9') {
            val += (float)(*p - '0') * frac;
            frac *= 0.1f;
            p++;
        }
    }
    *io_p = p;
    return val * sign;
}

static void svg_add_seg(svg_path_poly_t* poly, float x0, float y0, float x1, float y1) {
    if (poly->num_segs < MAX_SVG_SEGS && (x0 != x1 || y0 != y1)) {
        poly->segs[poly->num_segs++] = (svg_seg_t){ x0, y0, x1, y1 };
    }
}

static void svg_parse_path_string(const char* d_str, bool is_grad, svg_path_poly_t* out_poly) {
    memset(out_poly, 0, sizeof(*out_poly));
    out_poly->is_gradient = is_grad;

    const char* p = d_str;
    float cur_x = 0.0f, cur_y = 0.0f;
    float start_x = 0.0f, start_y = 0.0f;
    char cmd = 0;

    while (*p) {
        p = svg_skip_ws(p);
        if (!*p) break;
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')) {
            cmd = *p++;
        }
        if (cmd == 'M') {
            cur_x = start_x = svg_parse_float(&p);
            cur_y = start_y = svg_parse_float(&p);
            cmd = 'L';
        } else if (cmd == 'L') {
            float nx = svg_parse_float(&p);
            float ny = svg_parse_float(&p);
            svg_add_seg(out_poly, cur_x, cur_y, nx, ny);
            cur_x = nx;
            cur_y = ny;
        } else if (cmd == 'H') {
            float nx = svg_parse_float(&p);
            svg_add_seg(out_poly, cur_x, cur_y, nx, cur_y);
            cur_x = nx;
        } else if (cmd == 'V') {
            float ny = svg_parse_float(&p);
            svg_add_seg(out_poly, cur_x, cur_y, cur_x, ny);
            cur_y = ny;
        } else if (cmd == 'C') {
            float x1 = svg_parse_float(&p);
            float y1 = svg_parse_float(&p);
            float x2 = svg_parse_float(&p);
            float y2 = svg_parse_float(&p);
            float x3 = svg_parse_float(&p);
            float y3 = svg_parse_float(&p);
            float px = cur_x, py = cur_y;
            const int steps = 10;
            for (int s = 1; s <= steps; ++s) {
                float t = (float)s / (float)steps;
                float u = 1.0f - t;
                float b0 = u * u * u;
                float b1 = 3.0f * u * u * t;
                float b2 = 3.0f * u * t * t;
                float b3 = t * t * t;
                float qx = b0 * cur_x + b1 * x1 + b2 * x2 + b3 * x3;
                float qy = b0 * cur_y + b1 * y1 + b2 * y2 + b3 * y3;
                svg_add_seg(out_poly, px, py, qx, qy);
                px = qx;
                py = qy;
            }
            cur_x = x3;
            cur_y = y3;
        } else if (cmd == 'Z' || cmd == 'z') {
            svg_add_seg(out_poly, cur_x, cur_y, start_x, start_y);
            cur_x = start_x;
            cur_y = start_y;
            cmd = 0;
        } else {
            p++;
        }
    }
}

static bool svg_point_in_poly(const svg_path_poly_t* poly, float px, float py) {
    bool inside = false;
    for (size_t i = 0; i < poly->num_segs; ++i) {
        float x0 = poly->segs[i].x0, y0 = poly->segs[i].y0;
        float x1 = poly->segs[i].x1, y1 = poly->segs[i].y1;
        if (((y0 > py) != (y1 > py)) &&
            (px < (x1 - x0) * (py - y0) / (y1 - y0) + x0)) {
            inside = !inside;
        }
    }
    return inside;
}

typedef struct eye_svg_cache_entry {
    uint32_t  w;
    uint32_t  h;
    uint8_t   variant; /* 0 = eye_light, 1 = eye_dark, 2 = boot_logo */
    uint32_t* argb;    /* Pre-rasterized (cov << 24) | (fg_r << 16) | (fg_g << 8) | fg_b */
} eye_svg_cache_entry_t;

static eye_svg_cache_entry_t g_eye_svg_cache[4];

static void svg_parse_viewbox_and_grad(const char* svg_src,
                                       float* out_vb_w, float* out_vb_h,
                                       float* out_gy0, float* out_gy1) {
    *out_vb_w = 380.0f;
    *out_vb_h = 248.0f;
    *out_gy0  = 88.1167f;
    *out_gy1  = 245.153f;
    if (!svg_src) return;

    const char* vb = strstr(svg_src, "viewBox=\"");
    if (vb) {
        const char* p = vb + 9;
        (void)svg_parse_float(&p);
        (void)svg_parse_float(&p);
        float w = svg_parse_float(&p);
        float h = svg_parse_float(&p);
        if (w > 1.0f && h > 1.0f) {
            *out_vb_w = w;
            *out_vb_h = h;
        }
    }

    const char* lg = strstr(svg_src, "<linearGradient");
    if (lg) {
        const char* lg_end = strchr(lg, '>');
        const char* y1a = strstr(lg, "y1=\"");
        const char* y2a = strstr(lg, "y2=\"");
        if (lg_end && y1a && y1a < lg_end && y2a && y2a < lg_end) {
            const char* p1 = y1a + 4;
            const char* p2 = y2a + 4;
            float gy0 = svg_parse_float(&p1);
            float gy1 = svg_parse_float(&p2);
            if (gy1 > gy0 + 1.0f) {
                *out_gy0 = gy0;
                *out_gy1 = gy1;
            }
        }
    }
}

static void render_svg_internal(uint32_t* dst_pixels, uint32_t fb_w, uint32_t fb_h,
                                int32_t dst_x, int32_t dst_y, uint32_t dst_w, uint32_t dst_h,
                                const char* svg_mem, bool dark_mode, uint8_t variant) {
    if (!dst_pixels || dst_w == 0 || dst_h == 0) return;

    int32_t cx0, cy0, cx1, cy1;
    compute_pixel_clip(dst_pixels, fb_w, fb_h, &cx0, &cy0, &cx1, &cy1);

    int32_t x0 = (dst_x > cx0) ? dst_x : cx0;
    int32_t y0 = (dst_y > cy0) ? dst_y : cy0;
    int32_t x1 = (dst_x + (int32_t)dst_w < cx1) ? (dst_x + (int32_t)dst_w) : cx1;
    int32_t y1 = (dst_y + (int32_t)dst_h < cy1) ? (dst_y + (int32_t)dst_h) : cy1;
    if (x0 >= x1 || y0 >= y1) return;

    const uint32_t* cached_argb = NULL;
    int free_slot = -1;
    for (int i = 0; i < 4; ++i) {
        if (g_eye_svg_cache[i].argb != NULL &&
            g_eye_svg_cache[i].w == dst_w &&
            g_eye_svg_cache[i].h == dst_h &&
            g_eye_svg_cache[i].variant == variant) {
            cached_argb = g_eye_svg_cache[i].argb;
            break;
        }
        if (g_eye_svg_cache[i].argb == NULL && free_slot < 0) {
            free_slot = i;
        }
    }

    if (!cached_argb) {
        uint32_t* raster = (uint32_t*)calloc((size_t)dst_w * dst_h, sizeof(uint32_t));
        if (!raster) return;

        svg_path_poly_t* polys = (svg_path_poly_t*)calloc(MAX_SVG_POLYS, sizeof(svg_path_poly_t));
        if (!polys) {
            free(raster);
            return;
        }

        size_t num_polys = 0;
        const char* svg_src = svg_mem;
        char* svg_file_buf = NULL;

        if (!svg_src) {
            FILE* fp = fopen(dark_mode ? EYE_DARK_SVG_PATH : EYE_LIGHT_SVG_PATH, "rb");
            if (fp) {
                svg_file_buf = (char*)malloc(16384);
                if (svg_file_buf) {
                    size_t nr = fread(svg_file_buf, 1, 16383, fp);
                    svg_file_buf[nr] = '\0';
                    svg_src = svg_file_buf;
                }
                fclose(fp);
            }
        }

        float vb_w = 380.0f, vb_h = 248.0f, grad_y0 = 88.1167f, grad_y1 = 245.153f;
        svg_parse_viewbox_and_grad(svg_src, &vb_w, &vb_h, &grad_y0, &grad_y1);

        if (svg_src) {
            const char* cur = svg_src;
            while (num_polys < MAX_SVG_POLYS && (cur = strchr(cur, '<')) != NULL) {
                if (strncmp(cur, "<path", 5) != 0) {
                    cur++;
                    continue;
                }
                const char* tag_end = strchr(cur, '>');
                if (!tag_end) break;
                const char* fill_blk = strstr(cur, "fill=\"black\"");
                if (dark_mode && fill_blk && fill_blk < tag_end) {
                    cur = tag_end + 1;
                    continue;
                }
                const char* d_attr = strstr(cur, "d=\"");
                if (d_attr && d_attr < tag_end) {
                    d_attr += 3;
                    const char* d_end = strchr(d_attr, '"');
                    if (d_end && d_end < tag_end) {
                        size_t d_len = (size_t)(d_end - d_attr);
                        char* d_copy = (char*)malloc(d_len + 1);
                        if (d_copy) {
                            memcpy(d_copy, d_attr, d_len);
                            d_copy[d_len] = '\0';
                            const char* fill_url = strstr(cur, "fill=\"url(");
                            bool is_grad = (fill_url != NULL && fill_url < tag_end);
                            svg_parse_path_string(d_copy, is_grad, &polys[num_polys++]);
                            free(d_copy);
                        }
                    }
                }
                cur = tag_end + 1;
            }
        }
        if (svg_file_buf) free(svg_file_buf);

        if (num_polys == 0) {
            for (size_t i = 0; i < 9; ++i) {
                if (dark_mode && i == 5) continue;
                svg_parse_path_string(k_eye_light_paths[i], (i == 7), &polys[num_polys++]);
            }
        }

        const uint32_t outline_r = dark_mode ? 255u : 12u;
        const uint32_t outline_g = dark_mode ? 255u : 14u;
        const uint32_t outline_b = dark_mode ? 255u : 18u;

        for (uint32_t py = 0; py < dst_h; ++py) {
            for (uint32_t px = 0; px < dst_w; ++px) {
                uint32_t sum_r = 0, sum_g = 0, sum_b = 0, sum_a = 0;
                for (int sub_y = 0; sub_y < 4; ++sub_y) {
                    float vy = ((float)py + ((float)sub_y + 0.5f) * 0.25f) * (vb_h / (float)dst_h);
                    for (int sub_x = 0; sub_x < 4; ++sub_x) {
                        float vx = ((float)px + ((float)sub_x + 0.5f) * 0.25f) * (vb_w / (float)dst_w);
                        bool hit = false;
                        bool hit_grad = false;
                        if (dark_mode && variant == 1) {
                            float dx = vx - 204.0f;
                            float dy = vy - 123.0f;
                            if (dx * dx + dy * dy <= 29.0f * 29.0f) {
                                hit = true;
                            }
                        }
                        for (size_t p = 0; p < num_polys; ++p) {
                            if (svg_point_in_poly(&polys[p], vx, vy)) {
                                hit = true;
                                hit_grad = polys[p].is_gradient;
                            }
                        }
                        if (hit) {
                            sum_a += 255u;
                            if (hit_grad) {
                                float t = (vy - grad_y0) / (grad_y1 - grad_y0);
                                if (t < 0.0f) t = 0.0f;
                                else if (t > 1.0f) t = 1.0f;
                                sum_r += (uint32_t)(84.0f  + (50.0f  - 84.0f)  * t);
                                sum_g += (uint32_t)(181.0f + (108.0f - 181.0f) * t);
                                sum_b += (uint32_t)(255.0f + (153.0f - 255.0f) * t);
                            } else {
                                sum_r += outline_r;
                                sum_g += outline_g;
                                sum_b += outline_b;
                            }
                        }
                    }
                }
                if (sum_a > 0) {
                    uint32_t cov = (sum_a + 8u) >> 4;
                    uint32_t fg_r = sum_r / (sum_a / 255u);
                    uint32_t fg_g = sum_g / (sum_a / 255u);
                    uint32_t fg_b = sum_b / (sum_a / 255u);
                    raster[(size_t)py * dst_w + px] = (cov << 24) | (fg_r << 16) | (fg_g << 8) | fg_b;
                }
            }
        }

        free(polys);
        int slot = (free_slot >= 0) ? free_slot : 3;
        if (g_eye_svg_cache[slot].argb) free(g_eye_svg_cache[slot].argb);
        g_eye_svg_cache[slot].w       = dst_w;
        g_eye_svg_cache[slot].h       = dst_h;
        g_eye_svg_cache[slot].variant = variant;
        g_eye_svg_cache[slot].argb    = raster;
        cached_argb = raster;
    }

    for (int32_t sy_screen = y0; sy_screen < y1; ++sy_screen) {
        uint32_t py = (uint32_t)(sy_screen - dst_y);
        const uint32_t* src_row = cached_argb + (size_t)py * dst_w;
        uint32_t* dst_row = dst_pixels + (size_t)sy_screen * fb_w;
        for (int32_t sx_screen = x0; sx_screen < x1; ++sx_screen) {
            uint32_t px = (uint32_t)(sx_screen - dst_x);
            uint32_t src = src_row[px];
            uint32_t cov = (src >> 24) & 0xFFu;
            if (cov == 0) continue;
            uint32_t fg_r = (src >> 16) & 0xFFu;
            uint32_t fg_g = (src >> 8)  & 0xFFu;
            uint32_t fg_b = src & 0xFFu;
            dst_row[sx_screen] = alpha_blend_pixel(dst_row[sx_screen], cov, fg_r, fg_g, fg_b);
        }
    }
}

static void render_boot_logo_svg(uint32_t* dst_pixels, uint32_t fb_w, uint32_t fb_h,
                                 int32_t dst_x, int32_t dst_y, uint32_t dst_w, uint32_t dst_h) {
    render_svg_internal(dst_pixels, fb_w, fb_h, dst_x, dst_y, dst_w, dst_h,
                        g_boot_eye_svg_mem, false, 2u);
}

void render_eye_svg(uint32_t* dst_pixels, uint32_t fb_w, uint32_t fb_h,
                    int32_t dst_x, int32_t dst_y, uint32_t dst_w, uint32_t dst_h,
                    bool dark_mode) {
    render_svg_internal(dst_pixels, fb_w, fb_h, dst_x, dst_y, dst_w, dst_h,
                        NULL, dark_mode, dark_mode ? 1u : 0u);
}

void render_eye_light_svg(uint32_t* dst_pixels, uint32_t fb_w, uint32_t fb_h,
                          int32_t dst_x, int32_t dst_y, uint32_t dst_w, uint32_t dst_h) {
    render_eye_svg(dst_pixels, fb_w, fb_h, dst_x, dst_y, dst_w, dst_h, false);
}

/* ==============================================================================
 * Windows-Like Bottom Taskbar (Start Eye Logo, Terminal Icon & System Tray)
 * ============================================================================== */

static void draw_line_thick(pixman_image_t* surf, int32_t x0, int32_t y0,
                            int32_t x1, int32_t y1, uint32_t color) {
    int32_t dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
    int32_t dy = (y1 > y0) ? (y1 - y0) : (y0 - y1);
    int32_t steps = (dx > dy) ? dx : dy;
    if (steps == 0) {
        fill_rect_pixman(surf, x0, y0, 2, 2, color);
        return;
    }
    for (int32_t s = 0; s <= steps; ++s) {
        int32_t px = x0 + (x1 - x0) * s / steps;
        int32_t py = y0 + (y1 - y0) * s / steps;
        fill_rect_pixman(surf, px, py, 2, 2, color);
    }
}

zx_status_t init_desktop_wallpaper(void) {
    uint32_t* wp_pixels = (uint32_t*)calloc((size_t)g_fb_width * g_fb_height, sizeof(uint32_t));
    if (!wp_pixels) {
        return ZX_ERR_NO_MEMORY;
    }

    g_wallpaper_surface = pixman_image_create_bits(PIXMAN_x8r8g8b8,
                                                   (int)g_fb_width,
                                                   (int)g_fb_height,
                                                   wp_pixels,
                                                   (int)g_fb_pitch);
    if (!g_wallpaper_surface) {
        free(wp_pixels);
        return ZX_ERR_NO_MEMORY;
    }

    /* 1. Try loading photographic wallpaper from /System/Resources/wallpaper.qoi with dynamic aspect-fill */
    if (!load_qoi_wallpaper_aspect_fill(WALLPAPER_QOI_PATH, g_wallpaper_surface, g_fb_width, g_fb_height)) {
        /* 2. Fallback: smooth diagonal/vertical linear gradient across desktop using Pixman */
        pixman_point_fixed_t p1 = { pixman_int_to_fixed(0), pixman_int_to_fixed(0) };
        pixman_point_fixed_t p2 = { pixman_int_to_fixed((int)g_fb_width), pixman_int_to_fixed((int)g_fb_height) };

        pixman_gradient_stop_t stops[3] = {
            { 0x00000, argb_to_pixman_color(0xFF181825u) }, /* Catppuccin Mantle */
            { 0x08000, argb_to_pixman_color(0xFF1E1E2Eu) }, /* Catppuccin Base   */
            { 0x10000, argb_to_pixman_color(0xFF313244u) }  /* Catppuccin Surface0 */
        };

        pixman_image_t* grad = pixman_image_create_linear_gradient(&p1, &p2, stops, 3);
        if (grad) {
            pixman_image_composite32(PIXMAN_OP_SRC,
                                     grad, NULL, g_wallpaper_surface,
                                     0, 0, 0, 0, 0, 0,
                                     (int)g_fb_width, (int)g_fb_height);
            pixman_image_unref(grad);
        } else {
            fill_rect_pixman(g_wallpaper_surface, 0, 0, g_fb_width, g_fb_height, 0xFF1E1E2Eu);
        }
    }

    /* 3. Pure photographic wallpaper surface (taskbar rendered dynamically on top) */
    return ZX_OK;
}

/* ==============================================================================
 * Window Compositing Pipeline (With Damage Culling & Occlusion Fast-Path)
 * ============================================================================== */

comp_dirty_rect_t g_active_clip = { 0, 0, 0, 0 };

static inline bool rects_intersect(int32_t ax, int32_t ay, int32_t aw, int32_t ah,
                                   int32_t bx, int32_t by, int32_t bw, int32_t bh) {
    if (aw <= 0 || ah <= 0 || bw <= 0 || bh <= 0) {
        return false;
    }
    return (ax < bx + bw) && (ax + aw > bx) &&
           (ay < by + bh) && (ay + ah > by);
}

static inline bool rect_contains(int32_t outer_x, int32_t outer_y, int32_t outer_w, int32_t outer_h,
                                 int32_t inner_x, int32_t inner_y, int32_t inner_w, int32_t inner_h) {
    return (inner_x >= outer_x) &&
           (inner_y >= outer_y) &&
           (inner_x + inner_w <= outer_x + outer_w) &&
           (inner_y + inner_h <= outer_y + outer_h);
}

void composite_window(const comp_window_t* win, bool is_focused) {
    if (!win || !win->client_surface || win->is_minimized) {
        return;
    }

    uint32_t frame_w = win->client_w + (2u * IRIS_WIN_BORDER_PX);
    uint32_t frame_h = win->client_h + IRIS_WIN_TITLEBAR_H + (2u * IRIS_WIN_BORDER_PX);

    /* Quick reject if window is completely outside screen bounds */
    if (win->x + (int32_t)frame_w <= 0 || win->x >= (int32_t)g_fb_width ||
        win->y + (int32_t)frame_h <= 0 || win->y >= (int32_t)g_fb_height) {
        return;
    }

    /* Quick reject if window does not intersect the active damage clip */
    if (g_active_clip.w > 0 && g_active_clip.h > 0) {
        if (!rects_intersect(win->x, win->y, (int32_t)frame_w, (int32_t)frame_h,
                             g_active_clip.x, g_active_clip.y,
                             (int32_t)g_active_clip.w, (int32_t)g_active_clip.h)) {
            return;
        }
    }

    int32_t client_dst_x = win->x + IRIS_WIN_BORDER_PX;
    int32_t client_dst_y = win->y + IRIS_WIN_BORDER_PX + IRIS_WIN_TITLEBAR_H;

    /* Check if damage is strictly contained inside the client content area */
    bool client_only = (g_active_clip.w > 0 && g_active_clip.h > 0) &&
                       rect_contains(client_dst_x, client_dst_y,
                                     (int32_t)win->client_w, (int32_t)win->client_h,
                                     g_active_clip.x, g_active_clip.y,
                                     (int32_t)g_active_clip.w, (int32_t)g_active_clip.h);

    if (!client_only) {
        uint32_t border_color   = is_focused ? 0xFFD0D5DDu : 0xFF9CA3AFu;
        uint32_t tb_top_color   = is_focused ? 0xFFFFFFFFu : 0xF2F4F5F7u;
        uint32_t tb_bot_color   = is_focused ? 0xBFFFFFFFu : 0xB3E5E7EBu;
        uint32_t title_fg_color = is_focused ? 0xFF141418u : 0xFF6B7280u;

        /* 1. Outer 1px border around entire window frame */
        fill_rect_pixman(g_backbuf_surface, win->x, win->y, frame_w, IRIS_WIN_BORDER_PX, border_color);
        fill_rect_pixman(g_backbuf_surface, win->x, win->y + (int32_t)frame_h - IRIS_WIN_BORDER_PX,
                         frame_w, IRIS_WIN_BORDER_PX, border_color);
        fill_rect_pixman(g_backbuf_surface, win->x, win->y, IRIS_WIN_BORDER_PX, frame_h, border_color);
        fill_rect_pixman(g_backbuf_surface, win->x + (int32_t)frame_w - IRIS_WIN_BORDER_PX, win->y,
                         IRIS_WIN_BORDER_PX, frame_h, border_color);

        /* 2. 30px Gradient Light Title Bar (Figma topbarlightbg: #FFFFFF 100% -> 75%) */
        int32_t tb_x = win->x + IRIS_WIN_BORDER_PX;
        int32_t tb_y = win->y + IRIS_WIN_BORDER_PX;
        bool tb_intersects = (g_active_clip.w == 0 || g_active_clip.h == 0) ||
                             rects_intersect(tb_x, tb_y, (int32_t)win->client_w, IRIS_WIN_TITLEBAR_H,
                                             g_active_clip.x, g_active_clip.y,
                                             (int32_t)g_active_clip.w, (int32_t)g_active_clip.h);
        if (tb_intersects) {
            fill_rect_vgradient_over(g_backbuf_pixels, g_fb_width, g_fb_height,
                                     tb_x, tb_y, win->client_w, IRIS_WIN_TITLEBAR_H,
                                     tb_top_color, tb_bot_color);
            fill_rect_vgradient_over(g_backbuf_pixels, g_fb_width, g_fb_height,
                                     tb_x, tb_y + IRIS_WIN_TITLEBAR_H - 1, win->client_w, 1u,
                                     0x22141418u, 0x22141418u);

            /* Left-aligned window title string in Inter Display */
            draw_text_ft_ex(g_backbuf_pixels, g_fb_width, g_fb_height,
                            tb_x + 12, tb_y + 8, 13,
                            FONT_FAMILY_INTER_DISPLAY,
                            is_focused ? FONT_WEIGHT_MEDIUM : FONT_WEIGHT_REGULAR,
                            false, win->title, title_fg_color);

            /* Right-aligned modern Material caption buttons (26x22 hit targets) */
            if (win->client_w >= 110u) {
                int32_t btn_y     = tb_y + 4;
                int32_t btn_min_x = tb_x + (int32_t)win->client_w - 88;
                int32_t btn_max_x = tb_x + (int32_t)win->client_w - 58;
                int32_t btn_cls_x = tb_x + (int32_t)win->client_w - 28;

                bool can_hover = is_focused && !taskbar_has_active_flyout() &&
                                 (g_cursor_y >= tb_y && g_cursor_y < tb_y + IRIS_WIN_TITLEBAR_H);
                bool hover_min = can_hover && (g_cursor_x >= btn_min_x - 2 && g_cursor_x < btn_min_x + 28);
                bool hover_max = can_hover && (g_cursor_x >= btn_max_x - 2 && g_cursor_x < btn_max_x + 28);
                bool hover_cls = can_hover && (g_cursor_x >= btn_cls_x - 2 && g_cursor_x < btn_cls_x + 28);

                uint32_t glyph_fg = is_focused ? 0xFF374151u : 0xFF6B7280u;

                /* Minimize button */
                fill_rounded_rect_over(g_backbuf_pixels, g_fb_width, g_fb_height,
                                       btn_min_x, btn_y, 26, 22, 6,
                                       hover_min ? 0x22141418u : 0x0A141418u);
                if (!draw_material_icon(g_backbuf_pixels, g_fb_width, g_fb_height,
                                        btn_min_x + 5, btn_y + 3, 15, MAT_ICON_REMOVE, glyph_fg)) {
                    fill_rect_pixman(g_backbuf_surface, btn_min_x + 7, btn_y + 13, 12, 2, glyph_fg);
                }

                /* Maximize / Restore button */
                fill_rounded_rect_over(g_backbuf_pixels, g_fb_width, g_fb_height,
                                       btn_max_x, btn_y, 26, 22, 6,
                                       hover_max ? 0x22141418u : 0x0A141418u);
                uint32_t max_icon = win->is_maximized ? MAT_ICON_FILTER_NONE : MAT_ICON_CROP_SQUARE;
                if (!draw_material_icon(g_backbuf_pixels, g_fb_width, g_fb_height,
                                        btn_max_x + 6, btn_y + 4, 14, max_icon, glyph_fg)) {
                    fill_rect_pixman(g_backbuf_surface, btn_max_x + 8, btn_y + 5, 10, 2, glyph_fg);
                    fill_rect_pixman(g_backbuf_surface, btn_max_x + 8, btn_y + 15, 10, 2, glyph_fg);
                    fill_rect_pixman(g_backbuf_surface, btn_max_x + 8, btn_y + 5, 2, 12, glyph_fg);
                    fill_rect_pixman(g_backbuf_surface, btn_max_x + 16, btn_y + 5, 2, 12, glyph_fg);
                }

                /* Close button */
                fill_rounded_rect_over(g_backbuf_pixels, g_fb_width, g_fb_height,
                                       btn_cls_x, btn_y, 26, 22, 6,
                                       hover_cls ? 0xFFEF4444u : 0x0A141418u);
                uint32_t cls_fg = hover_cls ? 0xFFFFFFFFu : glyph_fg;
                if (!draw_material_icon(g_backbuf_pixels, g_fb_width, g_fb_height,
                                        btn_cls_x + 5, btn_y + 3, 15, MAT_ICON_CLOSE, cls_fg)) {
                    draw_line_thick(g_backbuf_surface, btn_cls_x + 8, btn_y + 6,
                                    btn_cls_x + 17, btn_y + 15, cls_fg);
                    draw_line_thick(g_backbuf_surface, btn_cls_x + 17, btn_y + 6,
                                    btn_cls_x + 8, btn_y + 15, cls_fg);
                }
            }
        }
    }

    /* 3. Blit client VMO surface onto backbuffer (only if damage intersects client area) */
    bool client_intersects = (g_active_clip.w == 0 || g_active_clip.h == 0) ||
                             rects_intersect(client_dst_x, client_dst_y,
                                             (int32_t)win->client_w, (int32_t)win->client_h,
                                             g_active_clip.x, g_active_clip.y,
                                             (int32_t)g_active_clip.w, (int32_t)g_active_clip.h);
    if (client_intersects) {
        pixman_op_t client_op = (win->flags & IRIS_WIN_FLAG_TRANSLUCENT) ? PIXMAN_OP_OVER : PIXMAN_OP_SRC;
        blit_surface_clamped(win->client_surface, (int32_t)win->client_w, (int32_t)win->client_h,
                             g_backbuf_surface, (int32_t)g_fb_width, (int32_t)g_fb_height,
                             client_dst_x, client_dst_y, client_op);
    }
}

/* ==============================================================================
 * Presentation & Dirty Screen Update (Double Buffering + Cursor Save-Under)
 * ============================================================================== */

static inline bool clamp_rect_to_screen(int32_t* in_out_x, int32_t* in_out_y,
                                        int32_t* in_out_w, int32_t* in_out_h,
                                        int32_t screen_w, int32_t screen_h) {
    int32_t x = *in_out_x;
    int32_t y = *in_out_y;
    int32_t w = *in_out_w;
    int32_t h = *in_out_h;

    if (w <= 0 || h <= 0) return false;
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x >= screen_w || y >= screen_h || w <= 0 || h <= 0) {
        return false;
    }
    if (x + w > screen_w) {
        w = screen_w - x;
    }
    if (y + h > screen_h) {
        h = screen_h - y;
    }
    if (w <= 0 || h <= 0) return false;

    *in_out_x = x;
    *in_out_y = y;
    *in_out_w = w;
    *in_out_h = h;
    return true;
}

static inline void expand_flush_bounds(int32_t rx, int32_t ry, int32_t rw, int32_t rh,
                                       int32_t* min_x, int32_t* min_y,
                                       int32_t* max_x, int32_t* max_y,
                                       bool* has_flush) {
    if (!(*has_flush)) {
        *min_x = rx;
        *min_y = ry;
        *max_x = rx + rw;
        *max_y = ry + rh;
        *has_flush = true;
    } else {
        if (rx < *min_x) *min_x = rx;
        if (ry < *min_y) *min_y = ry;
        if (rx + rw > *max_x) *max_x = rx + rw;
        if (ry + rh > *max_y) *max_y = ry + rh;
    }
}

void update_screen(int32_t dmg_x, int32_t dmg_y, uint32_t dmg_w, uint32_t dmg_h) {
    if (!g_backbuf_surface || !g_scanout_surface || g_suppress_screen_flush) {
        return;
    }

    /* Fast path: VirtIO-GPU hardware cursor plane (zero CPU scanout copies on pointer motion) */
    if (!g_boot_splash_active && g_cursor_pixels != NULL) {
        if (!g_hw_cursor_uploaded) {
            g_hw_cursor_uploaded = true;
            if (upload_hw_cursor() == ZX_OK) {
                g_hw_cursor_active = true;
                g_cursor_visible   = true;
                g_last_cursor_x    = g_cursor_x;
                g_last_cursor_y    = g_cursor_y;
                log_status(STATUS_OKAY, "displayd", "Hardware cursor plane active (cursorq).");
            }
        }
        if (g_hw_cursor_active) {
            if (g_cursor_x != g_last_cursor_x || g_cursor_y != g_last_cursor_y || !g_cursor_visible) {
                if (move_hw_cursor(g_cursor_x, g_cursor_y) == ZX_OK) {
                    g_last_cursor_x  = g_cursor_x;
                    g_last_cursor_y  = g_cursor_y;
                    g_cursor_visible = true;
                }
            }
            if (dmg_w == 0 || dmg_h == 0) {
                return;
            }
            int32_t dx = dmg_x;
            int32_t dy = dmg_y;
            int32_t dw = (int32_t)dmg_w;
            int32_t dh = (int32_t)dmg_h;
            if (clamp_rect_to_screen(&dx, &dy, &dw, &dh, (int32_t)g_fb_width, (int32_t)g_fb_height)) {
                pixman_image_composite32(PIXMAN_OP_SRC,
                                         g_backbuf_surface,
                                         NULL,
                                         g_scanout_surface,
                                         dx, dy,
                                         0, 0,
                                         dx, dy,
                                         dw, dh);
                flush_gpu_scanout((uint32_t)dx, (uint32_t)dy, (uint32_t)dw, (uint32_t)dh);
            }
            return;
        }
    }

    int32_t flush_min_x = 0;
    int32_t flush_min_y = 0;
    int32_t flush_max_x = 0;
    int32_t flush_max_y = 0;
    bool has_flush = false;

    int32_t sw = (int32_t)g_fb_width;
    int32_t sh = (int32_t)g_fb_height;

    int32_t ox = g_last_cursor_x - CURSOR_HOTSPOT_X;
    int32_t oy = g_last_cursor_y - CURSOR_HOTSPOT_Y;
    int32_t ow = CURSOR_SPRITE_W;
    int32_t oh = CURSOR_SPRITE_H;
    bool has_old_cursor = false;

    /* 1. Copy old_cursor_rect from g_backbuf_surface to g_scanout_surface (PIXMAN_OP_SRC) */
    if (g_cursor_visible) {
        if (clamp_rect_to_screen(&ox, &oy, &ow, &oh, sw, sh)) {
            pixman_image_composite32(PIXMAN_OP_SRC,
                                     g_backbuf_surface,
                                     NULL,
                                     g_scanout_surface,
                                     ox, oy,
                                     0, 0,
                                     ox, oy,
                                     ow, oh);
            has_old_cursor = true;
            if (dmg_w > 0 && dmg_h > 0) {
                expand_flush_bounds(ox, oy, ow, oh, &flush_min_x, &flush_min_y, &flush_max_x, &flush_max_y, &has_flush);
            }
        }
    }

    /* 2. Copy any dmg_rect from g_backbuf_surface to g_scanout_surface (PIXMAN_OP_SRC) */
    if (dmg_w > 0 && dmg_h > 0) {
        int32_t dx = dmg_x;
        int32_t dy = dmg_y;
        int32_t dw = (int32_t)dmg_w;
        int32_t dh = (int32_t)dmg_h;
        if (clamp_rect_to_screen(&dx, &dy, &dw, &dh, sw, sh)) {
            pixman_image_composite32(PIXMAN_OP_SRC,
                                     g_backbuf_surface,
                                     NULL,
                                     g_scanout_surface,
                                     dx, dy,
                                     0, 0,
                                     dx, dy,
                                     dw, dh);
            expand_flush_bounds(dx, dy, dw, dh, &flush_min_x, &flush_min_y, &flush_max_x, &flush_max_y, &has_flush);
        }
    }

    /* 3. Copy new_cursor_rect from g_backbuf_surface to g_scanout_surface (PIXMAN_OP_SRC),
     *    and then composite g_cursor_surface onto g_scanout_surface using PIXMAN_OP_OVER */
    int32_t nx = g_cursor_x - CURSOR_HOTSPOT_X;
    int32_t ny = g_cursor_y - CURSOR_HOTSPOT_Y;
    int32_t nw = CURSOR_SPRITE_W;
    int32_t nh = CURSOR_SPRITE_H;
    bool has_new_cursor = false;

    if (g_cursor_surface != NULL && !g_boot_splash_active) {
        if (clamp_rect_to_screen(&nx, &ny, &nw, &nh, sw, sh)) {
            pixman_image_composite32(PIXMAN_OP_SRC,
                                     g_backbuf_surface,
                                     NULL,
                                     g_scanout_surface,
                                     nx, ny,
                                     0, 0,
                                     nx, ny,
                                     nw, nh);
            has_new_cursor = true;
            if (dmg_w > 0 && dmg_h > 0) {
                expand_flush_bounds(nx, ny, nw, nh, &flush_min_x, &flush_min_y, &flush_max_x, &flush_max_y, &has_flush);
            }
        }

        blit_surface_clamped(g_cursor_surface, CURSOR_SPRITE_W, CURSOR_SPRITE_H,
                             g_scanout_surface, sw, sh,
                             g_cursor_x - CURSOR_HOTSPOT_X,
                             g_cursor_y - CURSOR_HOTSPOT_Y,
                             PIXMAN_OP_OVER);

        g_cursor_visible = true;
        g_last_cursor_x  = g_cursor_x;
        g_last_cursor_y  = g_cursor_y;
    }

    /* 4. Flush dirty region(s) to VirtIO GPU scanout */
    if (dmg_w == 0 && dmg_h == 0) {
        if (has_old_cursor && has_new_cursor &&
            !rects_intersect(ox, oy, ow, oh, nx, ny, nw, nh)) {
            flush_gpu_scanout((uint32_t)ox, (uint32_t)oy, (uint32_t)ow, (uint32_t)oh);
            flush_gpu_scanout((uint32_t)nx, (uint32_t)ny, (uint32_t)nw, (uint32_t)nh);
            return;
        }
        if (has_old_cursor) {
            expand_flush_bounds(ox, oy, ow, oh, &flush_min_x, &flush_min_y, &flush_max_x, &flush_max_y, &has_flush);
        }
        if (has_new_cursor) {
            expand_flush_bounds(nx, ny, nw, nh, &flush_min_x, &flush_min_y, &flush_max_x, &flush_max_y, &has_flush);
        }
    }

    if (has_flush && flush_max_x > flush_min_x && flush_max_y > flush_min_y) {
        flush_gpu_scanout((uint32_t)flush_min_x, (uint32_t)flush_min_y,
                          (uint32_t)(flush_max_x - flush_min_x),
                          (uint32_t)(flush_max_y - flush_min_y));
    }
}

void composite_and_flush(int32_t dmg_x, int32_t dmg_y, uint32_t dmg_w, uint32_t dmg_h) {
    if (!g_backbuf_surface || !g_scanout_surface || !g_wallpaper_surface) {
        return;
    }

    if (dmg_x < 0) {
        if ((int32_t)dmg_w + dmg_x <= 0) return;
        dmg_w = (uint32_t)((int32_t)dmg_w + dmg_x);
        dmg_x = 0;
    }
    if (dmg_y < 0) {
        if ((int32_t)dmg_h + dmg_y <= 0) return;
        dmg_h = (uint32_t)((int32_t)dmg_h + dmg_y);
        dmg_y = 0;
    }
    if ((uint32_t)dmg_x >= g_fb_width || (uint32_t)dmg_y >= g_fb_height) {
        return;
    }
    if (dmg_w == 0 || (uint32_t)dmg_x + dmg_w > g_fb_width) {
        dmg_w = g_fb_width - (uint32_t)dmg_x;
    }
    if (dmg_h == 0 || (uint32_t)dmg_y + dmg_h > g_fb_height) {
        dmg_h = g_fb_height - (uint32_t)dmg_y;
    }

    /* Apply pixman_region32_t clip to g_backbuf_surface so off-damage pixels are skipped */
    pixman_region32_t clip;
    pixman_region32_init_rect(&clip, dmg_x, dmg_y, dmg_w, dmg_h);
    pixman_image_set_clip_region32(g_backbuf_surface, &clip);

    g_active_clip.x = dmg_x;
    g_active_clip.y = dmg_y;
    g_active_clip.w = dmg_w;
    g_active_clip.h = dmg_h;

    /* Front-to-back occlusion check: find highest Z-order OPAQUE window that completely covers dmg_rect */
    size_t start_win_idx = 0;
    bool   skip_wallpaper = false;

    if (g_num_windows > 0) {
        for (size_t i = g_num_windows; i > 0; --i) {
            const comp_window_t* w = &g_windows[i - 1];
            if (w->is_minimized || (w->flags & IRIS_WIN_FLAG_TRANSLUCENT)) {
                continue;
            }
            if (rect_contains(w->x + IRIS_WIN_BORDER_PX,
                              w->y + IRIS_WIN_BORDER_PX + IRIS_WIN_TITLEBAR_H,
                              (int32_t)w->client_w, (int32_t)w->client_h,
                              dmg_x, dmg_y, (int32_t)dmg_w, (int32_t)dmg_h)) {
                start_win_idx  = i - 1;
                skip_wallpaper = true;
                break;
            }
        }
    }

    /* 1. Blit desktop wallpaper for the damaged region into backbuffer (unless occluded) */
    if (g_boot_splash_active) {
        render_boot_splash(g_boot_stage);
        g_active_clip.w = 0;
        g_active_clip.h = 0;
        pixman_image_set_clip_region32(g_backbuf_surface, NULL);
        pixman_region32_fini(&clip);
        return;
    }

    /* Fast-path 60 FPS full-screen dissolve (boot -> login, login -> desktop, logout -> login) */
    if (g_boot_login_fade_active && g_wallpaper_prev_pixels && g_boot_login_target_pixels) {
        if (g_num_windows != g_boot_login_cached_wins) {
            g_boot_login_fade_active = false;
            g_suppress_screen_flush  = true;
            composite_and_flush(0, 0, g_fb_width, g_fb_height);
            g_suppress_screen_flush  = false;
            memcpy(g_boot_login_target_pixels, g_backbuf_pixels, (size_t)g_fb_width * g_fb_height * 4u);
            g_boot_login_cached_wins = g_num_windows;
            g_boot_login_fade_active = true;
        }
        uint64_t elapsed = zx_clock_get_monotonic() - g_boot_login_fade_start;
        if (elapsed < BOOT_LOGIN_FADE_NS) {
            float t = (float)elapsed / (float)BOOT_LOGIN_FADE_NS;
            float s = t * t * (3.0f - 2.0f * t);
            uint32_t alpha = (uint32_t)(s * 256.0f + 0.5f);
            blend_crossfade_rect(g_wallpaper_prev_pixels, g_boot_login_target_pixels, g_backbuf_pixels,
                                 0, 0, g_fb_width, g_fb_height, alpha);
            g_active_clip.w = 0;
            g_active_clip.h = 0;
            pixman_image_set_clip_region32(g_backbuf_surface, NULL);
            pixman_region32_fini(&clip);
            update_screen(0, 0, g_fb_width, g_fb_height);
            return;
        }
        g_boot_login_fade_active = false;
        free(g_boot_login_target_pixels);
        g_boot_login_target_pixels = NULL;
    }

    if (!skip_wallpaper) {
        if (g_wallpaper_fade_active && g_wallpaper_prev_pixels) {
            uint64_t elapsed = zx_clock_get_monotonic() - g_wallpaper_fade_start;
            uint32_t alpha = (elapsed >= WALLPAPER_FADE_NS)
                                 ? 256u
                                 : (uint32_t)((elapsed * 256ULL) / WALLPAPER_FADE_NS);
            uint32_t* new_px = (uint32_t*)pixman_image_get_data(g_wallpaper_surface);
            blend_crossfade_rect(g_wallpaper_prev_pixels, new_px, g_backbuf_pixels,
                                 dmg_x, dmg_y, dmg_w, dmg_h, alpha);
            if (alpha >= 256u) {
                g_wallpaper_fade_active = false;
            }
        } else {
            pixman_image_composite32(PIXMAN_OP_SRC,
                                     g_wallpaper_surface,
                                     NULL,
                                     g_backbuf_surface,
                                     dmg_x, dmg_y,
                                     0, 0,
                                     dmg_x, dmg_y,
                                     (int)dmg_w, (int)dmg_h);
        }
    }

    if (login_is_active()) {
        /* 25% black dim scrim via SIMD-accelerated Pixman solid fill (PIXMAN_OP_OVER) */
        fill_rect_pixman_over(g_backbuf_surface, dmg_x, dmg_y, dmg_w, dmg_h, 0x40000000u);
        login_render(g_backbuf_pixels, g_backbuf_surface, g_fb_width, g_fb_height);
        if (taskbar_has_active_overlay()) {
            taskbar_render_flyout(g_backbuf_pixels, g_backbuf_surface);
        }
    } else {
        /* 2. Composite visible windows in Z-order starting from first non-occluded layer */
        for (size_t i = start_win_idx; i < g_num_windows; ++i) {
            bool is_top = (i + 1 == g_num_windows) && !g_crash_dialog_active;
            composite_window(&g_windows[i], is_top);
        }

        /* 2b. Render standalone Wayland shell layers (zwlr_layer_shell_v1) if connected,
         * otherwise fall back to built-in taskbar until /System/Bin/shell connects. */
        if (g_num_wl_layers > 0) {
            for (size_t li = 0; li < g_num_wl_layers; ++li) {
                if (g_wl_layers[li].surface != NULL) {
                    blit_surface_clamped(g_wl_layers[li].surface,
                                         (int32_t)g_wl_layers[li].w, (int32_t)g_wl_layers[li].h,
                                         g_backbuf_surface, (int32_t)g_fb_width, (int32_t)g_fb_height,
                                         g_wl_layers[li].x, g_wl_layers[li].y, PIXMAN_OP_OVER);
                }
            }
        } else {
            int32_t tb_top = (int32_t)(g_fb_height - IRIS_TASKBAR_H);
            if (dmg_y + (int32_t)dmg_h > tb_top) {
                taskbar_render(g_backbuf_pixels, g_backbuf_surface);
            }
            if (taskbar_has_active_overlay()) {
                taskbar_render_flyout(g_backbuf_pixels, g_backbuf_surface);
            }
        }
    }

    /* 3. Composite modal crash dialog on top if active */
    if (g_crash_dialog_active && g_crash_surface != NULL) {
        composite_window(&g_crash_win, true);
    }

    g_active_clip.w = 0;
    g_active_clip.h = 0;

    /* Clear clip region on backbuffer */
    pixman_image_set_clip_region32(g_backbuf_surface, NULL);
    pixman_region32_fini(&clip);

    /* 4. Present damaged region with software cursor overlay and flush dirty rect */
    update_screen(dmg_x, dmg_y, dmg_w, dmg_h);
}
