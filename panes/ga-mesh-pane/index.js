// @intent:responsibility GridAligner-FBB Mesh Editor DPPA pane (src_mem Single Source of Truth via GET /api/shm/read; built-in clip & external video/image Load Media with aspect-ratio-preserving Fit letterbox, bottom-edge full-width frame/time slider, 9x9 mesh drag, auto-detect, non-destructive Bypass)
export const minApiVersion = 1;

const IMG_W = 256;
const IMG_H = 256;
const IMG_BYTES = IMG_W * IMG_H * 4;
const MESH_N = 9;
const CELL_PX = 32; // 256 / 8 cells
const NORM_PER_PX = 8; // Q1.10 normalized units per pixel at 256x256
const MAX_DISP_Q10 = 1024;
const BUILTIN_FRAME_COUNT = 64; // builtin_drive.rle: 0..15 checkerboard, 16..63 drive
const EXT_VIDEO_INTERVAL_MS = 50; // target up to ~20 fps playback upload into src_mem

const uploadCanvasBuf = { canvas: null, ctx: null, bytes: null };
function getUploadScratch() {
  if (!uploadCanvasBuf.canvas) {
    const c = document.createElement('canvas');
    c.width = IMG_W;
    c.height = IMG_H;
    uploadCanvasBuf.canvas = c;
    uploadCanvasBuf.ctx = c.getContext('2d', { willReadFrequently: true });
    uploadCanvasBuf.bytes = new Uint8Array(IMG_BYTES);
  }
  return uploadCanvasBuf;
}

const FLAG_BYPASS = 4;
const FLAG_MESH_EN = 8;
const FLAG_EXT_SRC = 16;

function drawMediaFitLetterbox(ctx, el, srcW, srcH) {
  ctx.fillStyle = '#000000';
  ctx.fillRect(0, 0, IMG_W, IMG_H);
  if (!srcW || !srcH) return;
  const scale = Math.min(IMG_W / srcW, IMG_H / srcH);
  const dstW = Math.round(srcW * scale);
  const dstH = Math.round(srcH * scale);
  const dx = Math.floor((IMG_W - dstW) * 0.5);
  const dy = Math.floor((IMG_H - dstH) * 0.5);
  ctx.drawImage(el, 0, 0, srcW, srcH, dx, dy, dstW, dstH);
}

function canvasToXrgb32Base64(canvas, reuseCtx, reuseBytes) {
  const ctx = reuseCtx || canvas.getContext('2d', { willReadFrequently: true });
  const rgba = ctx.getImageData(0, 0, IMG_W, IMG_H).data;
  const bytes = reuseBytes || new Uint8Array(IMG_BYTES);
  for (let i = 0; i < IMG_W * IMG_H; i++) {
    // Little-endian XRGB32: [B, G, R, 0x00]
    bytes[i * 4] = rgba[i * 4 + 2];
    bytes[i * 4 + 1] = rgba[i * 4 + 1];
    bytes[i * 4 + 2] = rgba[i * 4];
    bytes[i * 4 + 3] = 0;
  }
  let bin = '';
  const chunk = 0x8000;
  for (let i = 0; i < bytes.length; i += chunk) {
    bin += String.fromCharCode.apply(null, bytes.subarray(i, i + chunk));
  }
  return btoa(bin);
}

function drawXrgb32ToCanvas(canvas, arrayBuffer) {
  const bytes = new Uint8Array(arrayBuffer);
  if (bytes.length < IMG_BYTES) return false;
  const ctx = canvas.getContext('2d', { willReadFrequently: true });
  const img = ctx.createImageData(IMG_W, IMG_H);
  const rgba = img.data;
  for (let i = 0; i < IMG_W * IMG_H; i++) {
    const p = i * 4;
    // Little-endian XRGB32: [B, G, R, 0x00] -> RGBA
    rgba[p] = bytes[p + 2];
    rgba[p + 1] = bytes[p + 1];
    rgba[p + 2] = bytes[p];
    rgba[p + 3] = 255;
  }
  ctx.putImageData(img, 0, 0);
  return true;
}

function meshRegName(gy, gx) {
  return `M${gy}${gx}`;
}

function packMeshPt(dxQ10, dyQ10) {
  const dx = Math.max(-MAX_DISP_Q10, Math.min(MAX_DISP_Q10, Math.round(dxQ10))) & 0xFFFF;
  const dy = Math.max(-MAX_DISP_Q10, Math.min(MAX_DISP_Q10, Math.round(dyQ10))) & 0xFFFF;
  return (((dy << 16) | dx) >>> 0);
}

function unpackMeshPt(word) {
  const u = (Number(word) >>> 0);
  let dx = u & 0xFFFF;
  let dy = (u >>> 16) & 0xFFFF;
  if (dx >= 0x8000) dx -= 0x10000;
  if (dy >= 0x8000) dy -= 0x10000;
  return { dx, dy };
}

function makeIdentityMesh() {
  return Array.from({ length: MESH_N * MESH_N }, () => ({ dx: 0, dy: 0 }));
}

function readSigned32(regMap, name, fallback = 0) {
  const entry = regMap && regMap[name];
  if (!entry) return fallback;
  const raw = typeof entry.decimal === 'number' ? entry.decimal : parseInt(entry.value || '0', 16);
  if (Number.isNaN(raw)) return fallback;
  return raw | 0;
}

// Quarter-wave Q1.10 sine LUT matching vfpga_top.v bit-for-bit (for Stage 1-3 pre-Mesh preview)
const K_SIN_Q1 = [
  0, 18, 36, 54, 71, 89, 107, 125, 143, 160, 178, 195, 213, 230, 248, 265,
  282, 299, 316, 333, 350, 367, 384, 400, 416, 433, 449, 465, 481, 496, 512, 527,
  543, 558, 573, 587, 602, 616, 630, 644, 658, 672, 685, 698, 711, 724, 737, 749,
  761, 773, 784, 796, 807, 818, 828, 839, 849, 859, 868, 878, 887, 896, 904, 912,
  920, 928, 935, 943, 949, 956, 962, 968, 974, 979, 984, 989, 994, 998, 1002, 1005,
  1008, 1011, 1014, 1016, 1018, 1020, 1022, 1023, 1023, 1024, 1024
];

function sinQ10(degIn) {
  let d = degIn | 0;
  while (d < 0) d += 360;
  while (d >= 360) d -= 360;
  if (d <= 90) return K_SIN_Q1[d];
  if (d <= 180) return K_SIN_Q1[180 - d];
  if (d <= 270) return -K_SIN_Q1[d - 180];
  return -K_SIN_Q1[360 - d];
}

function cosQ10(degIn) {
  return sinQ10((degIn | 0) + 90);
}

// Arithmetic right shift matching Verilog `>>>` for values within JS safe integer range (< 2^53)
function ashr(val, bits) {
  return Math.floor(val / (1 << bits));
}

// Build straight rectangular valid-content mask on RAW src_mem (before Stage 1-3 curves letterbox bars)
function buildSrcValidMask(srcCanvas) {
  const rgba = srcCanvas.getContext('2d', { willReadFrequently: true }).getImageData(0, 0, IMG_W, IMG_H).data;
  const rowActive = (y) => {
    let mn = 255, mx = 0;
    const base = y * IMG_W * 4;
    for (let x = 0; x < IMG_W; x++) {
      const p = base + x * 4;
      const lum = 0.299 * rgba[p] + 0.587 * rgba[p + 1] + 0.114 * rgba[p + 2];
      if (lum < mn) mn = lum;
      if (lum > mx) mx = lum;
    }
    return mx > 24 && (mx - mn) > 12;
  };
  const colActive = (x) => {
    let mn = 255, mx = 0;
    for (let y = 0; y < IMG_H; y++) {
      const p = (y * IMG_W + x) * 4;
      const lum = 0.299 * rgba[p] + 0.587 * rgba[p + 1] + 0.114 * rgba[p + 2];
      if (lum < mn) mn = lum;
      if (lum > mx) mx = lum;
    }
    return mx > 24 && (mx - mn) > 12;
  };

  let y0 = 0, y1 = IMG_H - 1, x0 = 0, x1 = IMG_W - 1;
  while (y0 < y1 && !rowActive(y0)) y0++;
  while (y1 > y0 && !rowActive(y1)) y1--;
  while (x0 < x1 && !colActive(x0)) x0++;
  while (x1 > x0 && !colActive(x1)) x1--;
  if ((y1 - y0) < 64 || (x1 - x0) < 64) {
    x0 = 0; y0 = 0; x1 = IMG_W - 1; y1 = IMG_H - 1;
  }

  const mask = new Uint8Array(IMG_W * IMG_H);
  for (let y = y0; y <= y1; y++) {
    const base = y * IMG_W;
    for (let x = x0; x <= x1; x++) mask[base + x] = 1;
  }
  return mask;
}

function erodeMask(mask, radius) {
  const out = new Uint8Array(IMG_W * IMG_H);
  for (let y = 0; y < IMG_H; y++) {
    for (let x = 0; x < IMG_W; x++) {
      if (!mask[y * IMG_W + x]) continue;
      let ok = true;
      for (let dy = -radius; dy <= radius && ok; dy++) {
        const yy = y + dy;
        if (yy < 0 || yy >= IMG_H) { ok = false; break; }
        for (let dx = -radius; dx <= radius; dx++) {
          const xx = x + dx;
          if (xx < 0 || xx >= IMG_W || !mask[yy * IMG_W + xx]) { ok = false; break; }
        }
      }
      if (ok) out[y * IMG_W + x] = 1;
    }
  }
  return out;
}

// Render exact Stage 1-3 (k1/k2/k3 -> Keystone -> Rotation, BEFORE Mesh) view from src_mem.
// When srcValidMask & outValidMask are provided, warps the straight letterbox mask identically so
// curved black-bar boundaries are excluded pixel-for-pixel in Auto-Detect.
function renderPreMeshCanvas(srcCanvas, outCanvas, p, srcValidMask = null, outValidMask = null) {
  const sCtx = srcCanvas.getContext('2d', { willReadFrequently: true });
  const oCtx = outCanvas.getContext('2d', { willReadFrequently: true });
  const src = sCtx.getImageData(0, 0, IMG_W, IMG_H).data;
  const dstImg = oCtx.createImageData(IMG_W, IMG_H);
  const dst = dstImg.data;
  const cQ = cosQ10(p.rot);
  const sQ = sinQ10(p.rot);

  for (let y = 0; y < IMG_H; y++) {
    const ny0 = (y - 128) * 8;
    const ny0Sq = ny0 * ny0;
    for (let x = 0; x < IMG_W; x++) {
      const nx0 = (x - 128) * 8;
      // Stage 1: Brown-Conrady k1*r^2 + k2*r^4 + k3*r^6
      const r2 = ashr(nx0 * nx0 + ny0Sq, 10);
      const r4 = ashr(r2 * r2, 10);
      const r6 = ashr(r4 * r2, 10);
      const dPoly = ashr(p.k1 * r2 + p.k2 * r4 + p.k3 * r6, 16);
      const distQ = 1024 + dPoly;
      const nx1 = ashr(nx0 * distQ, 10);
      const ny1 = ashr(ny0 * distQ, 10);

      // Stage 2: Projective Keystone
      const sxQ12 = 4096 + ashr(p.ksX * ny1, 10);
      const syQ12 = 4096 + ashr(p.ksY * nx1, 10);
      const nx2 = ashr(nx1 * sxQ12, 12);
      const ny2 = ashr(ny1 * syQ12, 12);

      // Stage 3: Rotation
      const nx3 = ashr(nx2 * cQ + ny2 * sQ, 10);
      const ny3 = ashr(-nx2 * sQ + ny2 * cQ, 10);

      // Inverse sample index matching vfpga_top.v (before Stage 3.5 Mesh)
      const u0 = ashr((nx3 + 1024) * 32, 8);
      const v0 = ashr((ny3 + 1024) * 32, 8);
      const idx = y * IMG_W + x;
      const di = idx * 4;
      if (u0 >= 0 && u0 < IMG_W && v0 >= 0 && v0 < IMG_H) {
        const si = (v0 * IMG_W + u0) * 4;
        dst[di] = src[si];
        dst[di + 1] = src[si + 1];
        dst[di + 2] = src[si + 2];
        dst[di + 3] = 255;
        if (outValidMask && srcValidMask) {
          outValidMask[idx] = srcValidMask[v0 * IMG_W + u0];
        }
      } else {
        dst[di] = 0x0A;
        dst[di + 1] = 0x10;
        dst[di + 2] = 0x1A;
        dst[di + 3] = 255;
        if (outValidMask) outValidMask[idx] = 0;
      }
    }
  }
  oCtx.putImageData(dstImg, 0, 0);
}

// Separable Gaussian smoothing (used for Hessian saddle X-corner detection)
function gaussBlur(gray, sigma = 1.3) {
  const rad = Math.ceil(sigma * 3);
  const k = new Float32Array(rad * 2 + 1);
  let ksum = 0;
  for (let i = -rad; i <= rad; i++) {
    const v = Math.exp(-0.5 * (i * i) / (sigma * sigma));
    k[i + rad] = v;
    ksum += v;
  }
  for (let i = 0; i < k.length; i++) k[i] /= ksum;

  const tmp = new Float32Array(IMG_W * IMG_H);
  const out = new Float32Array(IMG_W * IMG_H);
  for (let y = 0; y < IMG_H; y++) {
    const base = y * IMG_W;
    for (let x = 0; x < IMG_W; x++) {
      let s = 0;
      for (let i = -rad; i <= rad; i++) {
        const xx = Math.max(0, Math.min(IMG_W - 1, x + i));
        s += gray[base + xx] * k[i + rad];
      }
      tmp[base + x] = s;
    }
  }
  for (let y = 0; y < IMG_H; y++) {
    const base = y * IMG_W;
    for (let x = 0; x < IMG_W; x++) {
      let s = 0;
      for (let i = -rad; i <= rad; i++) {
        const yy = Math.max(0, Math.min(IMG_H - 1, y + i));
        s += tmp[yy * IMG_W + x] * k[i + rad];
      }
      out[base + x] = s;
    }
  }
  return out;
}

// Diagonal X-corner polarity check (gates saddle peaks to reject ring crossings / T-junctions)
function xSignScore(gray, x, y, r) {
  if (x < r || x >= IMG_W - r || y < r || y >= IMG_H - r) return 0;
  const tl = gray[(y - r) * IMG_W + (x - r)];
  const tr = gray[(y - r) * IMG_W + (x + r)];
  const bl = gray[(y + r) * IMG_W + (x - r)];
  const br = gray[(y + r) * IMG_W + (x + r)];
  const pos = 0.5 * (tl + br);
  const neg = 0.5 * (tr + bl);
  const caseA = tl > neg && br > neg && tr < pos && bl < pos;
  const caseB = tr > pos && bl > pos && tl < neg && br < neg;
  if (!caseA && !caseB) return 0;
  const adjMin = Math.min(Math.abs(tl - tr), Math.abs(tl - bl), Math.abs(br - tr), Math.abs(br - bl));
  const asym = Math.abs(tl - br) + Math.abs(tr - bl);
  return Math.max(0, adjMin - 0.5 * asym);
}

function medianOf(arr) {
  const s = arr.slice().sort((a, b) => a - b);
  const m = s.length >> 1;
  return (s.length & 1) ? s[m] : 0.5 * (s[m - 1] + s[m]);
}

// Upgraded Hessian saddle X-corner detector (runs on Stage 1-3 pre-Mesh image):
//  1) Per-pixel warped valid mask (excludes straight & Stage 1-3 curved letterbox bars + OOB edges)
//  2) Gaussian-smoothed Hessian saddle sqrt(max(0, -(Ixx*Iyy - Ixy^2))):
//     sharp single peak at true geometric X-corner; straight borders give 0, L-corners <= 0
//  3) Compact diagonal X-sign polarity gate (r=3,4) rejects ring crossings without hitting frame borders
//  4) Unmasked 3x3 saddle-weighted sub-pixel centroid (zero plateau or gate-edge bias)
//  5) Neighbor-median outlier rejection, interior hole fill, gentle smoothing, safe border clamping
function detectCheckerboardMesh(srcCanvas, rawValidMask) {
  const rgba = srcCanvas.getContext('2d', { willReadFrequently: true }).getImageData(0, 0, IMG_W, IMG_H).data;
  const gray0 = new Float32Array(IMG_W * IMG_H);
  for (let i = 0; i < IMG_W * IMG_H; i++) {
    const p = i * 4;
    gray0[i] = 0.299 * rgba[p] + 0.587 * rgba[p + 1] + 0.114 * rgba[p + 2];
  }
  const gs = gaussBlur(gray0, 1.3);

  const validMask = erodeMask(rawValidMask, 4);
  const margin = 4;
  const sad = new Float32Array(IMG_W * IMG_H);
  const xg = new Float32Array(IMG_W * IMG_H);
  let maxXg = 0;

  for (let y = margin; y < IMG_H - margin; y++) {
    const base = y * IMG_W;
    for (let x = margin; x < IMG_W - margin; x++) {
      const idx = base + x;
      if (!validMask[idx]) continue;
      const ixx = gs[idx + 1] - 2 * gs[idx] + gs[idx - 1];
      const iyy = gs[idx + IMG_W] - 2 * gs[idx] + gs[idx - IMG_W];
      const ixy = 0.25 * (gs[idx + IMG_W + 1] - gs[idx + IMG_W - 1] - gs[idx - IMG_W + 1] + gs[idx - IMG_W - 1]);
      const det = ixx * iyy - ixy * ixy;
      sad[idx] = det < 0 ? Math.sqrt(-det) : 0;

      const x3 = xSignScore(gs, x, y, 3);
      const x4 = xSignScore(gs, x, y, 4);
      const gv = Math.max(x3, 0.7 * x4);
      xg[idx] = gv;
      if (gv > maxXg) maxXg = gv;
    }
  }

  const xgThr = Math.max(8, maxXg * 0.12);
  const resp = new Float32Array(IMG_W * IMG_H);
  let maxResp = 0;
  for (let i = 0; i < IMG_W * IMG_H; i++) {
    if (xg[i] >= xgThr) {
      const v = sad[i];
      resp[i] = v;
      if (v > maxResp) maxResp = v;
    }
  }

  const thr = Math.max(4, maxResp * 0.20);
  const rawDx = new Float32Array(MESH_N * MESH_N);
  const rawDy = new Float32Array(MESH_N * MESH_N);
  const valid = new Uint8Array(MESH_N * MESH_N);
  const win = 15;
  let detected = 0;
  let activeSlots = 0;

  for (let gy = 1; gy <= MESH_N - 2; gy++) {
    for (let gx = 1; gx <= MESH_N - 2; gx++) {
      const ex = gx * CELL_PX - 0.5;
      const ey = gy * CELL_PX - 0.5;
      const cx0 = Math.round(ex);
      const cy0 = Math.round(ey);
      if (!validMask[cy0 * IMG_W + cx0]) continue;
      activeSlots++;

      const y0 = Math.max(margin, cy0 - win);
      const y1 = Math.min(IMG_H - 1 - margin, cy0 + win);
      const x0 = Math.max(margin, cx0 - win);
      const x1 = Math.min(IMG_W - 1 - margin, cx0 + win);

      let pMax = 0, peakX = -1, peakY = -1;
      for (let y = y0; y <= y1; y++) {
        const base = y * IMG_W;
        for (let x = x0; x <= x1; x++) {
          const v = resp[base + x];
          if (v > pMax) { pMax = v; peakX = x; peakY = y; }
        }
      }
      if (pMax < thr || peakX < 0) continue;

      // Sub-pixel centroid on UNMASKED 3x3 saddle patch so gate boundary never biases peak
      let sumW = 0, sumX = 0, sumY = 0;
      for (let dy = -1; dy <= 1; dy++) {
        const py = peakY + dy;
        for (let dx = -1; dx <= 1; dx++) {
          const px = peakX + dx;
          const w = sad[py * IMG_W + px];
          sumW += w;
          sumX += px * w;
          sumY += py * w;
        }
      }
      if (sumW <= 0) continue;

      const bestX = sumX / sumW;
      const bestY = sumY / sumW;
      const idx = gy * MESH_N + gx;
      rawDx[idx] = bestX - ex;
      rawDy[idx] = bestY - ey;
      valid[idx] = 1;
      detected++;
    }
  }

  // Outlier rejection against local neighbor median
  let outliers = 0;
  const toDrop = [];
  for (let gy = 1; gy <= MESH_N - 2; gy++) {
    for (let gx = 1; gx <= MESH_N - 2; gx++) {
      const idx = gy * MESH_N + gx;
      if (!valid[idx]) continue;
      const ndx = [], ndy = [];
      for (let dy = -1; dy <= 1; dy++) {
        for (let dx = -1; dx <= 1; dx++) {
          if (dx === 0 && dy === 0) continue;
          const nIdx = (gy + dy) * MESH_N + (gx + dx);
          if (valid[nIdx]) { ndx.push(rawDx[nIdx]); ndy.push(rawDy[nIdx]); }
        }
      }
      if (ndx.length >= 3) {
        const dev = Math.hypot(rawDx[idx] - medianOf(ndx), rawDy[idx] - medianOf(ndy));
        if (dev > 5.0) toDrop.push(idx);
      }
    }
  }
  for (const idx of toDrop) {
    valid[idx] = 0;
    rawDx[idx] = 0;
    rawDy[idx] = 0;
    outliers++;
    detected--;
  }

  // Interpolate missing slots strictly inside validMask (never pull black-bar rows to fake values)
  for (let pass = 0; pass < 4; pass++) {
    for (let gy = 1; gy <= MESH_N - 2; gy++) {
      for (let gx = 1; gx <= MESH_N - 2; gx++) {
        const idx = gy * MESH_N + gx;
        if (valid[idx]) continue;
        const cx0 = Math.round(gx * CELL_PX - 0.5);
        const cy0 = Math.round(gy * CELL_PX - 0.5);
        if (!validMask[cy0 * IMG_W + cx0]) continue;
        let sx = 0, sy = 0, cnt = 0;
        const nbs = [idx - 1, idx + 1, idx - MESH_N, idx + MESH_N];
        for (const n of nbs) {
          if (valid[n]) { sx += rawDx[n]; sy += rawDy[n]; cnt++; }
        }
        if (cnt >= 2) {
          rawDx[idx] = sx / cnt;
          rawDy[idx] = sy / cnt;
          valid[idx] = 1;
        }
      }
    }
  }

  // Gentle interior smoothing (damps single-pixel jitter without flattening genuine curves)
  const smDx = Float32Array.from(rawDx);
  const smDy = Float32Array.from(rawDy);
  if (detected > 0) {
    for (let gy = 1; gy <= MESH_N - 2; gy++) {
      for (let gx = 1; gx <= MESH_N - 2; gx++) {
        const idx = gy * MESH_N + gx;
        if (!valid[idx]) continue;
        let sx = 0, sy = 0, cnt = 0;
        const nbs = [idx - 1, idx + 1, idx - MESH_N, idx + MESH_N];
        for (const n of nbs) {
          if (valid[n]) { sx += rawDx[n]; sy += rawDy[n]; cnt++; }
        }
        if (cnt >= 2) {
          smDx[idx] = 0.85 * rawDx[idx] + 0.15 * (sx / cnt);
          smDy[idx] = 0.85 * rawDy[idx] + 0.15 * (sy / cnt);
        }
      }
    }
  }

  const mesh = makeIdentityMesh();
  const clampQ10 = (px) => Math.max(-MAX_DISP_Q10, Math.min(MAX_DISP_Q10, Math.round(px * NORM_PER_PX)));
  for (let gy = 1; gy <= MESH_N - 2; gy++) {
    for (let gx = 1; gx <= MESH_N - 2; gx++) {
      const idx = gy * MESH_N + gx;
      if (valid[idx]) {
        mesh[idx] = { dx: clampQ10(smDx[idx]), dy: clampQ10(smDy[idx]) };
      }
    }
  }

  // Safe border continuation: linearly extrapolate only when BOTH anchors are valid and close;
  // otherwise copy nearest valid inner node to prevent inverted spikes across black letterbox bars.
  const clampD = (v) => Math.max(-MAX_DISP_Q10, Math.min(MAX_DISP_Q10, Math.round(v)));
  const maxStepQ10 = 4 * NORM_PER_PX;
  const safeBorder = (dstIdx, aIdx, bIdx) => {
    if (valid[aIdx] && valid[bIdx]) {
      const stepX = Math.max(-maxStepQ10, Math.min(maxStepQ10, mesh[aIdx].dx - mesh[bIdx].dx));
      const stepY = Math.max(-maxStepQ10, Math.min(maxStepQ10, mesh[aIdx].dy - mesh[bIdx].dy));
      mesh[dstIdx] = { dx: clampD(mesh[aIdx].dx + stepX), dy: clampD(mesh[aIdx].dy + stepY) };
      valid[dstIdx] = 1;
    } else if (valid[aIdx]) {
      mesh[dstIdx] = { dx: mesh[aIdx].dx, dy: mesh[aIdx].dy };
      valid[dstIdx] = 1;
    } else if (valid[bIdx]) {
      mesh[dstIdx] = { dx: mesh[bIdx].dx, dy: mesh[bIdx].dy };
      valid[dstIdx] = 1;
    }
  };

  for (let gx = 1; gx <= MESH_N - 2; gx++) {
    // Fill missing letterbox rows (e.g. gy=1 or gy=7) by flat copy from nearest valid inner row
    if (!valid[1 * MESH_N + gx] && valid[2 * MESH_N + gx]) {
      mesh[1 * MESH_N + gx] = { ...mesh[2 * MESH_N + gx] };
      valid[1 * MESH_N + gx] = 1;
    }
    if (!valid[7 * MESH_N + gx] && valid[6 * MESH_N + gx]) {
      mesh[7 * MESH_N + gx] = { ...mesh[6 * MESH_N + gx] };
      valid[7 * MESH_N + gx] = 1;
    }
    safeBorder(0 * MESH_N + gx, 1 * MESH_N + gx, 2 * MESH_N + gx);
    safeBorder(8 * MESH_N + gx, 7 * MESH_N + gx, 6 * MESH_N + gx);
  }
  for (let gy = 0; gy < MESH_N; gy++) {
    if (!valid[gy * MESH_N + 1] && valid[gy * MESH_N + 2]) {
      mesh[gy * MESH_N + 1] = { ...mesh[gy * MESH_N + 2] };
      valid[gy * MESH_N + 1] = 1;
    }
    if (!valid[gy * MESH_N + 7] && valid[gy * MESH_N + 6]) {
      mesh[gy * MESH_N + 7] = { ...mesh[gy * MESH_N + 6] };
      valid[gy * MESH_N + 7] = 1;
    }
    safeBorder(gy * MESH_N + 0, gy * MESH_N + 1, gy * MESH_N + 2);
    safeBorder(gy * MESH_N + 8, gy * MESH_N + 7, gy * MESH_N + 6);
  }

  return { mesh, detected, outliers, total: activeSlots || 49 };
}

export default function GridAlignerMeshPane() {
  const React = window.React || window.FBB?.React;
  const { useState, useEffect, useRef } = window.FBB?.hooks || React;
  const dashboard = window.FBB?.useDashboard ? window.FBB.useDashboard() : null;
  const socket = dashboard?.socket;
  const regsCtx = window.FBB?.useRegisters ? window.FBB.useRegisters() : null;
  const rawRegs = regsCtx?.effectiveRegisters || regsCtx?.registers || dashboard?.registers || [];

  const alignRegs = {};
  const gpioRegs = {};
  if (Array.isArray(rawRegs)) {
    for (const r of rawRegs) {
      if (!r || !r.name) continue;
      if (r.deviceName === 'align_ctrl0') {
        alignRegs[r.name] = r;
      } else if (r.deviceName === 'gpio0') {
        gpioRegs[r.name] = r;
      }
    }
  } else if (rawRegs && typeof rawRegs === 'object') {
    if (rawRegs.align_ctrl0) Object.assign(alignRegs, rawRegs.align_ctrl0);
    if (rawRegs.gpio0) Object.assign(gpioRegs, rawRegs.gpio0);
  }
  const videoModeOn = (readSigned32(gpioRegs, 'GPIO_DATA', 0) & (1 << 6)) !== 0;

  const [flags, setFlags] = useState(1 | FLAG_MESH_EN);
  const [mesh, setMesh] = useState(makeIdentityMesh);
  const [frameIdx, setFrameIdx] = useState(0);
  const [extVideoState, setExtVideoState] = useState({ active: false, duration: 0, time: 0, name: '' });
  const hdmiAudioEnabled = Boolean(dashboard?.hdmiAudioEnabled);
  const [zoom, setZoom] = useState(100); // % relative to current pane Fit size (50..400)
  const [fitSize, setFitSize] = useState(280);
  const [hoverIdx, setHoverIdx] = useState(-1);
  const [srcVersion, setSrcVersion] = useState(0);
  const [statusMsg, setStatusMsg] = useState('Reading src_mem (256x256)...');

  const viewportRef = useRef(null);
  const canvasRef = useRef(null);
  const srcCanvasRef = useRef(null);
  const preMeshCanvasRef = useRef(null);
  const dragRef = useRef({ active: false, idx: -1 });
  const lastEmitRef = useRef(0);
  const lastFrameEmitRef = useRef(0);
  const frameScrubRef = useRef(false);
  const frameIdxRef = useRef(0);
  const extVideoElRef = useRef(null);
  const extVideoUrlRef = useRef('');
  const extVideoUploadingRef = useRef(false);
  const extVideoTimeRef = useRef(0);
  const extVideoScrubRef = useRef(false);
  const pendingSeekRef = useRef(null); // { time, label }
  const extVideoActiveRef = useRef(false);
  extVideoActiveRef.current = extVideoState.active;
  const audioOnRef = useRef(false);
  audioOnRef.current = hdmiAudioEnabled;
  const videoModeOnRef = useRef(videoModeOn);
  videoModeOnRef.current = videoModeOn;
  const fetchingRef = useRef(false);
  const pendingFetchRef = useRef(null); // { seq, label }
  const lastFetchedSeqRef = useRef(null);
  const mountedRef = useRef(true);
  const meshRef = useRef(mesh);
  meshRef.current = mesh;
  const flagsRef = useRef(flags);
  flagsRef.current = flags;
  const srcSeqRef = useRef(0);
  const hasSrcSeq = alignRegs.SRC_SEQ !== undefined;
  const curSrcSeq = hasSrcSeq ? (readSigned32(alignRegs, 'SRC_SEQ', 0) >>> 0) : null;
  if (curSrcSeq !== null) srcSeqRef.current = curSrcSeq;

  const ensureSrcCanvas = () => {
    if (!srcCanvasRef.current) {
      const c = document.createElement('canvas');
      c.width = IMG_W;
      c.height = IMG_H;
      srcCanvasRef.current = c;
    }
    return srcCanvasRef.current;
  };

  // Single Source of Truth: pull raw XRGB32 bytes directly from SHM src_mem
  const fetchSrcMem = async (seq, label) => {
    if (fetchingRef.current) {
      pendingFetchRef.current = { seq, label };
      return;
    }
    fetchingRef.current = true;
    try {
      const resp = await fetch(`/api/shm/read?deviceName=src_mem&offset=0&length=${IMG_BYTES}`, {
        cache: 'no-store'
      });
      if (!resp.ok) {
        if (mountedRef.current) {
          setStatusMsg(`src_mem read failed (${resp.status})`);
        }
        return;
      }
      const buf = await resp.arrayBuffer();
      if (!mountedRef.current) return;
      if (drawXrgb32ToCanvas(ensureSrcCanvas(), buf)) {
        if (seq !== null && seq !== undefined) {
          lastFetchedSeqRef.current = seq;
        }
        setSrcVersion((v) => v + 1);
        if (label) {
          setStatusMsg(label);
        } else if (seq !== null && seq !== undefined) {
          setStatusMsg(`Synced src_mem (256x256, seq=#${seq})`);
        } else {
          setStatusMsg('Synced src_mem (256x256)');
        }
      }
    } catch (err) {
      if (mountedRef.current) {
        setStatusMsg(`src_mem read error: ${err.message}`);
      }
    } finally {
      fetchingRef.current = false;
      const pending = pendingFetchRef.current;
      pendingFetchRef.current = null;
      if (pending && mountedRef.current) {
        fetchSrcMem(pending.seq, pending.label);
      }
    }
  };

  useEffect(() => {
    mountedRef.current = true;
    fetchSrcMem(curSrcSeq, null);
    return () => {
      mountedRef.current = false;
    };
  }, []);

  // Re-fetch src_mem whenever main.c or another tab bumps SRC_SEQ in still mode.
  // While GPIO B6 (video mode) is ON, hold the current calibration frame in Mesh Editor.
  useEffect(() => {
    if (videoModeOn) return;
    if (curSrcSeq === null) return;
    if (lastFetchedSeqRef.current === curSrcSeq) return;
    fetchSrcMem(curSrcSeq, null);
  }, [curSrcSeq, videoModeOn]);

  useEffect(() => {
    if (videoModeOn && srcVersion > 0) {
      setStatusMsg('Calibration frame held (GPIO B6 video playing on HDMI)');
    }
  }, [videoModeOn]);

  // Automatically track available pane size so undocking/maximizing scales the entire image + mesh
  useEffect(() => {
    const el = viewportRef.current;
    if (!el) return;
    const measure = () => {
      const pad = 16;
      const avail = Math.min(el.clientWidth - pad, el.clientHeight - pad);
      if (avail > 64) {
        setFitSize(Math.floor(avail));
      }
    };
    measure();
    if (typeof ResizeObserver !== 'undefined') {
      const ro = new ResizeObserver(measure);
      ro.observe(el);
      return () => ro.disconnect();
    }
    window.addEventListener('resize', measure);
    return () => window.removeEventListener('resize', measure);
  }, []);

  let meshSig = '';
  for (let i = 0; i < MESH_N * MESH_N; i++) {
    const gy = Math.floor(i / MESH_N);
    const gx = i % MESH_N;
    meshSig += `${readSigned32(alignRegs, meshRegName(gy, gx), 0) >>> 0},`;
  }

  useEffect(() => {
    if (!alignRegs || Object.keys(alignRegs).length === 0) return;
    const nextFlags = readSigned32(alignRegs, 'FLAGS', 1 | FLAG_MESH_EN) >>> 0;
    setFlags(nextFlags);
    if (!dragRef.current.active) {
      const nextMesh = makeIdentityMesh();
      for (let gy = 0; gy < MESH_N; gy++) {
        for (let gx = 0; gx < MESH_N; gx++) {
          nextMesh[gy * MESH_N + gx] = unpackMeshPt(readSigned32(alignRegs, meshRegName(gy, gx), 0));
        }
      }
      setMesh(nextMesh);
    }
  }, [alignRegs.FLAGS?.decimal, meshSig]);

  const writeRegs = (regObj) => {
    if (!socket || !socket.emit) return;
    socket.emit('mmio:write', { deviceName: 'align_ctrl0', registers: regObj });
  };

  const writeReg = (regName, intVal) => {
    writeRegs({ [regName]: (intVal | 0) >>> 0 });
  };

  const writeAllMesh = (nextMesh) => {
    const payload = {};
    for (let gy = 0; gy < MESH_N; gy++) {
      for (let gx = 0; gx < MESH_N; gx++) {
        const pt = nextMesh[gy * MESH_N + gx];
        payload[meshRegName(gy, gx)] = packMeshPt(pt.dx, pt.dy);
      }
    }
    writeRegs(payload);
  };

  const displayPx = Math.max(120, Math.round(fitSize * (zoom / 100)));
  const meshOn = (flags & FLAG_MESH_EN) !== 0;
  const bypassOn = (flags & FLAG_BYPASS) !== 0;
  const extSrcOn = (flags & FLAG_EXT_SRC) !== 0;

  // Stage 1-3 parameters (k1/k2/k3 -> Keystone -> Rotation) applied BEFORE Stage 3.5 Mesh in vfpga_top.v
  const stageParams = {
    k1: readSigned32(alignRegs, 'K1_Q16', 0),
    k2: readSigned32(alignRegs, 'K2_Q16', 0),
    k3: readSigned32(alignRegs, 'K3_Q16', 0),
    ksX: readSigned32(alignRegs, 'KS_X_Q12', 0),
    ksY: readSigned32(alignRegs, 'KS_Y_Q12', 0),
    rot: readSigned32(alignRegs, 'ROT_DEG', 0)
  };
  const hasStage13 =
    stageParams.k1 !== 0 || stageParams.k2 !== 0 || stageParams.k3 !== 0 ||
    stageParams.ksX !== 0 || stageParams.ksY !== 0 || stageParams.rot !== 0;
  const stageSig = `${stageParams.k1},${stageParams.k2},${stageParams.k3},${stageParams.ksX},${stageParams.ksY},${stageParams.rot}`;

  const ensurePreMeshCanvas = () => {
    if (!preMeshCanvasRef.current) {
      const c = document.createElement('canvas');
      c.width = IMG_W;
      c.height = IMG_H;
      preMeshCanvasRef.current = c;
    }
    return preMeshCanvasRef.current;
  };

  // Recompute Stage 1-3 pre-Mesh preview only when src_mem, Stage 1-3 params, or Mesh ON changes
  const [preMeshVersion, setPreMeshVersion] = useState(0);
  useEffect(() => {
    if (!srcCanvasRef.current || srcVersion === 0) return;
    if (!meshOn || !hasStage13) return;
    renderPreMeshCanvas(srcCanvasRef.current, ensurePreMeshCanvas(), stageParams);
    setPreMeshVersion((v) => v + 1);
  }, [srcVersion, meshOn, hasStage13, stageSig]);

  // Single Source of Truth for displayed & hit-test node coordinates in 256x256 space
  const EDGE_PAD = 3;
  const nodeDisplayPos = (gy, gx, pt) => {
    const baseX = Math.min(IMG_W - 1, gx * CELL_PX);
    const baseY = Math.min(IMG_H - 1, gy * CELL_PX);
    const p = pt || { dx: 0, dy: 0 };
    const rawX = baseX + p.dx / NORM_PER_PX;
    const rawY = baseY + p.dy / NORM_PER_PX;
    return {
      x: Math.max(EDGE_PAD, Math.min(IMG_W - 1 - EDGE_PAD, rawX)),
      y: Math.max(EDGE_PAD, Math.min(IMG_H - 1 - EDGE_PAD, rawY)),
      baseX,
      baseY,
      moved: p.dx !== 0 || p.dy !== 0
    };
  };

  // Render HiDPI vector-crisp mesh overlay over the src_mem image
  useEffect(() => {
    const canvas = canvasRef.current;
    if (!canvas) return;

    const dpr = Math.min(2, window.devicePixelRatio || 1);
    const backingPx = Math.min(2048, Math.max(IMG_W, Math.round(displayPx * dpr)));
    if (canvas.width !== backingPx || canvas.height !== backingPx) {
      canvas.width = backingPx;
      canvas.height = backingPx;
    }

    const ctx = canvas.getContext('2d');
    const scale = backingPx / IMG_W;
    ctx.setTransform(1, 0, 0, 1, 0, 0);
    ctx.clearRect(0, 0, backingPx, backingPx);

    if (srcCanvasRef.current && srcVersion > 0) {
      ctx.imageSmoothingEnabled = false;
      const bgCanvas = (meshOn && hasStage13 && preMeshCanvasRef.current)
        ? preMeshCanvasRef.current
        : srcCanvasRef.current;
      ctx.drawImage(bgCanvas, 0, 0, backingPx, backingPx);
    } else {
      ctx.fillStyle = '#0f172a';
      ctx.fillRect(0, 0, backingPx, backingPx);
    }

    if (bypassOn) {
      ctx.fillStyle = 'rgba(15, 23, 42, 0.22)';
      ctx.fillRect(0, 0, backingPx, backingPx);
    }

    if (!meshOn) return;

    const ptCanvas = (gy, gx) => {
      const d = nodeDisplayPos(gy, gx, mesh[gy * MESH_N + gx]);
      return {
        x: d.x * scale,
        y: d.y * scale,
        baseX: d.baseX * scale,
        baseY: d.baseY * scale,
        moved: d.moved
      };
    };

    ctx.save();
    ctx.lineWidth = Math.max(1.2, Math.min(2.2, backingPx / 320));
    ctx.strokeStyle = 'rgba(56, 189, 248, 0.88)';
    ctx.beginPath();
    for (let gy = 0; gy < MESH_N; gy++) {
      for (let gx = 0; gx < MESH_N - 1; gx++) {
        const a = ptCanvas(gy, gx);
        const b = ptCanvas(gy, gx + 1);
        ctx.moveTo(a.x, a.y);
        ctx.lineTo(b.x, b.y);
      }
    }
    for (let gx = 0; gx < MESH_N; gx++) {
      for (let gy = 0; gy < MESH_N - 1; gy++) {
        const a = ptCanvas(gy, gx);
        const b = ptCanvas(gy + 1, gx);
        ctx.moveTo(a.x, a.y);
        ctx.lineTo(b.x, b.y);
      }
    }
    ctx.stroke();

    const baseR = Math.max(4, Math.min(8, backingPx / 90));
    for (let gy = 0; gy < MESH_N; gy++) {
      for (let gx = 0; gx < MESH_N; gx++) {
        const idx = gy * MESH_N + gx;
        const p = ptCanvas(gy, gx);
        if (p.moved) {
          ctx.beginPath();
          ctx.strokeStyle = 'rgba(251, 146, 60, 0.78)';
          ctx.moveTo(p.baseX, p.baseY);
          ctx.lineTo(p.x, p.y);
          ctx.stroke();
        }
        const isActive = idx === hoverIdx || (dragRef.current.active && idx === dragRef.current.idx);
        ctx.beginPath();
        ctx.arc(p.x, p.y, isActive ? baseR * 1.45 : baseR, 0, Math.PI * 2);
        ctx.fillStyle = isActive ? '#fbbf24' : (p.moved ? '#f97316' : '#38bdf8');
        ctx.fill();
        ctx.strokeStyle = '#0f172a';
        ctx.lineWidth = Math.max(1, baseR * 0.25);
        ctx.stroke();
      }
    }
    ctx.restore();
  }, [mesh, flags, hoverIdx, displayPx, meshOn, bypassOn, srcVersion, preMeshVersion, hasStage13]);

  const getCanvasCoords = (e) => {
    const canvas = canvasRef.current;
    if (!canvas) return { x: 0, y: 0 };
    const rect = canvas.getBoundingClientRect();
    return {
      x: ((e.clientX - rect.left) / rect.width) * IMG_W,
      y: ((e.clientY - rect.top) / rect.height) * IMG_H
    };
  };

  const findNearestNode = (cx, cy) => {
    let best = -1;
    let bestD2 = 16 * 16;
    for (let gy = 0; gy < MESH_N; gy++) {
      for (let gx = 0; gx < MESH_N; gx++) {
        const idx = gy * MESH_N + gx;
        const d = nodeDisplayPos(gy, gx, meshRef.current[idx]);
        const d2 = (cx - d.x) * (cx - d.x) + (cy - d.y) * (cy - d.y);
        if (d2 < bestD2) {
          bestD2 = d2;
          best = idx;
        }
      }
    }
    return best;
  };

  const handlePointerDown = (e) => {
    if (!meshOn) return;
    const { x, y } = getCanvasCoords(e);
    const idx = findNearestNode(x, y);
    if (idx < 0) return;
    dragRef.current = { active: true, idx };
    setHoverIdx(idx);
    if (e.currentTarget.setPointerCapture) {
      try { e.currentTarget.setPointerCapture(e.pointerId); } catch (_) {}
    }
  };

  const handlePointerMove = (e) => {
    if (!meshOn) {
      if (hoverIdx !== -1) setHoverIdx(-1);
      return;
    }
    const { x, y } = getCanvasCoords(e);
    if (!dragRef.current.active) {
      setHoverIdx(findNearestNode(x, y));
      return;
    }
    const idx = dragRef.current.idx;
    const gy = Math.floor(idx / MESH_N);
    const gx = idx % MESH_N;
    const baseX = Math.min(IMG_W - 1, gx * CELL_PX);
    const baseY = Math.min(IMG_H - 1, gy * CELL_PX);
    const dxQ10 = Math.max(-MAX_DISP_Q10, Math.min(MAX_DISP_Q10, Math.round((x - baseX) * NORM_PER_PX)));
    const dyQ10 = Math.max(-MAX_DISP_Q10, Math.min(MAX_DISP_Q10, Math.round((y - baseY) * NORM_PER_PX)));

    const next = meshRef.current.slice();
    next[idx] = { dx: dxQ10, dy: dyQ10 };
    setMesh(next);
    setStatusMsg(`Node (${gx},${gy}): dx=${dxQ10}, dy=${dyQ10} (Q1.10)`);

    const now = Date.now();
    if (now - lastEmitRef.current >= 40) {
      lastEmitRef.current = now;
      writeReg(meshRegName(gy, gx), packMeshPt(dxQ10, dyQ10));
    }
  };

  const handlePointerUp = (e) => {
    if (!dragRef.current.active) return;
    const idx = dragRef.current.idx;
    dragRef.current = { active: false, idx: -1 };
    const gy = Math.floor(idx / MESH_N);
    const gx = idx % MESH_N;
    const pt = meshRef.current[idx] || { dx: 0, dy: 0 };
    writeReg(meshRegName(gy, gx), packMeshPt(pt.dx, pt.dy));
    if (e.currentTarget.releasePointerCapture) {
      try { e.currentTarget.releasePointerCapture(e.pointerId); } catch (_) {}
    }
  };

  const handleAutoDetect = () => {
    if (!srcCanvasRef.current || srcVersion === 0) {
      setStatusMsg('src_mem not ready yet');
      return;
    }
    // Always detect in Stage 1-3 pre-Mesh space so M00..M88 store pure residual warp
    // and match what Mesh Editor displays when Mesh: ON.
    const srcMask = buildSrcValidMask(srcCanvasRef.current);
    let detectCanvas = srcCanvasRef.current;
    let detectMask = srcMask;
    if (hasStage13) {
      detectCanvas = ensurePreMeshCanvas();
      detectMask = new Uint8Array(IMG_W * IMG_H);
      renderPreMeshCanvas(srcCanvasRef.current, detectCanvas, stageParams, srcMask, detectMask);
      setPreMeshVersion((v) => v + 1);
    }
    const res = detectCheckerboardMesh(detectCanvas, detectMask);
    setMesh(res.mesh);
    const nextFlags = flags | FLAG_MESH_EN;
    setFlags(nextFlags);
    const payload = { FLAGS: nextFlags };
    for (let gy = 0; gy < MESH_N; gy++) {
      for (let gx = 0; gx < MESH_N; gx++) {
        const pt = res.mesh[gy * MESH_N + gx];
        payload[meshRegName(gy, gx)] = packMeshPt(pt.dx, pt.dy);
      }
    }
    writeRegs(payload);
    const modeTag = hasStage13 ? 'post-k1/KS/Rot' : 'raw src_mem';
    const outTag = res.outliers > 0 ? `, dropped ${res.outliers}` : '';
    setStatusMsg(`Auto-Detect (${modeTag}): ${res.detected}/${res.total} corners${outTag}`);
  };

  const releaseExtVideo = () => {
    const v = extVideoElRef.current;
    if (v) {
      try { v.pause(); } catch (_) {}
      v.removeAttribute('src');
      try { v.load(); } catch (_) {}
      extVideoElRef.current = null;
    }
    if (extVideoUrlRef.current) {
      URL.revokeObjectURL(extVideoUrlRef.current);
      extVideoUrlRef.current = '';
    }
    setExtVideoState({ active: false, duration: 0, time: 0, name: '' });
  };

  useEffect(() => {
    return () => {
      const v = extVideoElRef.current;
      if (v) {
        try { v.pause(); } catch (_) {}
        v.removeAttribute('src');
      }
      if (extVideoUrlRef.current) {
        URL.revokeObjectURL(extVideoUrlRef.current);
        extVideoUrlRef.current = '';
      }
    };
  }, []);

  const uploadElementToSrcMem = async (el, srcW, srcH, syncMeshLabel) => {
    const { canvas: tmp, ctx, bytes } = getUploadScratch();
    drawMediaFitLetterbox(ctx, el, srcW, srcH);
    const b64 = canvasToXrgb32Base64(tmp, ctx, bytes);
    const resp = await fetch('/api/shm/write', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ deviceName: 'src_mem', offset: 0, data: b64 })
    });
    if (!resp.ok) {
      const err = await resp.json().catch(() => ({}));
      throw new Error(err.error || `HTTP ${resp.status}`);
    }
    const nextSeq = (srcSeqRef.current + 1) >>> 0;
    srcSeqRef.current = nextSeq;
    if ((flagsRef.current & FLAG_EXT_SRC) === 0) {
      const nextFlags = flagsRef.current | FLAG_EXT_SRC;
      setFlags(nextFlags);
      writeRegs({ FLAGS: nextFlags, SRC_SEQ: nextSeq });
    } else {
      writeReg('SRC_SEQ', nextSeq);
    }
    if (syncMeshLabel) {
      await fetchSrcMem(nextSeq, syncMeshLabel(nextSeq));
    }
  };

  const seekAndUploadExtVideo = (targetSec, labelPrefix) => {
    const v = extVideoElRef.current;
    if (!v || !v.videoWidth || !v.videoHeight) return;
    const dur = Number.isFinite(v.duration) && v.duration > 0 ? v.duration : 0;
    const clamped = Math.max(0, Math.min(dur > 0.02 ? dur - 0.02 : dur, targetSec));
    extVideoTimeRef.current = clamped;
    setExtVideoState((s) => ({ ...s, time: clamped }));

    const doDrawAndUpload = async () => {
      if (!mountedRef.current || extVideoElRef.current !== v) return;
      if (extVideoUploadingRef.current) {
        pendingSeekRef.current = { time: clamped, label: labelPrefix };
        return;
      }
      if (v.readyState < 2) {
        v.addEventListener('loadeddata', () => {
          if (mountedRef.current && extVideoElRef.current === v) doDrawAndUpload();
        }, { once: true });
        return;
      }
      extVideoUploadingRef.current = true;
      try {
        await uploadElementToSrcMem(
          v,
          v.videoWidth,
          v.videoHeight,
          (seq) => `${labelPrefix || 'Video'} @ ${clamped.toFixed(2)}s -> src_mem (seq=#${seq})`
        );
      } catch (err) {
        if (mountedRef.current) setStatusMsg(`Video frame upload error: ${err.message}`);
      } finally {
        extVideoUploadingRef.current = false;
        const pending = pendingSeekRef.current;
        pendingSeekRef.current = null;
        if (pending && mountedRef.current && !videoModeOnRef.current) {
          seekAndUploadExtVideo(pending.time, pending.label);
        }
      }
    };

    const needsSeek = Math.abs(v.currentTime - clamped) >= 0.005;
    if (!needsSeek && v.readyState >= 2) {
      doDrawAndUpload();
    } else if (!needsSeek) {
      v.addEventListener('loadeddata', () => {
        if (mountedRef.current && extVideoElRef.current === v) doDrawAndUpload();
      }, { once: true });
    } else {
      const onSeeked = () => {
        v.removeEventListener('seeked', onSeeked);
        doDrawAndUpload();
      };
      v.addEventListener('seeked', onSeeked, { once: true });
      v.currentTime = clamped;
    }
  };

  // External video playback loop when GPIO B6 = ON: stream frames into src_mem for HDMI Output,
  // while Mesh Editor keeps holding the calibration frame selected by the slider.
  useEffect(() => {
    if (!extVideoState.active) return;
    const v = extVideoElRef.current;
    if (!v) return;
    if (!videoModeOn) {
      try { v.pause(); } catch (_) {}
      seekAndUploadExtVideo(extVideoTimeRef.current, extVideoState.name || 'Video');
      return;
    }
    let cancelled = false;
    v.loop = true;
    v.muted = !audioOnRef.current;
    v.play().catch(() => {});

    const tickUpload = async () => {
      if (cancelled || !mountedRef.current || !videoModeOnRef.current) return;
      if (extVideoUploadingRef.current || v.readyState < 2 || !v.videoWidth) return;
      extVideoUploadingRef.current = true;
      try {
        await uploadElementToSrcMem(v, v.videoWidth, v.videoHeight, null);
      } catch (_) {
      } finally {
        extVideoUploadingRef.current = false;
      }
    };

    // Use an inline Web Worker timer so playback upload cadence is less affected when
    // another monitor/window has focus (falls back to setInterval if Worker is unavailable).
    let worker = null;
    let workerUrl = '';
    let fallbackTimer = null;
    try {
      const code = `let t=null;self.onmessage=e=>{if(e.data==='stop'){if(t)clearInterval(t);t=null;}else if(typeof e.data==='number'){if(t)clearInterval(t);t=setInterval(()=>self.postMessage(1),e.data);}};`;
      workerUrl = URL.createObjectURL(new Blob([code], { type: 'application/javascript' }));
      worker = new Worker(workerUrl);
      worker.onmessage = tickUpload;
      worker.postMessage(EXT_VIDEO_INTERVAL_MS);
    } catch (_) {
      fallbackTimer = setInterval(tickUpload, EXT_VIDEO_INTERVAL_MS);
    }

    return () => {
      cancelled = true;
      if (worker) {
        try { worker.postMessage('stop'); worker.terminate(); } catch (_) {}
      }
      if (workerUrl) URL.revokeObjectURL(workerUrl);
      if (fallbackTimer) clearInterval(fallbackTimer);
    };
  }, [videoModeOn, extVideoState.active]);

  useEffect(() => {
    const v = extVideoElRef.current;
    if (v) v.muted = !hdmiAudioEnabled;
  }, [hdmiAudioEnabled, extVideoState.active]);

  const handleLoadImage = (e) => {
    const file = e.target.files && e.target.files[0];
    if (!file) return;
    e.target.value = '';
    const isVideoFile = (file.type && file.type.startsWith('video/')) ||
      /\.(mp4|webm|mov|m4v)$/i.test(file.name);

    if (isVideoFile) {
      releaseExtVideo();
      const url = URL.createObjectURL(file);
      extVideoUrlRef.current = url;
      const v = document.createElement('video');
      v.muted = true;
      v.playsInline = true;
      v.preload = 'auto';
      v.loop = true;
      extVideoElRef.current = v;
      setStatusMsg(`Loading video ${file.name}...`);
      v.onloadeddata = () => {
        if (!mountedRef.current || extVideoElRef.current !== v) return;
        const dur = Number.isFinite(v.duration) && v.duration > 0 ? v.duration : 0;
        extVideoTimeRef.current = 0;
        setExtVideoState({ active: true, duration: dur, time: 0, name: file.name });
        seekAndUploadExtVideo(0, file.name);
      };
      v.onerror = () => {
        if (mountedRef.current) setStatusMsg(`Unsupported video file: ${file.name}`);
        releaseExtVideo();
      };
      v.src = url;
      return;
    }

    releaseExtVideo();
    const url = URL.createObjectURL(file);
    const img = new Image();
    img.onload = async () => {
      URL.revokeObjectURL(url);
      setStatusMsg(`Uploading ${file.name} -> src_mem...`);
      try {
        await uploadElementToSrcMem(
          img,
          img.naturalWidth || img.width,
          img.naturalHeight || img.height,
          (seq) => `Loaded ${file.name} -> src_mem (256x256, seq=#${seq})`
        );
      } catch (err) {
        setStatusMsg(`Upload error: ${err.message}`);
      }
    };
    img.onerror = () => {
      URL.revokeObjectURL(url);
      setStatusMsg(`Unsupported image file: ${file.name}`);
    };
    img.src = url;
  };

  const handleRestoreBuiltin = () => {
    releaseExtVideo();
    const nextFlags = flagsRef.current & ~FLAG_EXT_SRC;
    setFlags(nextFlags);
    writeReg('FLAGS', nextFlags);
    setStatusMsg('Restoring built-in clip from firmware...');
  };

  useEffect(() => {
    if (frameScrubRef.current) return;
    if (alignRegs.SRC_FRAME === undefined) return;
    const raw = readSigned32(alignRegs, 'SRC_FRAME', 0) >>> 0;
    const clamped = Math.max(0, Math.min(BUILTIN_FRAME_COUNT - 1, raw));
    frameIdxRef.current = clamped;
    setFrameIdx(clamped);
  }, [alignRegs.SRC_FRAME?.decimal]);

  const emitFrameSeek = (idx, force = false) => {
    const clamped = Math.max(0, Math.min(BUILTIN_FRAME_COUNT - 1, Math.round(idx)));
    frameIdxRef.current = clamped;
    setFrameIdx(clamped);
    const now = Date.now();
    if (force || now - lastFrameEmitRef.current >= 40) {
      lastFrameEmitRef.current = now;
      writeReg('SRC_FRAME', clamped);
    }
  };

  const handleResetMesh = () => {
    const id = makeIdentityMesh();
    setMesh(id);
    writeAllMesh(id);
    setStatusMsg('9x9 mesh reset to identity');
  };

  const btnBase = {
    padding: '3px 7px',
    fontSize: '10px',
    fontWeight: 600,
    borderRadius: '4px',
    cursor: 'pointer',
    border: '1px solid #334155',
    backgroundColor: '#1e293b',
    color: '#e2e8f0',
    whiteSpace: 'nowrap'
  };

  return React.createElement('div', {
    style: {
      width: '100%', height: '100%',
      backgroundColor: '#0b0f19', color: '#f8fafc',
      display: 'flex', flexDirection: 'column',
      fontFamily: 'Inter, sans-serif', overflow: 'hidden'
    }
  },
    React.createElement('div', {
      style: {
        padding: '6px 10px', backgroundColor: '#0f172a',
        borderBottom: '1px solid #1e293b',
        display: 'flex', alignItems: 'center', justifyContent: 'space-between', gap: '8px', flexWrap: 'wrap'
      }
    },
      React.createElement('div', { style: { display: 'flex', alignItems: 'center', gap: '5px', flexWrap: 'wrap' } },
        React.createElement('span', { style: { fontWeight: 700, fontSize: '12px', color: '#38bdf8', marginRight: '4px' } },
          '9x9 Mesh Editor'
        ),
        React.createElement('button', {
          type: 'button',
          onClick: handleAutoDetect,
          style: { ...btnBase, border: '1px solid #0284c7', backgroundColor: '#0c4a6e', color: '#e0f2fe' }
        }, 'Auto-Detect'),
        React.createElement('button', {
          type: 'button',
          onClick: () => {
            const next = flags ^ FLAG_MESH_EN;
            setFlags(next);
            writeReg('FLAGS', next);
          },
          style: {
            ...btnBase,
            border: '1px solid ' + (meshOn ? '#0284c7' : '#334155'),
            backgroundColor: meshOn ? '#0369a1' : '#1e293b'
          }
        }, meshOn ? 'Mesh: ON' : 'Mesh: OFF'),
        React.createElement('button', { type: 'button', onClick: handleResetMesh, style: btnBase }, 'Reset Mesh'),
        React.createElement('label', {
          title: 'Load still image (.png/.jpg/.bmp) or video (.mp4/.webm/.mov) — aspect-ratio Fit (letterbox)',
          style: { ...btnBase, display: 'inline-block' }
        },
          'Load Media',
          React.createElement('input', { type: 'file', accept: 'image/*,video/*', onChange: handleLoadImage, style: { display: 'none' } })
        ),
        extSrcOn ? React.createElement('button', {
          type: 'button',
          onClick: handleRestoreBuiltin,
          title: 'Switch back from uploaded image to built-in checkerboard',
          style: { ...btnBase, border: '1px solid #d97706', backgroundColor: '#78350f', color: '#fef3c7' }
        }, 'Built-in') : null,
        React.createElement('button', {
          type: 'button',
          onClick: () => {
            const next = flags ^ FLAG_BYPASS;
            setFlags(next);
            writeReg('FLAGS', next);
          },
          title: 'Temporarily turn OFF all RTL filters & mesh without losing settings',
          style: {
            ...btnBase,
            border: '1px solid ' + (bypassOn ? '#f59e0b' : '#0284c7'),
            backgroundColor: bypassOn ? '#b45309' : '#0369a1',
            color: bypassOn ? '#fef3c7' : '#f8fafc'
          }
        }, bypassOn ? 'Original (Bypass)' : 'Filters: ON')
      ),
      React.createElement('div', {
        style: { display: 'flex', alignItems: 'center', gap: '5px', marginLeft: 'auto' }
      },
        React.createElement('span', { style: { fontSize: '11px', color: '#94a3b8' } }, '−'),
        React.createElement('input', {
          type: 'range',
          min: 50,
          max: 400,
          step: 25,
          value: zoom,
          'aria-label': 'Mesh zoom slider',
          onChange: (e) => setZoom(Number(e.target.value)),
          style: { width: '72px', accentColor: '#38bdf8', cursor: 'pointer', margin: 0 }
        }),
        React.createElement('span', { style: { fontSize: '11px', color: '#94a3b8' } }, '+'),
        React.createElement('span', {
          style: { fontSize: '11px', fontFamily: 'monospace', color: '#e2e8f0', minWidth: '36px', textAlign: 'right' }
        }, `${zoom}%`),
        React.createElement('button', {
          type: 'button',
          onClick: () => setZoom(100),
          title: 'Fit full image to pane',
          style: { ...btnBase, padding: '2px 6px' }
        }, 'Fit')
      )
    ),
    bypassOn ? React.createElement('div', {
      style: {
        padding: '3px 10px', fontSize: '10px', fontWeight: 600,
        backgroundColor: '#451a03', color: '#fde68a', borderBottom: '1px solid #92400e'
      }
    }, 'Bypass Active — All filters & 9x9 mesh temporarily OFF (values preserved)') : null,
    React.createElement('div', {
      ref: viewportRef,
      onWheel: (e) => {
        if (!e.ctrlKey && !e.metaKey) return;
        e.preventDefault();
        setZoom((z) => Math.max(50, Math.min(400, z + (e.deltaY < 0 ? 25 : -25))));
      },
      style: {
        flex: 1, minHeight: 0, overflow: 'auto',
        display: 'flex',
        alignItems: zoom <= 100 ? 'center' : 'flex-start',
        justifyContent: zoom <= 100 ? 'center' : 'flex-start',
        padding: '8px',
        backgroundColor: '#020617',
        boxSizing: 'border-box'
      }
    },
      React.createElement('canvas', {
        ref: canvasRef,
        onPointerDown: handlePointerDown,
        onPointerMove: handlePointerMove,
        onPointerUp: handlePointerUp,
        onPointerLeave: () => { if (!dragRef.current.active) setHoverIdx(-1); },
        style: {
          width: `${displayPx}px`,
          height: `${displayPx}px`,
          flexShrink: 0,
          borderRadius: '4px',
          border: '1px solid #334155',
          cursor: !meshOn ? 'default' : (dragRef.current.active ? 'grabbing' : (hoverIdx >= 0 ? 'grab' : 'crosshair')),
          touchAction: 'none'
        }
      })
    ),
    // Full-width bottom-edge frame/time slider: shown whenever current source is video (built-in or external), hidden for still images
    (!extSrcOn || extVideoState.active) ? React.createElement('div', {
      style: {
        padding: '5px 10px',
        backgroundColor: '#0f172a',
        borderTop: '1px solid #1e293b',
        display: 'flex',
        alignItems: 'center',
        gap: '8px'
      }
    },
      React.createElement('span', {
        style: {
          fontSize: '10px', fontFamily: 'monospace', fontWeight: 600,
          color: videoModeOn ? '#64748b' : '#38bdf8',
          minWidth: extVideoState.active ? '84px' : '58px',
          whiteSpace: 'nowrap'
        }
      }, extVideoState.active
        ? `${extVideoState.time.toFixed(1)}s / ${extVideoState.duration.toFixed(1)}s`
        : `${String(frameIdx).padStart(2, '0')} / ${BUILTIN_FRAME_COUNT - 1}`),
      extVideoState.active
        ? React.createElement('input', {
            type: 'range',
            min: 0,
            max: Math.max(0.05, extVideoState.duration),
            step: 0.05,
            value: Math.min(extVideoState.time, extVideoState.duration),
            disabled: videoModeOn,
            'aria-label': 'Video frame slider',
            title: videoModeOn
              ? 'Turn GPIO B6 OFF to scrub video'
              : `Scrub ${extVideoState.name || 'video'} (aspect-ratio Fit)`,
            onPointerDown: () => { extVideoScrubRef.current = true; },
            onChange: (e) => {
              const t = Number(e.target.value);
              extVideoTimeRef.current = t;
              setExtVideoState((s) => ({ ...s, time: t }));
              if (!extVideoScrubRef.current) seekAndUploadExtVideo(t, extVideoState.name);
            },
            onPointerUp: (e) => {
              extVideoScrubRef.current = false;
              seekAndUploadExtVideo(Number(e.currentTarget.value), extVideoState.name);
            },
            onKeyUp: (e) => {
              extVideoScrubRef.current = false;
              seekAndUploadExtVideo(Number(e.currentTarget.value), extVideoState.name);
            },
            style: {
              flex: 1,
              minWidth: 0,
              accentColor: '#38bdf8',
              cursor: videoModeOn ? 'not-allowed' : 'pointer',
              opacity: videoModeOn ? 0.5 : 1,
              margin: 0
            }
          })
        : React.createElement('input', {
            type: 'range',
            min: 0,
            max: BUILTIN_FRAME_COUNT - 1,
            step: 1,
            value: frameIdx,
            disabled: videoModeOn,
            'aria-label': 'Video frame slider',
            title: videoModeOn
              ? 'Turn GPIO B6 OFF to scrub frames'
              : 'Select frame from built-in video (0..15: checkerboard, 16..63: drive)',
            onPointerDown: () => { frameScrubRef.current = true; },
            onChange: (e) => {
              frameScrubRef.current = true;
              emitFrameSeek(Number(e.target.value), false);
            },
            onPointerUp: (e) => {
              frameScrubRef.current = false;
              emitFrameSeek(Number(e.currentTarget.value), true);
            },
            onKeyUp: (e) => {
              frameScrubRef.current = false;
              emitFrameSeek(Number(e.currentTarget.value), true);
            },
            onBlur: () => {
              if (frameScrubRef.current) {
                frameScrubRef.current = false;
                emitFrameSeek(frameIdxRef.current, true);
              }
            },
            style: {
              flex: 1,
              minWidth: 0,
              accentColor: '#38bdf8',
              cursor: videoModeOn ? 'not-allowed' : 'pointer',
              opacity: videoModeOn ? 0.5 : 1,
              margin: 0
            }
          })
    ) : null,
    React.createElement('div', {
      style: {
        padding: '4px 10px', fontSize: '10px', color: '#94a3b8', fontFamily: 'monospace',
        backgroundColor: '#0f172a', borderTop: '1px solid #1e293b',
        display: 'flex', justifyContent: 'space-between', alignItems: 'center'
      }
    },
      React.createElement('span', {
        title: statusMsg,
        style: { overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap', minWidth: 0, flex: 1, marginRight: '8px' }
      }, statusMsg),
      React.createElement('span', { style: { color: '#64748b', flexShrink: 0 } }, `${displayPx}x${displayPx}px`)
    )
  );
}
