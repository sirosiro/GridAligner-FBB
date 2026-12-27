#!/usr/bin/env python3
"""
PS-side checkerboard detector and 9x9 Q1.10 mesh generator for GridAligner-FBB.
Zero external dependencies (Python 3 stdlib only). Reads uncompressed 24-bit BMP images.
"""
import argparse
import json
import mmap
import os
import struct
import sys

IMG_W = 256
IMG_H = 256
MESH_N = 9
CELL_PX = 32
NORM_PER_PX = 8
MAX_DISP_Q10 = 1024
CTRL_MESH_OFF_FROM_SHM = 0x40007100 - 0x40004000  # align_ctrl0 @ 0x40007000, mesh @ +0x100


def read_bmp_gray(path: str) -> tuple[int, int, list[float]]:
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 54 or data[:2] != b"BM":
        raise ValueError(f"Unsupported BMP file: {path}")
    pix_off = struct.unpack_from("<I", data, 10)[0]
    w, h = struct.unpack_from("<ii", data, 18)
    bpp = struct.unpack_from("<H", data, 28)[0]
    if bpp != 24 or w <= 0 or h == 0:
        raise ValueError(f"Expected 24-bit uncompressed BMP, got w={w}, h={h}, bpp={bpp}")
    abs_h = abs(h)
    top_down = h < 0
    row_stride = (w * 3 + 3) & ~3
    gray = [0.0] * (w * abs_h)
    for y in range(abs_h):
        src_y = y if top_down else (abs_h - 1 - y)
        base = pix_off + src_y * row_stride
        out_base = y * w
        for x in range(w):
            b = data[base + x * 3 + 0]
            g = data[base + x * 3 + 1]
            r = data[base + x * 3 + 2]
            gray[out_base + x] = 0.299 * r + 0.587 * g + 0.114 * b
    return w, abs_h, gray


def make_synthetic_checker(w: int = IMG_W, h: int = IMG_H, shift_x: int = 0, shift_y: int = 0) -> list[float]:
    gray = [0.0] * (w * h)
    for y in range(h):
        sy = y - shift_y
        for x in range(w):
            sx = x - shift_x
            checker = (((sx // CELL_PX) + (sy // CELL_PX)) & 1) != 0
            gray[y * w + x] = 215.0 if checker else 45.0
    return gray


def detect_mesh_9x9(w: int, h: int, gray: list[float], win: int = 10, r: int = 4, thresh: float = 120.0):
    mesh = [{"gx": gx, "gy": gy, "dx_q10": 0, "dy_q10": 0, "packed": 0}
            for gy in range(MESH_N) for gx in range(MESH_N)]
    detected = 0
    cell_x = w / (MESH_N - 1)
    cell_y = h / (MESH_N - 1)

    for gy in range(1, MESH_N - 1):
        for gx in range(1, MESH_N - 1):
            ex = int(round(gx * cell_x))
            ey = int(round(gy * cell_y))
            best_score = 0.0
            cands = []
            y0 = max(r + 1, ey - win)
            y1 = min(h - r - 2, ey + win)
            x0 = max(r + 1, ex - win)
            x1 = min(w - r - 2, ex + win)
            for sy in range(y0, y1 + 1):
                up = (sy - r) * w
                dn = (sy + r) * w
                for sx in range(x0, x1 + 1):
                    score = abs((gray[up + sx - r] + gray[dn + sx + r]) -
                                (gray[up + sx + r] + gray[dn + sx - r]))
                    if score > best_score:
                        best_score = score
                    if score >= thresh:
                        cands.append((sx, sy, score))
            if best_score >= thresh and cands:
                # Centroid of peak saddle plateau for sub-pixel accuracy on sharp & soft edges
                cut = best_score * 0.9
                sum_w = 0.0
                sum_x = 0.0
                sum_y = 0.0
                for sx, sy, sc in cands:
                    if sc >= cut:
                        sum_w += sc
                        sum_x += sx * sc
                        sum_y += sy * sc
                best_x = sum_x / sum_w
                best_y = sum_y / sum_w
                # Compensate discrete pixel grid center (transition between ex-1 and ex centers at ex-0.5)
                dx_px = (best_x - (ex - 0.5)) * (IMG_W / w)
                dy_px = (best_y - (ey - 0.5)) * (IMG_H / h)
                dx_q10 = max(-MAX_DISP_Q10, min(MAX_DISP_Q10, int(round(dx_px * NORM_PER_PX))))
                dy_q10 = max(-MAX_DISP_Q10, min(MAX_DISP_Q10, int(round(dy_px * NORM_PER_PX))))
                packed = ((dy_q10 & 0xFFFF) << 16) | (dx_q10 & 0xFFFF)
                mesh[gy * MESH_N + gx] = {
                    "gx": gx, "gy": gy, "dx_q10": dx_q10, "dy_q10": dy_q10, "packed": packed
                }
                detected += 1

    # Linearly extrapolate border ring from nearest two inner neighbors
    def extrap(a: dict, b: dict, gx: int, gy: int) -> dict:
        dx_q10 = max(-MAX_DISP_Q10, min(MAX_DISP_Q10, 2 * a["dx_q10"] - b["dx_q10"]))
        dy_q10 = max(-MAX_DISP_Q10, min(MAX_DISP_Q10, 2 * a["dy_q10"] - b["dy_q10"]))
        packed = ((dy_q10 & 0xFFFF) << 16) | (dx_q10 & 0xFFFF)
        return {"gx": gx, "gy": gy, "dx_q10": dx_q10, "dy_q10": dy_q10, "packed": packed}

    for gx in range(1, MESH_N - 1):
        mesh[0 * MESH_N + gx] = extrap(mesh[1 * MESH_N + gx], mesh[2 * MESH_N + gx], gx, 0)
        mesh[(MESH_N - 1) * MESH_N + gx] = extrap(
            mesh[(MESH_N - 2) * MESH_N + gx], mesh[(MESH_N - 3) * MESH_N + gx], gx, MESH_N - 1
        )
    for gy in range(MESH_N):
        mesh[gy * MESH_N + 0] = extrap(mesh[gy * MESH_N + 1], mesh[gy * MESH_N + 2], 0, gy)
        mesh[gy * MESH_N + (MESH_N - 1)] = extrap(
            mesh[gy * MESH_N + (MESH_N - 2)], mesh[gy * MESH_N + (MESH_N - 3)], MESH_N - 1, gy
        )

    return mesh, detected


def apply_mesh_to_shm(shm_path: str, mesh: list[dict]) -> None:
    size = os.path.getsize(shm_path)
    end_off = CTRL_MESH_OFF_FROM_SHM + len(mesh) * 4
    if end_off > size:
        raise ValueError(f"SHM too small ({size} < {end_off}): {shm_path}")
    with open(shm_path, "r+b") as f:
        mm = mmap.mmap(f.fileno(), 0)
        try:
            for i, pt in enumerate(mesh):
                struct.pack_into("<I", mm, CTRL_MESH_OFF_FROM_SHM + i * 4, pt["packed"] & 0xFFFFFFFF)
            mm.flush()
        finally:
            mm.close()


def main() -> int:
    ap = argparse.ArgumentParser(description="GridAligner-FBB PS checkerboard detector & 9x9 mesh generator")
    ap.add_argument("--bmp", help="Input 24-bit uncompressed BMP image path")
    ap.add_argument("--self-test", action="store_true", help="Run synthetic shifted checkerboard self-test")
    ap.add_argument("--out", help="Output JSON file path for generated 9x9 mesh")
    ap.add_argument("--apply-shm", help="Optional F-BB SHM path (e.g. /tmp/src_mem) to write M00..M88 directly")
    args = ap.parse_args()

    if args.self_test:
        gray = make_synthetic_checker(IMG_W, IMG_H, shift_x=3, shift_y=-2)
        mesh, det = detect_mesh_9x9(IMG_W, IMG_H, gray)
        center = mesh[4 * MESH_N + 4]
        ok = (det == 49 and center["dx_q10"] == 24 and center["dy_q10"] == -16)
        print(f"[self-test] detected={det}/49 center=(dx_q10={center['dx_q10']}, dy_q10={center['dy_q10']}) -> {'PASS' if ok else 'FAIL'}")
        return 0 if ok else 1

    if not args.bmp:
        ap.error("Specify --bmp <path> or --self-test")

    w, h, gray = read_bmp_gray(args.bmp)
    mesh, det = detect_mesh_9x9(w, h, gray)
    result = {"image": args.bmp, "width": w, "height": h, "mesh_n": MESH_N, "detected_inner": det, "total_inner": 49, "mesh": mesh}
    if args.out:
        with open(args.out, "w", encoding="utf-8") as f:
            json.dump(result, f, indent=2)
        print(f"Wrote {args.out} ({det}/49 inner corners detected)")
    else:
        print(json.dumps(result, indent=2))
    if args.apply_shm:
        apply_mesh_to_shm(args.apply_shm, mesh)
        print(f"Applied 81 mesh registers to {args.apply_shm} @ +0x{CTRL_MESH_OFF_FROM_SHM:X}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
