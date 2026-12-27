// @intent:responsibility GridAligner-FBB Mesh Editor DPPA pane (responsive full-pane 9x9 mesh drag, top-right F-BB zoom slider, HiDPI rendering, auto-detect, load image, non-destructive Bypass)
export const minApiVersion = 1;

const IMG_W = 256;
const IMG_H = 256;
const MESH_N = 9;
const CELL_PX = 32; // 256 / 8 cells
const NORM_PER_PX = 8; // Q1.10 normalized units per pixel at 256x256
const MAX_DISP_Q10 = 1024;
const CAM_BARREL_K1 = -0.12;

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

function barrelUnmapNorm(sx, sy, k1) {
  const r2s = sx * sx + sy * sy;
  if (r2s < 1e-12 || k1 === 0) return [sx, sy];
  const rs = Math.sqrt(r2s);
  let lo = 0;
  let hi = k1 < 0 ? Math.sqrt(-1 / (3 * k1)) : rs + 0.5;
  let r;
  if (k1 < 0 && rs >= hi * (1 + k1 * hi * hi)) {
    r = hi;
  } else {
    for (let i = 0; i < 24; i++) {
      const mid = 0.5 * (lo + hi);
      if (mid * (1 + k1 * mid * mid) < rs) lo = mid;
      else hi = mid;
    }
    r = 0.5 * (lo + hi);
  }
  const scale = r / rs;
  return [sx * scale, sy * scale];
}

// Draw default 256x256 barrel-distorted camera checkerboard matching main.c generate_checker_grid_image()
function drawDefaultCalibrationImage(ctx) {
  const img = ctx.createImageData(IMG_W, IMG_H);
  const data = img.data;
  for (let y = 0; y < IMG_H; y++) {
    const sy = (y - 128) / 128;
    for (let x = 0; x < IMG_W; x++) {
      const sx = (x - 128) / 128;
      const [ox, oy] = barrelUnmapNorm(sx, sy, CAM_BARREL_K1);
      const ix = Math.floor(ox * 128 + 128.5);
      const iy = Math.floor(oy * 128 + 128.5);

      const checker = (((ix >> 5) + (iy >> 5)) & 1) !== 0;
      let r = checker ? 205 : 38;
      let g = checker ? 215 : 52;
      let b = checker ? 225 : 72;
      if (ix >= 24 && ix <= 231 && iy >= 24 && iy <= 231) {
        if (ix < 29 || ix > 226 || iy < 29 || iy > 226) {
          r = 35; g = 175; b = 235;
        }
      }
      const dx = ix - 128;
      const dy = iy - 128;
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

// Pure-JS saddle-corner checkerboard detector with sub-pixel centroid & linear border extrapolation
function detectCheckerboardMesh(srcCanvas) {
  const ctx = srcCanvas.getContext('2d', { willReadFrequently: true });
  const img = ctx.getImageData(0, 0, IMG_W, IMG_H);
  const rgba = img.data;
  const gray = new Float32Array(IMG_W * IMG_H);
  for (let i = 0; i < IMG_W * IMG_H; i++) {
    const p = i * 4;
    gray[i] = 0.299 * rgba[p] + 0.587 * rgba[p + 1] + 0.114 * rgba[p + 2];
  }

  const r = 4;
  const win = 18;
  const mesh = makeIdentityMesh();
  let detected = 0;

  for (let gy = 1; gy <= MESH_N - 2; gy++) {
    for (let gx = 1; gx <= MESH_N - 2; gx++) {
      const ex = gx * CELL_PX;
      const ey = gy * CELL_PX;
      let bestScore = 0;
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
        const cut = bestScore * 0.9;
        let sumW = 0, sumX = 0, sumY = 0;
        for (let k = 0; k < cands.length; k++) {
          const [sx, sy, sc] = cands[k];
          if (sc >= cut) { sumW += sc; sumX += sx * sc; sumY += sy * sc; }
        }
        const bestX = sumX / sumW;
        const bestY = sumY / sumW;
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

  const clampD = (v) => Math.max(-MAX_DISP_Q10, Math.min(MAX_DISP_Q10, Math.round(v)));
  const extrap = (a, b) => ({ dx: clampD(2 * a.dx - b.dx), dy: clampD(2 * a.dy - b.dy) });
  for (let gx = 1; gx <= MESH_N - 2; gx++) {
    mesh[0 * MESH_N + gx] = extrap(mesh[1 * MESH_N + gx], mesh[2 * MESH_N + gx]);
    mesh[(MESH_N - 1) * MESH_N + gx] = extrap(mesh[(MESH_N - 2) * MESH_N + gx], mesh[(MESH_N - 3) * MESH_N + gx]);
  }
  for (let gy = 0; gy < MESH_N; gy++) {
    mesh[gy * MESH_N + 0] = extrap(mesh[gy * MESH_N + 1], mesh[gy * MESH_N + 2]);
    mesh[gy * MESH_N + (MESH_N - 1)] = extrap(mesh[gy * MESH_N + (MESH_N - 2)], mesh[gy * MESH_N + (MESH_N - 3)]);
  }

  return { mesh, detected, total: 49 };
}

export default function GridAlignerMeshPane() {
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

  const [flags, setFlags] = useState(1 | FLAG_MESH_EN);
  const [mesh, setMesh] = useState(makeIdentityMesh);
  const [zoom, setZoom] = useState(100); // % relative to current pane Fit size (50..400)
  const [fitSize, setFitSize] = useState(280);
  const [hoverIdx, setHoverIdx] = useState(-1);
  const [statusMsg, setStatusMsg] = useState('Drag any 9x9 node to adjust local warp (undock for large view)');

  const viewportRef = useRef(null);
  const canvasRef = useRef(null);
  const bgCanvasRef = useRef(null);
  const dragRef = useRef({ active: false, idx: -1 });
  const lastEmitRef = useRef(0);
  const meshRef = useRef(mesh);
  meshRef.current = mesh;

  // Build offscreen 256x256 calibration image once
  useEffect(() => {
    if (!bgCanvasRef.current) {
      const c = document.createElement('canvas');
      c.width = IMG_W;
      c.height = IMG_H;
      drawDefaultCalibrationImage(c.getContext('2d'));
      bgCanvasRef.current = c;
    }
  }, []);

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
    setFlags(readSigned32(alignRegs, 'FLAGS', 1 | FLAG_MESH_EN) >>> 0);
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

  // Render HiDPI vector-crisp mesh overlay over the 256x256 calibration image
  useEffect(() => {
    const canvas = canvasRef.current;
    if (!canvas) return;
    if (!bgCanvasRef.current) {
      const c = document.createElement('canvas');
      c.width = IMG_W;
      c.height = IMG_H;
      drawDefaultCalibrationImage(c.getContext('2d'));
      bgCanvasRef.current = c;
    }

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

    ctx.imageSmoothingEnabled = false;
    ctx.drawImage(bgCanvasRef.current, 0, 0, backingPx, backingPx);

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
  }, [mesh, flags, hoverIdx, displayPx, meshOn, bypassOn]);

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
      bgCanvasRef.current.getContext('2d').drawImage(img, 0, 0, IMG_W, IMG_H);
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
    // Top Toolbar matching F-BB pane convention: title/actions left, zoom slider right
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
        React.createElement('label', { style: { ...btnBase, display: 'inline-block' } },
          'Load Image',
          React.createElement('input', { type: 'file', accept: 'image/*', onChange: handleLoadImage, style: { display: 'none' } })
        ),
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
      // Top-right Zoom Slider matching GenericPeripheralPane / HDMI Output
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
    // Full-pane responsive viewport (automatically scales when undocked/maximized!)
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
    React.createElement('div', {
      style: {
        padding: '4px 10px', fontSize: '10px', color: '#94a3b8', fontFamily: 'monospace',
        backgroundColor: '#0f172a', borderTop: '1px solid #1e293b',
        display: 'flex', justifyContent: 'space-between', alignItems: 'center'
      }
    },
      React.createElement('span', null, statusMsg),
      React.createElement('span', { style: { color: '#64748b' } }, `${displayPx}x${displayPx}px`)
    )
  );
}
