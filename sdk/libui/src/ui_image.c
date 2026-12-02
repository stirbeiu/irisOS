/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libui/src/ui_image.c
 * Purpose: Unified PNG/JPEG/BMP/GIF/TGA/SVG decoder (stb_image + NanoSVG)
 *          producing ARGB8888 (0xAARRGGBB) buffers.
 *
 * Licensing: MIT License (with MIT/PD stb_image and zlib NanoSVG).
 */

#include <ui/image.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#pragma clang diagnostic ignored "-Wdouble-promotion"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_THREAD_LOCALS
#define STBI_NO_STDIO
#define STBI_NO_SIMD
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_PNM
#include "../third_party/stb_image.h"

#define NANOSVG_IMPLEMENTATION
#include "../third_party/nanosvg.h"
#define NANOSVGRAST_IMPLEMENTATION
#include "../third_party/nanosvgrast.h"

#pragma clang diagnostic pop

static bool looks_like_svg(const uint8_t* data, size_t len) {
    if (!data || len < 4) return false;
    size_t i = 0;
    while (i < len && (data[i] == ' ' || data[i] == '\t' || data[i] == '\r' || data[i] == '\n')) i++;
    if (i + 4 <= len && data[i] == '<') {
        if (memcmp(data + i, "<svg", 4) == 0 || memcmp(data + i, "<?xml", 5) == 0 ||
            memcmp(data + i, "<!--", 4) == 0) {
            return true;
        }
    }
    return false;
}

static void rgba_to_argb_inplace(uint8_t* rgba, uint32_t* dst, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        uint32_t r = rgba[i * 4 + 0];
        uint32_t g = rgba[i * 4 + 1];
        uint32_t b = rgba[i * 4 + 2];
        uint32_t a = rgba[i * 4 + 3];
        dst[i] = (a << 24) | (r << 16) | (g << 8) | b;
    }
}

bool ui_image_decode_svg_mem(const char* svg_text, size_t len,
                             uint32_t target_w, uint32_t target_h, ui_image_t* out) {
    if (!svg_text || len == 0 || !out) return false;
    memset(out, 0, sizeof(*out));

    char* copy = (char*)malloc(len + 1);
    if (!copy) return false;
    memcpy(copy, svg_text, len);
    copy[len] = '\0';

    NSVGimage* img = nsvgParse(copy, "px", 96.0f);
    free(copy);
    if (!img) return false;

    float iw = (img->width > 0.0f) ? img->width : 64.0f;
    float ih = (img->height > 0.0f) ? img->height : 64.0f;
    uint32_t w = (target_w > 0) ? target_w : (uint32_t)(iw + 0.5f);
    uint32_t h = (target_h > 0) ? target_h : (uint32_t)(ih + 0.5f);
    if (w == 0) w = 64u;
    if (h == 0) h = 64u;

    float sx = (float)w / iw;
    float sy = (float)h / ih;
    float scale = (sx < sy) ? sx : sy;

    uint8_t* rgba = (uint8_t*)calloc((size_t)w * h, 4u);
    if (!rgba) {
        nsvgDelete(img);
        return false;
    }

    NSVGrasterizer* rast = nsvgCreateRasterizer();
    if (!rast) {
        free(rgba);
        nsvgDelete(img);
        return false;
    }

    float tx = ((float)w - iw * scale) * 0.5f;
    float ty = ((float)h - ih * scale) * 0.5f;
    nsvgRasterize(rast, img, tx, ty, scale, rgba, (int)w, (int)h, (int)(w * 4u));
    nsvgDeleteRasterizer(rast);
    nsvgDelete(img);

    uint32_t* argb = (uint32_t*)malloc((size_t)w * h * sizeof(uint32_t));
    if (!argb) {
        free(rgba);
        return false;
    }
    rgba_to_argb_inplace(rgba, argb, (size_t)w * h);
    free(rgba);

    out->width  = w;
    out->height = h;
    out->pixels = argb;
    return true;
}

bool ui_image_decode_mem(const void* data, size_t len, ui_image_t* out) {
    if (!data || len == 0 || !out) return false;
    memset(out, 0, sizeof(*out));

    if (looks_like_svg((const uint8_t*)data, len)) {
        return ui_image_decode_svg_mem((const char*)data, len, 0, 0, out);
    }

    int w = 0, h = 0, comp = 0;
    stbi_uc* rgba = stbi_load_from_memory((const stbi_uc*)data, (int)len, &w, &h, &comp, 4);
    if (!rgba || w <= 0 || h <= 0) {
        if (rgba) stbi_image_free(rgba);
        return false;
    }

    size_t count = (size_t)w * (size_t)h;
    uint32_t* argb = (uint32_t*)malloc(count * sizeof(uint32_t));
    if (!argb) {
        stbi_image_free(rgba);
        return false;
    }
    rgba_to_argb_inplace(rgba, argb, count);
    stbi_image_free(rgba);

    out->width  = (uint32_t)w;
    out->height = (uint32_t)h;
    out->pixels = argb;
    return true;
}

static uint8_t* read_entire_file(const char* path, size_t* out_len) {
    if (!path || !out_len) return NULL;
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || sz > (32L * 1024L * 1024L)) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    uint8_t* buf = (uint8_t*)malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (n != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *out_len = n;
    return buf;
}

bool ui_image_load(const char* path, ui_image_t* out) {
    size_t len = 0;
    uint8_t* buf = read_entire_file(path, &len);
    if (!buf) return false;
    bool ok = ui_image_decode_mem(buf, len, out);
    free(buf);
    return ok;
}

bool ui_image_load_svg(const char* path, uint32_t target_w, uint32_t target_h, ui_image_t* out) {
    size_t len = 0;
    uint8_t* buf = read_entire_file(path, &len);
    if (!buf) return false;
    bool ok = ui_image_decode_svg_mem((const char*)buf, len, target_w, target_h, out);
    free(buf);
    return ok;
}

void ui_image_free(ui_image_t* img) {
    if (!img) return;
    if (img->pixels) free(img->pixels);
    img->pixels = NULL;
    img->width  = 0;
    img->height = 0;
}
