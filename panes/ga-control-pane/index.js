// @intent:responsibility GridAligner-FBB Studio DPPA pane (256x256 calibration canvas, 9x9 interactive mesh drag, checkerboard auto-detect, non-destructive Bypass, and RTL filter controls)
export const minApiVersion = 1;

const Q16 = 65536;
const Q12 = 4096;
const IMG_W = 256;
const IMG_H = 256;
const MESH_N = 9;
const CELL_PX = 32; // 256 / 8 cells
const NORM_PER_PX = 8; // Q1.10 normalized units per pixel at 256x256 (1024 / 128)
const MAX_DISP_Q10 = 1024;

const FLAG_BILINEAR = 1;
const FLAG_XOR_GUIDE = 2;
const FLAG_BYPASS = 4;
const FLAG_MESH_EN = 8;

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

// Draw default 256x256 calibration checkerboard matching main.c generate_checker_grid_image()
function drawDefaultCalibrationImage(ctx) {
  const img = ctx.createImageData(IMG_W, IMG_H);
  const data = img.data;
  for (let y = 0; y < IMG_H; y++) {
    for (let x = 0; x < IMG_W; x++) {
      const checker = (((x >> 5) + (y >> 5)) & 1) !== 0;
      let r = checker ? 205 : 38;
      let g = checker ? 215 : 52;
      let b = checker ? 225 : 72;
      if (x < 4 || x >= IMG_W - 4 || y < 4 || y >= IMG_H - 4) {
        r = 35; g = 175; b = 235;
      }
      const dx = x - 128;
      const dy = y - 128;
      const d2 = dx * dx + dy * dy;
      if (d2 >= 1800 && d2 <= 2600) {
        r = 240; g = 140; b = 50;
      }
      const idx = (y * IMG_W + x) * 4;
      data[idx] = r;
      data[idx + 1] = g;
      data[idx + 2] = b;
      data[idx + 3] = 255;
    }
  }
  ctx.putImageData(img, 0, 0);
}

// Pure-JS saddle-corner checkerboard detector around expected 7x7 inner intersections
function detectCheckerboardMesh(srcCanvas) {
  const ctx = srcCanvas.getContext('2d', { willReadFrequently: true });
  const img = ctx.getImageData(0, 0, IMG_W, IMG_H);
  const rgba = img.data;
  const gray = new Float32Array(IMG_W * IMG_H);
  for (let i = 0; i < IMG_W * IMG_H; i++) {
    const p = i * 4;
    gray[i] = 0.299 * rgba[p] + 0.587 * rgba[p + 1] + 0.114 * rgba[p + 2];
  }

  // Diagonal saddle response: |TL + BR - TR - BL| strongly peaks at checkerboard corners
  const r = 4;
  const mesh = makeIdentityMesh();
  let detected = 0;

  for (let gy = 1; gy <= MESH_N - 2; gy++) {
    for (let gx = 1; gx <= MESH_N - 2; gx++) {
      const ex = gx * CELL_PX;
      const ey = gy * CELL_PX;
      let bestScore = 0;
      const win = 10;
      const cands = [];
      for (let sy = Math.max(r + 1, ey - win); sy <= Math.min(IMG_H - r - 2, ey + win); sy++) {
        for (let sx = Math.max(r + 1, ex - win); sx <= Math.min(IMG_W - r - 2, ex + win); sx++) {
          const tl = gray[(sy - r) * IMG_W + (sx - r)];
          const tr = gray[(sy - r) * IMG_W + (sx + r)];
          const bl = gray[(sy + r) * IMG_W + (sx - r)];
          const br = gray[(sy + r) * IMG_W + (sx + r)];
          const score = Math.abs((tl + br) - (tr + bl));
          if (score > bestScore) bestScore = score;
          if (score >= 120) cands.push([sx, sy, score]);
        }
      }
      if (bestScore >= 120 && cands.length > 0) {
        // Centroid of peak saddle plateau for sub-pixel accuracy on sharp & soft edges
        const cut = bestScore * 0.9;
        let sumW = 0, sumX = 0, sumY = 0;
        for (let k = 0; k < cands.length; k++) {
          const [sx, sy, sc] = cands[k];
          if (sc >= cut) { sumW += sc; sumX += sx * sc; sumY += sy * sc; }
        }
        const bestX = sumX / sumW;
        const bestY = sumY / sumW;
        // Compensate discrete pixel grid center (+0.5 shift when checker transitions between integer x-1 and x)
        const dxPx = bestX - (ex - 0.5);
        const dyPx = bestY - (ey - 0.5);
        mesh[gy * MESH_N + gx] = {
          dx: Math.max(-MAX_DISP_Q10, Math.min(MAX_DISP_Q10, Math.round(dxPx * NORM_PER_PX))),
          dy: Math.max(-MAX_DISP_Q10, Math.min(MAX_DISP_Q10, Math.round(dyPx * NORM_PER_PX)))
        };
        detected++;
      }
    }
  }

  // Smoothly extrapolate outer border ring from nearest inner neighbors
  for (let gx = 1; gx <= MESH_N - 2; gx++) {
    mesh[0 * MESH_N + gx] = { ...mesh[1 * MESH_N + gx] };
    mesh[(MESH_N - 1) * MESH_N + gx] = { ...mesh[(MESH_N - 2) * MESH_N + gx] };
  }
  for (let gy = 0; gy < MESH_N; gy++) {
    mesh[gy * MESH_N + 0] = { ...mesh[gy * MESH_N + 1] };
    mesh[gy * MESH_N + (MESH_N - 1)] = { ...mesh[gy * MESH_N + (MESH_N - 2)] };
  }

  return { mesh, detected, total: 49 };
}

export default function GridAlignerControlPane() {
  const React = window.React || window.FBB?.React;
  const { useState, useEffect, useRef } = window.FBB?.hooks || React;
  const dashboard = window.FBB?.useDashboard ? window.FBB.useDashboard() : null;
  const socket = dashboard?.socket;
  const regsCtx = window.FBB?.useRegisters ? window.FBB.useRegisters() : null;
  const rawRegs = regsCtx?.effectiveRegisters || regsCtx?.registers || dashboard?.registers || [];

  const alignRegs = {};
  if (Array.isArray(rawRegs)) {
    for (const r of rawRegs) {
      if (r && r.deviceName === 'align_ctrl0' && r.name) {
        alignRegs[r.name] = r;
      }
    }
  } else if (rawRegs && typeof rawRegs === 'object' && rawRegs.align_ctrl0) {
    Object.assign(alignRegs, rawRegs.align_ctrl0);
  }

  const [k1, setK1] = useState(0);
  const [k2, setK2] = useState(0);
  const [k3, setK3] = useState(0);
  const [ksX, setKsX] = useState(0);
  const [ksY, setKsY] = useState(0);
  const [rot, setRot] = useState(0);
  const [flags, setFlags] = useState(FLAG_BILINEAR | FLAG_MESH_EN);
  const [offR, setOffR] = useState(0);
  const [offG, setOffG] = useState(0);
  const [offB, setOffB] = useState(0);
  const [sharp, setSharp] = useState(0);
  const [mosaic, setMosaic] = useState(0);
  const [mesh, setMesh] = useState(makeIdentityMesh);
  const [statusMsg, setStatusMsg] = useState('Drag any 9x9 node to adjust local warp');
  const [hoverIdx, setHoverIdx] = useState(-1);

  const canvasRef = useRef(null);
  const bgCanvasRef = useRef(null);
  const dragRef = useRef({ active: false, idx: -1 });
  const lastEmitRef = useRef(0);
  const meshRef = useRef(mesh);
  meshRef.current = mesh;

  // Build offscreen background image canvas once
  useEffect(() => {
    if (!bgCanvasRef.current) {
      const c = document.createElement('canvas');
      c.width = IMG_W;
      c.height = IMG_H;
      drawDefaultCalibrationImage(c.getContext('2d'));
      bgCanvasRef.current = c;
    }
  }, []);

  // Build a deterministic sync signature for all 81 mesh words
  let meshSig = '';
  for (let i = 0; i < MESH_N * MESH_N; i++) {
    const gy = Math.floor(i / MESH_N);
    const gx = i % MESH_N;
    meshSig += `${readSigned32(alignRegs, meshRegName(gy, gx), 0) >>> 0},`;
  }

  // Synchronize sliders & 9x9 mesh from backend SHM (Single Source of Truth on reload & Time-Travel)
  useEffect(() => {
    if (!alignRegs || Object.keys(alignRegs).length === 0) return;
    setK1(Number((readSigned32(alignRegs, 'K1_Q16', 0) / Q16).toFixed(4)));
    setK2(Number((readSigned32(alignRegs, 'K2_Q16', 0) / Q16).toFixed(4)));
    setK3(Number((readSigned32(alignRegs, 'K3_Q16', 0) / Q16).toFixed(4)));
    setKsX(Number((readSigned32(alignRegs, 'KS_X_Q12', 0) / Q12).toFixed(3)));
    setKsY(Number((readSigned32(alignRegs, 'KS_Y_Q12', 0) / Q12).toFixed(3)));
    setRot(readSigned32(alignRegs, 'ROT_DEG', 0));
    setFlags(readSigned32(alignRegs, 'FLAGS', FLAG_BILINEAR | FLAG_MESH_EN) >>> 0);
    setOffR(readSigned32(alignRegs, 'OFFSET_R', 0));
    setOffG(readSigned32(alignRegs, 'OFFSET_G', 0));
    setOffB(readSigned32(alignRegs, 'OFFSET_B', 0));
    setSharp(readSigned32(alignRegs, 'SHARPNESS', 0));
    setMosaic(readSigned32(alignRegs, 'MOSAIC', 0) >>> 0);

    if (!dragRef.current.active) {
      const nextMesh = makeIdentityMesh();
      for (let gy = 0; gy < MESH_N; gy++) {
        for (let gx = 0; gx < MESH_N; gx++) {
          nextMesh[gy * MESH_N + gx] = unpackMeshPt(readSigned32(alignRegs, meshRegName(gy, gx), 0));
        }
      }
      setMesh(nextMesh);
    }
  }, [
    alignRegs.K1_Q16?.decimal,
    alignRegs.K2_Q16?.decimal,
    alignRegs.K3_Q16?.decimal,
    alignRegs.KS_X_Q12?.decimal,
    alignRegs.KS_Y_Q12?.decimal,
    alignRegs.ROT_DEG?.decimal,
    alignRegs.FLAGS?.decimal,
    alignRegs.OFFSET_R?.decimal,
    alignRegs.OFFSET_G?.decimal,
    alignRegs.OFFSET_B?.decimal,
    alignRegs.SHARPNESS?.decimal,
    alignRegs.MOSAIC?.decimal,
    meshSig
  ]);

  const writeRegs = (regObj) => {
    if (!socket || !socket.emit) return;
    socket.emit('mmio:write', {
      deviceName: 'align_ctrl0',
      registers: regObj
    });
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

  // Draw calibration background + 9x9 interactive mesh overlay
  useEffect(() => {
    const canvas = canvasRef.current;
    if (!canvas) return;
    const ctx = canvas.getContext('2d');
    if (!bgCanvasRef.current) {
      const c = document.createElement('canvas');
      c.width = IMG_W;
      c.height = IMG_H;
      drawDefaultCalibrationImage(c.getContext('2d'));
      bgCanvasRef.current = c;
    }

    ctx.clearRect(0, 0, IMG_W, IMG_H);
    ctx.drawImage(bgCanvasRef.current, 0, 0);

    const meshOn = (flags & FLAG_MESH_EN) !== 0;
    const bypassOn = (flags & FLAG_BYPASS) !== 0;

    // Slight dim when bypass active so mode is visually unmistakable
    if (bypassOn) {
      ctx.fillStyle = 'rgba(15, 23, 42, 0.25)';
      ctx.fillRect(0, 0, IMG_W, IMG_H);
    }

    const ptCanvas = (gy, gx) => {
      const baseX = Math.min(IMG_W - 1, gx * CELL_PX);
      const baseY = Math.min(IMG_H - 1, gy * CELL_PX);
      const pt = mesh[gy * MESH_N + gx] || { dx: 0, dy: 0 };
      // Handle displayed at intuitive destination (inverse lookup: -dx shifts output right)
      return {
        x: Math.max(2, Math.min(IMG_W - 2, baseX - pt.dx / NORM_PER_PX)),
        y: Math.max(2, Math.min(IMG_H - 2, baseY - pt.dy / NORM_PER_PX)),
        baseX,
        baseY,
        moved: pt.dx !== 0 || pt.dy !== 0
      };
    };

    ctx.save();
    ctx.lineWidth = meshOn ? 1 : 0.75;
    ctx.strokeStyle = meshOn ? 'rgba(56, 189, 248, 0.85)' : 'rgba(148, 163, 184, 0.45)';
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

    // Draw control handles
    for (let gy = 0; gy < MESH_N; gy++) {
      for (let gx = 0; gx < MESH_N; gx++) {
        const idx = gy * MESH_N + gx;
        const p = ptCanvas(gy, gx);
        if (p.moved) {
          ctx.beginPath();
          ctx.strokeStyle = 'rgba(251, 146, 60, 0.7)';
          ctx.moveTo(p.baseX, p.baseY);
          ctx.lineTo(p.x, p.y);
          ctx.stroke();
        }
        const isActive = idx === hoverIdx || (dragRef.current.active && idx === dragRef.current.idx);
        ctx.beginPath();
        ctx.arc(p.x, p.y, isActive ? 5 : 3.2, 0, Math.PI * 2);
        ctx.fillStyle = isActive ? '#fbbf24' : (p.moved ? '#f97316' : (meshOn ? '#38bdf8' : '#64748b'));
        ctx.fill();
        ctx.strokeStyle = '#0f172a';
        ctx.lineWidth = 1;
        ctx.stroke();
      }
    }
    ctx.restore();
  }, [mesh, flags, hoverIdx]);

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
        const pt = meshRef.current[idx] || { dx: 0, dy: 0 };
        const px = Math.min(IMG_W - 1, gx * CELL_PX) - pt.dx / NORM_PER_PX;
        const py = Math.min(IMG_H - 1, gy * CELL_PX) - pt.dy / NORM_PER_PX;
        const d2 = (cx - px) * (cx - px) + (cy - py) * (cy - py);
        if (d2 < bestD2) {
          bestD2 = d2;
          best = idx;
        }
      }
    }
    return best;
  };

  const handlePointerDown = (e) => {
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
    const dxQ10 = Math.max(-MAX_DISP_Q10, Math.min(MAX_DISP_Q10, Math.round((baseX - x) * NORM_PER_PX)));
    const dyQ10 = Math.max(-MAX_DISP_Q10, Math.min(MAX_DISP_Q10, Math.round((baseY - y) * NORM_PER_PX)));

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
    if (!bgCanvasRef.current) return;
    const res = detectCheckerboardMesh(bgCanvasRef.current);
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
    setStatusMsg(`Auto-Detect: ${res.detected}/${res.total} inner corners snapped`);
  };

  const handleLoadImage = (e) => {
    const file = e.target.files && e.target.files[0];
    if (!file || !bgCanvasRef.current) return;
    const url = URL.createObjectURL(file);
    const img = new Image();
    img.onload = () => {
      const ctx = bgCanvasRef.current.getContext('2d');
      ctx.drawImage(img, 0, 0, IMG_W, IMG_H);
      URL.revokeObjectURL(url);
      setMesh((m) => m.slice());
      setStatusMsg(`Loaded ${file.name} (256x256 guide)`);
    };
    img.src = url;
  };

  const handleResetMesh = () => {
    const id = makeIdentityMesh();
    setMesh(id);
    writeAllMesh(id);
    setStatusMsg('9x9 mesh reset to identity');
  };

  const handleResetAll = () => {
    const id = makeIdentityMesh();
    const defFlags = FLAG_BILINEAR | FLAG_MESH_EN;
    setK1(0); setK2(0); setK3(0); setKsX(0); setKsY(0); setRot(0); setFlags(defFlags);
    setOffR(0); setOffG(0); setOffB(0); setSharp(0); setMosaic(0); setMesh(id);
    const payload = {
      K1_Q16: 0, K2_Q16: 0, K3_Q16: 0,
      KS_X_Q12: 0, KS_Y_Q12: 0, ROT_DEG: 0,
      FLAGS: defFlags,
      OFFSET_R: 0, OFFSET_G: 0, OFFSET_B: 0,
      SHARPNESS: 0, MOSAIC: 0
    };
    for (let gy = 0; gy < MESH_N; gy++) {
      for (let gx = 0; gx < MESH_N; gx++) {
        payload[meshRegName(gy, gx)] = 0;
      }
    }
    writeRegs(payload);
    setStatusMsg('All RTL filters & 9x9 mesh reset');
  };

  const renderSlider = (label, value, min, max, step, unit, onChange, displayDigits = 4) => (
    React.createElement('div', {
      style: {
        backgroundColor: '#0f172a',
        padding: '4px 8px',
        borderRadius: '4px',
        border: '1px solid #334155',
        display: 'flex',
        flexDirection: 'column',
        gap: '2px'
      }
    },
      React.createElement('div', {
        style: { display: 'flex', justifyContent: 'space-between', fontSize: '10px', color: '#cbd5e1' }
      },
        React.createElement('span', null, label),
        React.createElement('span', { style: { fontFamily: 'monospace', color: '#38bdf8', fontWeight: 600 } },
          `${Number(value).toFixed(displayDigits)}${unit}`
        )
      ),
      React.createElement('input', {
        type: 'range',
        min, max, step, value,
        onChange: (e) => onChange(parseFloat(e.target.value)),
        style: { width: '100%', accentColor: '#38bdf8', cursor: 'pointer', margin: 0 }
      })
    )
  );

  const bilinearOn = (flags & FLAG_BILINEAR) !== 0;
  const xorGuideOn = (flags & FLAG_XOR_GUIDE) !== 0;
  const bypassOn = (flags & FLAG_BYPASS) !== 0;
  const meshOn = (flags & FLAG_MESH_EN) !== 0;
  const mosaicLabel = mosaic === 0 ? ' (OFF)' : ` (${1 << mosaic}x${1 << mosaic})`;

  const btnBase = {
    padding: '4px 7px',
    fontSize: '10px',
    fontWeight: 600,
    borderRadius: '4px',
    cursor: 'pointer',
    border: '1px solid #334155',
    backgroundColor: '#1e293b',
    color: '#e2e8f0'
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
        display: 'flex', alignItems: 'center', justifyContent: 'space-between', gap: '6px', flexWrap: 'wrap'
      }
    },
      React.createElement('span', { style: { fontWeight: 700, fontSize: '12px', color: '#38bdf8' } },
        'GridAligner Studio (256x256 / 9x9)'
      ),
      React.createElement('div', { style: { display: 'flex', gap: '4px', alignItems: 'center' } },
        React.createElement('button', {
          type: 'button',
          onClick: () => {
            const next = flags ^ FLAG_BYPASS;
            setFlags(next);
            writeReg('FLAGS', next);
            setStatusMsg((next & FLAG_BYPASS) ? 'Bypass ON — showing raw original (settings preserved)' : 'Bypass OFF — RTL filters & mesh active');
          },
          title: 'Temporarily turn OFF all RTL filters & mesh without losing settings',
          style: {
            ...btnBase,
            border: '1px solid ' + (bypassOn ? '#f59e0b' : '#334155'),
            backgroundColor: bypassOn ? '#b45309' : '#1e293b',
            color: bypassOn ? '#fef3c7' : '#e2e8f0'
          }
        }, bypassOn ? 'Original (Bypass ON)' : 'Bypass: OFF'),
        React.createElement('button', {
          type: 'button',
          onClick: handleResetAll,
          title: 'Reset all GridAligner registers and 9x9 mesh',
          style: btnBase
        }, 'Reset All')
      )
    ),
    bypassOn ? React.createElement('div', {
      style: {
        padding: '4px 10px', fontSize: '10px', fontWeight: 600,
        backgroundColor: '#451a03', color: '#fde68a', borderBottom: '1px solid #92400e'
      }
    }, 'Bypass Active — All filters & 9x9 mesh temporarily OFF (values preserved)') : null,
    React.createElement('div', {
      style: { flex: 1, overflowY: 'auto', padding: '8px', display: 'flex', flexDirection: 'column', gap: '6px' }
    },
      React.createElement('div', {
        style: {
          display: 'flex', flexDirection: 'column', alignItems: 'center', gap: '4px',
          backgroundColor: '#0f172a', border: '1px solid #1e293b', borderRadius: '6px', padding: '6px'
        }
      },
        React.createElement('canvas', {
          ref: canvasRef,
          width: IMG_W,
          height: IMG_H,
          onPointerDown: handlePointerDown,
          onPointerMove: handlePointerMove,
          onPointerUp: handlePointerUp,
          onPointerLeave: () => { if (!dragRef.current.active) setHoverIdx(-1); },
          style: {
            width: '100%', maxWidth: '280px', aspectRatio: '1 / 1',
            borderRadius: '4px', border: '1px solid #334155',
            cursor: dragRef.current.active ? 'grabbing' : (hoverIdx >= 0 ? 'grab' : 'crosshair'),
            touchAction: 'none'
          }
        }),
        React.createElement('div', {
          style: { display: 'flex', gap: '4px', flexWrap: 'wrap', justifyContent: 'center', width: '100%' }
        },
          React.createElement('button', {
            type: 'button',
            onClick: handleAutoDetect,
            style: { ...btnBase, border: '1px solid #0284c7', backgroundColor: '#0c4a6e', color: '#e0f2fe' }
          }, 'Auto-Detect Grid'),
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
          React.createElement('button', {
            type: 'button',
            onClick: handleResetMesh,
            style: btnBase
          }, 'Reset Mesh'),
          React.createElement('label', {
            style: { ...btnBase, display: 'inline-block' }
          },
            'Load Image',
            React.createElement('input', {
              type: 'file', accept: 'image/*', onChange: handleLoadImage,
              style: { display: 'none' }
            })
          )
        ),
        React.createElement('div', {
          style: { fontSize: '10px', color: '#94a3b8', fontFamily: 'monospace', textAlign: 'center' }
        }, statusMsg)
      ),
      React.createElement('div', {
        style: { display: 'grid', gridTemplateColumns: '1fr 1fr', gap: '5px' }
      },
        renderSlider('k1 (2nd Order)', k1, -0.5, 0.5, 0.0001, '', (v) => { setK1(v); writeReg('K1_Q16', Math.round(v * Q16)); }, 4),
        renderSlider('k2 (4th Order)', k2, -0.3, 0.3, 0.0001, '', (v) => { setK2(v); writeReg('K2_Q16', Math.round(v * Q16)); }, 4),
        renderSlider('k3 (6th Order)', k3, -0.2, 0.2, 0.0001, '', (v) => { setK3(v); writeReg('K3_Q16', Math.round(v * Q16)); }, 4),
        renderSlider('Rotation', rot, -180, 180, 1, '°', (v) => { setRot(v); writeReg('ROT_DEG', Math.round(v)); }, 0),
        renderSlider('Keystone X', ksX, -0.6, 0.6, 0.005, '', (v) => { setKsX(v); writeReg('KS_X_Q12', Math.round(v * Q12)); }, 3),
        renderSlider('Keystone Y', ksY, -0.6, 0.6, 0.005, '', (v) => { setKsY(v); writeReg('KS_Y_Q12', Math.round(v * Q12)); }, 3),
        renderSlider('RGB Offset R', offR, -128, 127, 1, '', (v) => { setOffR(v); writeReg('OFFSET_R', Math.round(v)); }, 0),
        renderSlider('RGB Offset G', offG, -128, 127, 1, '', (v) => { setOffG(v); writeReg('OFFSET_G', Math.round(v)); }, 0),
        renderSlider('RGB Offset B', offB, -128, 127, 1, '', (v) => { setOffB(v); writeReg('OFFSET_B', Math.round(v)); }, 0),
        renderSlider('Sharpness', sharp, -16, 48, 1, '', (v) => { setSharp(v); writeReg('SHARPNESS', Math.round(v)); }, 0)
      ),
      renderSlider('Mosaic', mosaic, 0, 4, 1, mosaicLabel, (v) => { setMosaic(v); writeReg('MOSAIC', Math.round(v)); }, 0),
      React.createElement('div', { style: { display: 'flex', gap: '6px' } },
        React.createElement('button', {
          type: 'button',
          onClick: () => {
            const next = flags ^ FLAG_BILINEAR;
            setFlags(next);
            writeReg('FLAGS', next);
          },
          title: mosaic > 0 ? 'Bilinear interpolation is automatically bypassed in RTL while Mosaic > 0' : 'Toggle bilinear interpolation in RTL',
          style: {
            ...btnBase, flex: 1, padding: '6px 8px',
            opacity: mosaic > 0 ? 0.65 : 1,
            border: '1px solid ' + (mosaic > 0 ? '#475569' : (bilinearOn ? '#0284c7' : '#334155')),
            backgroundColor: mosaic > 0 ? '#1e293b' : (bilinearOn ? '#0369a1' : '#1e293b')
          }
        }, mosaic > 0 ? 'Bilinear: Bypass (Mosaic)' : (bilinearOn ? 'Bilinear: ON' : 'Bilinear: OFF')),
        React.createElement('button', {
          type: 'button',
          onClick: () => {
            const next = flags ^ FLAG_XOR_GUIDE;
            setFlags(next);
            writeReg('FLAGS', next);
          },
          style: {
            ...btnBase, flex: 1, padding: '6px 8px',
            border: '1px solid ' + (xorGuideOn ? '#d97706' : '#334155'),
            backgroundColor: xorGuideOn ? '#b45309' : '#1e293b'
          }
        }, xorGuideOn ? 'XOR Guide: ON' : 'XOR Guide: OFF')
      )
    )
  );
}
