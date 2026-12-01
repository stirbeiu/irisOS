#!/usr/bin/env python3
"""
irisOS - Default Per-User Wallpaper & Avatar PNG Generator

Generates standard PNG assets for Administrator, Guest, and default desktop
under resources/wallpaper/ and resources/avatars/ (replaces legacy QOI).
"""

import math
import os
import struct
import zlib

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(SCRIPT_DIR)


def clamp_u8(v: float) -> int:
    if v <= 0.0:
        return 0
    if v >= 255.0:
        return 255
    return int(v + 0.5)


def encode_png_rgb(w: int, h: int, rgb: bytes) -> bytes:
    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    raw = bytearray()
    stride = w * 3
    for y in range(h):
        raw.append(0)  # Filter type 0 (None)
        raw.extend(rgb[y * stride : (y + 1) * stride])

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=6)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def generate_mesh_wallpaper(path: str, w: int, h: int, c0, c1, c2, glow_x: float, glow_y: float) -> None:
    buf = bytearray(w * h * 3)
    idx = 0
    for y in range(h):
        ny = y / max(1, h - 1)
        for x in range(w):
            nx = x / max(1, w - 1)
            t = 0.55 * nx + 0.45 * ny
            dx = nx - glow_x
            dy = ny - glow_y
            glow = math.exp(-(dx * dx * 3.2 + dy * dy * 4.5))
            wave = 0.03 * math.sin(nx * 5.0 + ny * 3.0)

            r = (c0[0] * (1.0 - t) + c1[0] * t) * (1.0 - 0.40 * glow) + c2[0] * (0.40 * glow) + wave * 16.0
            g = (c0[1] * (1.0 - t) + c1[1] * t) * (1.0 - 0.40 * glow) + c2[1] * (0.40 * glow) + wave * 14.0
            b = (c0[2] * (1.0 - t) + c1[2] * t) * (1.0 - 0.40 * glow) + c2[2] * (0.40 * glow) + wave * 22.0

            buf[idx] = clamp_u8(r)
            buf[idx + 1] = clamp_u8(g)
            buf[idx + 2] = clamp_u8(b)
            idx += 3

    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(encode_png_rgb(w, h, bytes(buf)))


def generate_admin_avatar(path: str, size: int = 128) -> None:
    """Clean flat Modern UI user silhouette on neutral slate square."""
    buf = bytearray(size * size * 3)
    cx = (size - 1) * 0.5
    cy = (size - 1) * 0.5
    idx = 0
    bg_r, bg_g, bg_b = 76.0, 82.0, 92.0
    for y in range(size):
        for x in range(size):
            nx = (x - cx) / (size * 0.5)
            ny = (y - cy) / (size * 0.5)

            head_d = math.hypot(nx, ny + 0.18)
            body_d = math.hypot(nx * 0.72, (ny - 0.72) * 1.15)
            alpha = 0.0
            if head_d < 0.27:
                alpha = min(1.0, (0.27 - head_d) * 32.0)
            if body_d < 0.50 and ny > 0.16:
                b_alpha = min(1.0, (0.50 - body_d) * 32.0)
                if b_alpha > alpha:
                    alpha = b_alpha

            r = bg_r * (1.0 - alpha) + 255.0 * alpha
            g = bg_g * (1.0 - alpha) + 255.0 * alpha
            b = bg_b * (1.0 - alpha) + 255.0 * alpha

            buf[idx] = clamp_u8(r)
            buf[idx + 1] = clamp_u8(g)
            buf[idx + 2] = clamp_u8(b)
            idx += 3

    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(encode_png_rgb(size, size, bytes(buf)))


def main() -> int:
    wp_dir = os.path.join(REPO_ROOT, "resources", "wallpaper")
    av_dir = os.path.join(REPO_ROOT, "resources", "avatars")

    # Clean Metro desktop wallpapers (PNG)
    generate_mesh_wallpaper(
        os.path.join(wp_dir, "wallpaper.png"),
        640, 480,
        c0=(16, 48, 86), c1=(28, 84, 138), c2=(0, 120, 215),
        glow_x=0.72, glow_y=0.30,
    )
    generate_mesh_wallpaper(
        os.path.join(wp_dir, "wallpaper_admin.png"),
        640, 480,
        c0=(18, 54, 96), c1=(34, 92, 148), c2=(0, 120, 215),
        glow_x=0.68, glow_y=0.32,
    )
    generate_mesh_wallpaper(
        os.path.join(wp_dir, "wallpaper_guest.png"),
        640, 480,
        c0=(32, 48, 62), c1=(58, 78, 94), c2=(0, 130, 114),
        glow_x=0.30, glow_y=0.38,
    )
    generate_admin_avatar(os.path.join(av_dir, "avatar_admin.png"), size=128)
    print("Generated standard PNG wallpapers and user avatar.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
