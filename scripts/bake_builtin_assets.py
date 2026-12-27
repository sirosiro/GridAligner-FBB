#!/usr/bin/env python3
"""Bake pre-distorted built-in camera assets for GridAligner-FBB.

This is an offline asset-authoring tool (standard library only).
It produces:
  - scenario/01_lens_mesh_rectify/assets/builtin_checker.bmp  (256x256 24-bit BMP)
  - scenario/01_lens_mesh_rectify/assets/builtin_drive.rle    (64-frame RLE RGB24 clip:
      frames 0..15  = calibration checkerboard with barrel distortion,
      frames 16..63 = car-nav drive sequence with identical barrel distortion)

Runtime firmware (main.c) performs NO distortion generation; it loads these
pre-distorted camera assets directly into src_mem.
"""

from pathlib import Path
import math
import struct

IMG_W = 256
IMG_H = 256
IMG_PIXELS = IMG_W * IMG_H
CAM_BARREL_K1 = -0.12

CHECKER_FRAMES = 16
DRIVE_FRAMES = 48
TOTAL_FRAMES = CHECKER_FRAMES + DRIVE_FRAMES

REPO_ROOT = Path(__file__).resolve().parent.parent
OUT_DIR = REPO_ROOT / "scenario" / "01_lens_mesh_rectify" / "assets"
STILL_PATH = OUT_DIR / "builtin_checker.bmp"
VIDEO_PATH = OUT_DIR / "builtin_drive.rle"


def barrel_unmap_norm(sx: float, sy: float, k1: float):
    r2_s = sx * sx + sy * sy
    if r2_s < 1e-12 or k1 == 0.0:
        return sx, sy
    r_s = math.sqrt(r2_s)
    hi = math.sqrt(-1.0 / (3.0 * k1)) if k1 < 0.0 else (r_s + 0.5)
    lo = 0.0
    if k1 < 0.0 and r_s >= hi * (1.0 + k1 * hi * hi):
        r = hi
    else:
        for _ in range(24):
            mid = 0.5 * (lo + hi)
            if mid * (1.0 + k1 * mid * mid) < r_s:
                lo = mid
            else:
                hi = mid
        r = 0.5 * (lo + hi)
    scale = r / r_s
    return sx * scale, sy * scale


def sample_checker_ideal(ix: int, iy: int):
    checker = (((ix >> 5) + (iy >> 5)) & 1) != 0
    r = 205 if checker else 38
    g = 215 if checker else 52
    b = 225 if checker else 72
    if 24 <= ix <= 231 and 24 <= iy <= 231:
        if ix < 29 or ix > 226 or iy < 29 or iy > 226:
            r, g, b = 35, 175, 235
    dx = ix - 128
    dy = iy - 128
    d2 = dx * dx + dy * dy
    if 1800 <= d2 <= 2600:
        r, g, b = 240, 140, 50
    return r, g, b


def sample_drive_ideal(x: int, y: int, tick: int):
    horizon = 112
    phase = tick % 64
    tri = (phase - 16) if phase < 32 else (48 - phase)
    curve_h = tri * 2

    cloud_x = (tick * 4) % 320 - 32
    car_y = horizon + 40 + (phase if phase < 32 else (64 - phase))
    car_t = ((car_y - horizon) * 100) // (IMG_H - 1 - horizon)
    car_cx = 128 + (curve_h * (100 - car_t) * (100 - car_t)) // 10000 - 12

    if y < horizon:
        yc = max(0, y)
        r = min(255, 18 + yc // 2)
        g = min(255, 38 + yc)
        b = min(255, 85 + (yc * 5) // 4)
        if 32 <= yc <= 48 and cloud_x <= x <= cloud_x + 44:
            r, g, b = 185, 210, 235
        mx = (x + tick) % 256
        ridge = horizon - 16 - (mx // 6 if mx < 128 else (256 - mx) // 6)
        if yc >= ridge:
            r, g, b = 32, 58, 84
        return r, g, b

    depth = min(IMG_H - 1 - horizon, y - horizon)
    t = (depth * 100) // (IMG_H - 1 - horizon)
    inv_t = 100 - t
    road_cx = 128 + (curve_h * inv_t * inv_t) // 10000
    half_w = 16 + (depth * 108) // 143
    road_l = road_cx - half_w
    road_r = road_cx + half_w

    persp_z = (6400 // (depth + 16)) + tick * 16
    dash_on = ((persp_z >> 5) & 1) == 0
    bollard_on = ((persp_z >> 6) & 1) == 0
    grass_stripe = ((persp_z >> 5) & 1) == 0

    if road_l <= x <= road_r:
        shade = 42 + depth // 8
        r, g, b = shade, shade + 4, shade + 10
        if x <= road_l + 5 or x >= road_r - 5:
            r, g, b = 210, 235, 245
        elif dash_on and road_cx - 2 <= x <= road_cx + 2:
            r, g, b = 245, 205, 45
    else:
        if grass_stripe:
            r, g, b = 24, 92, 62
        else:
            r, g, b = 18, 74, 50
        if bollard_on and depth > 8 and (
            road_l - 12 <= x <= road_l - 9 or road_r + 9 <= x <= road_r + 12
        ):
            r, g, b = 235, 245, 255

    if car_y - 16 <= y <= car_y and car_cx - 16 <= x <= car_cx + 16:
        if y <= car_y - 9:
            r, g, b = 70, 140, 210
        else:
            r, g, b = 170, 185, 205
        if car_y - 6 <= y <= car_y - 2 and (
            car_cx - 14 <= x <= car_cx - 9 or car_cx + 9 <= x <= car_cx + 14
        ):
            r, g, b = 255, 45, 40

    return r, g, b


def render_distorted_frame(sample_fn, unmap_lut):
    """Return list of packed 0x00RRGGBB pixels with camera barrel distortion baked in."""
    pixels = [0] * IMG_PIXELS
    for i, (ix, iy) in enumerate(unmap_lut):
        r, g, b = sample_fn(ix, iy)
        pixels[i] = (r << 16) | (g << 8) | b
    return pixels


def build_unmap_lut():
    lut = []
    for y in range(IMG_H):
        sy = (y - 128) / 128.0
        for x in range(IMG_W):
            sx = (x - 128) / 128.0
            ox, oy = barrel_unmap_norm(sx, sy, CAM_BARREL_K1)
            ix = int(ox * 128.0 + 128.5)
            iy = int(oy * 128.0 + 128.5)
            lut.append((ix, iy))
    return lut


def write_bmp24(path: Path, pixels):
    row_bytes = IMG_W * 3
    pix_bytes = row_bytes * IMG_H
    hdr = bytearray(54)
    hdr[0:2] = b"BM"
    struct.pack_into("<I", hdr, 2, 54 + pix_bytes)
    struct.pack_into("<I", hdr, 10, 54)
    struct.pack_into("<I", hdr, 14, 40)
    struct.pack_into("<i", hdr, 18, IMG_W)
    struct.pack_into("<i", hdr, 22, IMG_H)
    struct.pack_into("<H", hdr, 26, 1)
    struct.pack_into("<H", hdr, 28, 24)
    struct.pack_into("<I", hdr, 34, pix_bytes)

    rows = bytearray()
    for y in range(IMG_H - 1, -1, -1):
        base = y * IMG_W
        for x in range(IMG_W):
            px = pixels[base + x]
            rows.append(px & 0xFF)          # B
            rows.append((px >> 8) & 0xFF)   # G
            rows.append((px >> 16) & 0xFF)  # R

    path.write_bytes(hdr + rows)


def rle_encode_frame(pixels) -> bytes:
    """Lossless PackBits-style RGB24 RLE.
    Token byte t:
      - 0x00..0x7F: run of (t + 1) identical pixels [B, G, R]
      - 0x80..0xFF: literal sequence of (t - 0x7F) pixels [B, G, R]...
    """
    out = bytearray()
    n = len(pixels)
    i = 0
    while i < n:
        # Check run length
        px = pixels[i]
        run = 1
        while i + run < n and run < 128 and pixels[i + run] == px:
            run += 1
        if run >= 2:
            out.append(run - 1)
            out.append(px & 0xFF)
            out.append((px >> 8) & 0xFF)
            out.append((px >> 16) & 0xFF)
            i += run
        else:
            lit_start = i
            lit_len = 0
            while i < n and lit_len < 128:
                if i + 1 < n and pixels[i + 1] == pixels[i]:
                    break
                i += 1
                lit_len += 1
            out.append(0x80 + (lit_len - 1))
            for k in range(lit_start, lit_start + lit_len):
                p = pixels[k]
                out.append(p & 0xFF)
                out.append((p >> 8) & 0xFF)
                out.append((p >> 16) & 0xFF)
    return bytes(out)


def write_rle_clip(path: Path, encoded_frames):
    """GAR1 container:
      magic[4] = b'GAR1'
      width(u16), height(u16), frame_count(u32), reserved(u32)
      index table: frame_count * (offset(u32), length(u32))
      concatenated RLE payloads
    """
    header_size = 16
    index_size = len(encoded_frames) * 8
    cur_off = header_size + index_size
    header = struct.pack("<4sHHII", b"GAR1", IMG_W, IMG_H, len(encoded_frames), 0)
    index = bytearray()
    payload = bytearray()
    seen = {}
    for blob in encoded_frames:
        if blob in seen:
            off, length = seen[blob]
        else:
            off, length = cur_off, len(blob)
            seen[blob] = (off, length)
            payload.extend(blob)
            cur_off += length
        index.extend(struct.pack("<II", off, length))
    path.write_bytes(header + index + payload)


def main():
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    unmap_lut = build_unmap_lut()

    checker_px = render_distorted_frame(sample_checker_ideal, unmap_lut)
    write_bmp24(STILL_PATH, checker_px)
    print(f"Wrote {STILL_PATH} ({STILL_PATH.stat().st_size:,} bytes)")

    encoded_frames = []
    checker_rle = rle_encode_frame(checker_px)
    for _ in range(CHECKER_FRAMES):
        encoded_frames.append(checker_rle)

    for i in range(DRIVE_FRAMES):
        drive_px = render_distorted_frame(
            lambda ix, iy, t=i: sample_drive_ideal(ix, iy, t),
            unmap_lut,
        )
        encoded_frames.append(rle_encode_frame(drive_px))

    write_rle_clip(VIDEO_PATH, encoded_frames)
    print(
        f"Wrote {VIDEO_PATH} ({VIDEO_PATH.stat().st_size:,} bytes, "
        f"{len(encoded_frames)} frames: 0..{CHECKER_FRAMES - 1} checker, "
        f"{CHECKER_FRAMES}..{TOTAL_FRAMES - 1} drive)"
    )


if __name__ == "__main__":
    main()
