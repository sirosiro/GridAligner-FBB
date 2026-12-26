// @intent:responsibility GridAligner-FBB DPPA control pane (k1/k2/k3 Q1.16, keystone, rotation, RGB, sharpness, mosaic, bilinear, XOR guide)
export const minApiVersion = 1;

const Q16 = 65536;
const Q12 = 4096;

function readSigned32(regMap, name, fallback = 0) {
  const entry = regMap && regMap[name];
  if (!entry) return fallback;
  const raw = typeof entry.decimal === 'number' ? entry.decimal : parseInt(entry.value || '0', 16);
  if (Number.isNaN(raw)) return fallback;
  return raw | 0; // signed int32
}

export default function GridAlignerControlPane() {
  const React = window.React || window.FBB?.React;
  const { useState, useEffect } = window.FBB?.hooks || React;
  const dashboard = window.FBB?.useDashboard ? window.FBB.useDashboard() : null;
  const socket = dashboard?.socket;
  const regsCtx = window.FBB?.useRegisters ? window.FBB.useRegisters() : null;
  const rawRegs = regsCtx?.effectiveRegisters || regsCtx?.registers || dashboard?.registers || [];

  // Build flat register lookup for align_ctrl0 (supports array from useRegisters)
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
  const [flags, setFlags] = useState(1);
  const [offR, setOffR] = useState(0);
  const [offG, setOffG] = useState(0);
  const [offB, setOffB] = useState(0);
  const [sharp, setSharp] = useState(0);
  const [mosaic, setMosaic] = useState(0);

  // Keep UI synchronized with backend SHM registers (Single Source of Truth on reload & Time-Travel)
  useEffect(() => {
    if (!alignRegs || Object.keys(alignRegs).length === 0) return;
    setK1(Number((readSigned32(alignRegs, 'K1_Q16', 0) / Q16).toFixed(4)));
    setK2(Number((readSigned32(alignRegs, 'K2_Q16', 0) / Q16).toFixed(4)));
    setK3(Number((readSigned32(alignRegs, 'K3_Q16', 0) / Q16).toFixed(4)));
    setKsX(Number((readSigned32(alignRegs, 'KS_X_Q12', 0) / Q12).toFixed(3)));
    setKsY(Number((readSigned32(alignRegs, 'KS_Y_Q12', 0) / Q12).toFixed(3)));
    setRot(readSigned32(alignRegs, 'ROT_DEG', 0));
    setFlags(readSigned32(alignRegs, 'FLAGS', 1) >>> 0);
    setOffR(readSigned32(alignRegs, 'OFFSET_R', 0));
    setOffG(readSigned32(alignRegs, 'OFFSET_G', 0));
    setOffB(readSigned32(alignRegs, 'OFFSET_B', 0));
    setSharp(readSigned32(alignRegs, 'SHARPNESS', 0));
    setMosaic(readSigned32(alignRegs, 'MOSAIC', 0) >>> 0);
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
    alignRegs.MOSAIC?.decimal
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

  const handleReset = () => {
    setK1(0); setK2(0); setK3(0); setKsX(0); setKsY(0); setRot(0); setFlags(1);
    setOffR(0); setOffG(0); setOffB(0); setSharp(0); setMosaic(0);
    writeRegs({
      K1_Q16: 0,
      K2_Q16: 0,
      K3_Q16: 0,
      KS_X_Q12: 0,
      KS_Y_Q12: 0,
      ROT_DEG: 0,
      FLAGS: 1,
      OFFSET_R: 0,
      OFFSET_G: 0,
      OFFSET_B: 0,
      SHARPNESS: 0,
      MOSAIC: 0
    });
  };

  const renderSlider = (label, value, min, max, step, unit, onChange, displayDigits = 4) => (
    React.createElement('div', {
      style: {
        backgroundColor: '#0f172a',
        padding: '6px 10px',
        borderRadius: '5px',
        border: '1px solid #334155',
        display: 'flex',
        flexDirection: 'column',
        gap: '3px'
      }
    },
      React.createElement('div', {
        style: { display: 'flex', justifyContent: 'space-between', fontSize: '11px', color: '#cbd5e1' }
      },
        React.createElement('span', null, label),
        React.createElement('span', { style: { fontFamily: 'monospace', color: '#38bdf8', fontWeight: 600 } },
          `${Number(value).toFixed(displayDigits)}${unit}`
        )
      ),
      React.createElement('input', {
        type: 'range',
        min,
        max,
        step,
        value,
        onChange: (e) => onChange(parseFloat(e.target.value)),
        style: { width: '100%', accentColor: '#38bdf8', cursor: 'pointer' }
      })
    )
  );

  const bilinearOn = (flags & 1) !== 0;
  const xorGuideOn = (flags & 2) !== 0;
  const mosaicLabel = mosaic === 0 ? ' (OFF)' : ` (${1 << mosaic}x${1 << mosaic})`;

  return React.createElement('div', {
    style: {
      width: '100%',
      height: '100%',
      backgroundColor: '#0b0f19',
      color: '#f8fafc',
      display: 'flex',
      flexDirection: 'column',
      fontFamily: 'Inter, sans-serif',
      overflow: 'hidden'
    }
  },
    React.createElement('div', {
      style: {
        padding: '8px 12px',
        backgroundColor: '#0f172a',
        borderBottom: '1px solid #1e293b',
        display: 'flex',
        alignItems: 'center',
        justifyContent: 'space-between'
      }
    },
      React.createElement('span', { style: { fontWeight: 700, fontSize: '12px', color: '#38bdf8' } },
        'GridAligner RTL Controls'
      ),
      React.createElement('button', {
        type: 'button',
        onClick: handleReset,
        title: 'Reset all GridAligner registers',
        style: {
          padding: '3px 8px',
          fontSize: '11px',
          color: '#cbd5e1',
          backgroundColor: '#1e293b',
          border: '1px solid #334155',
          borderRadius: '4px',
          cursor: 'pointer'
        }
      }, 'Reset')
    ),
    React.createElement('div', {
      style: {
        flex: 1,
        overflowY: 'auto',
        padding: '8px 10px',
        display: 'flex',
        flexDirection: 'column',
        gap: '6px'
      }
    },
      renderSlider('k1 (Radial 2nd Order)', k1, -0.5, 0.5, 0.0001, '', (v) => { setK1(v); writeReg('K1_Q16', Math.round(v * Q16)); }, 4),
      renderSlider('k2 (Radial 4th Order)', k2, -0.3, 0.3, 0.0001, '', (v) => { setK2(v); writeReg('K2_Q16', Math.round(v * Q16)); }, 4),
      renderSlider('k3 (Radial 6th Order)', k3, -0.2, 0.2, 0.0001, '', (v) => { setK3(v); writeReg('K3_Q16', Math.round(v * Q16)); }, 4),
      renderSlider('Keystone X', ksX, -0.6, 0.6, 0.005, '', (v) => { setKsX(v); writeReg('KS_X_Q12', Math.round(v * Q12)); }, 3),
      renderSlider('Keystone Y', ksY, -0.6, 0.6, 0.005, '', (v) => { setKsY(v); writeReg('KS_Y_Q12', Math.round(v * Q12)); }, 3),
      renderSlider('Rotation', rot, -180, 180, 1, '°', (v) => { setRot(v); writeReg('ROT_DEG', Math.round(v)); }, 0),
      renderSlider('RGB Offset R', offR, -128, 127, 1, '', (v) => { setOffR(v); writeReg('OFFSET_R', Math.round(v)); }, 0),
      renderSlider('RGB Offset G', offG, -128, 127, 1, '', (v) => { setOffG(v); writeReg('OFFSET_G', Math.round(v)); }, 0),
      renderSlider('RGB Offset B', offB, -128, 127, 1, '', (v) => { setOffB(v); writeReg('OFFSET_B', Math.round(v)); }, 0),
      renderSlider('Sharpness / Blur', sharp, -16, 48, 1, '', (v) => { setSharp(v); writeReg('SHARPNESS', Math.round(v)); }, 0),
      renderSlider('Mosaic', mosaic, 0, 4, 1, mosaicLabel, (v) => { setMosaic(v); writeReg('MOSAIC', Math.round(v)); }, 0),
      React.createElement('div', { style: { display: 'flex', gap: '8px', marginTop: '4px' } },
        React.createElement('button', {
          type: 'button',
          onClick: () => {
            const next = flags ^ 1;
            setFlags(next);
            writeReg('FLAGS', next);
          },
          title: mosaic > 0 ? 'Bilinear interpolation is automatically bypassed in RTL while Mosaic > 0' : 'Toggle bilinear interpolation in RTL',
          style: {
            flex: 1,
            padding: '6px 8px',
            fontSize: '11px',
            fontWeight: 600,
            borderRadius: '5px',
            cursor: 'pointer',
            opacity: mosaic > 0 ? 0.65 : 1,
            border: '1px solid ' + (mosaic > 0 ? '#475569' : (bilinearOn ? '#0284c7' : '#334155')),
            backgroundColor: mosaic > 0 ? '#1e293b' : (bilinearOn ? '#0369a1' : '#1e293b'),
            color: '#f8fafc'
          }
        }, mosaic > 0 ? 'Bilinear: Bypass (Mosaic)' : (bilinearOn ? 'Bilinear: ON' : 'Bilinear: OFF')),
        React.createElement('button', {
          type: 'button',
          onClick: () => {
            const next = flags ^ 2;
            setFlags(next);
            writeReg('FLAGS', next);
          },
          style: {
            flex: 1,
            padding: '6px 8px',
            fontSize: '11px',
            fontWeight: 600,
            borderRadius: '5px',
            cursor: 'pointer',
            border: '1px solid ' + (xorGuideOn ? '#d97706' : '#334155'),
            backgroundColor: xorGuideOn ? '#b45309' : '#1e293b',
            color: '#f8fafc'
          }
        }, xorGuideOn ? 'XOR Guide: ON' : 'XOR Guide: OFF')
      )
    )
  );
}
