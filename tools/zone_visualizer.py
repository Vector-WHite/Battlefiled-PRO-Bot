#!/usr/bin/env python3
"""
BF1 Pro Bot — Interactive HTML5 Indoor / Outdoor / Doorway / Roof & Portal Visualizer
Zero external dependencies (Python 3 stdlib only).

Usage:
  python zone_visualizer.py <navdump.bin> <zones.bf1io> [portals.csv] [out.html]
"""
import sys
import os
import struct
import json
import base64
import zlib

def read_navdump(path):
    with open(path, 'rb') as f:
        hdr = f.read(40)
        magic, ver, ox, oz, cs, w, h, layers, obj_n = struct.unpack('<8sIfffIIII', hdr)
        if magic != b'BF1NDMP1':
            raise ValueError(f"Invalid navdump magic: {magic}")
        objs = []
        for _ in range(obj_n):
            x, y, z, team, flags = struct.unpack('<fffII', f.read(20))
            objs.append({'x': round(x, 2), 'y': round(y, 2), 'z': round(z, 2), 'team': team, 'flags': flags})
        nodes = w * h * layers
        # Read node_y, node_flags, walk_mask, climb_mask
        node_y = struct.unpack(f'<{nodes}f', f.read(nodes * 4))
        node_flags = f.read(nodes)
        walk_mask = f.read(nodes)
        climb_mask = f.read(nodes)
    return {
        'origin_x': ox, 'origin_z': oz, 'cell_size': cs,
        'width': w, 'height': h, 'layers': layers,
        'objs': objs, 'node_y': node_y,
        'node_flags': node_flags, 'walk_mask': walk_mask, 'climb_mask': climb_mask
    }

def read_bf1io(path):
    with open(path, 'rb') as f:
        hdr = f.read(40)
        magic, ver, w, h, layers, map_hash, pver, rle_bytes = struct.unpack('<8sIIIIQII', hdr)
        if magic != b'BF1IO01\x00':
            raise ValueError(f"Invalid bf1io magic: {magic}")
        rle = f.read(rle_bytes)
    total = w * h * layers
    zones = bytearray(total)
    pos = 0
    for i in range(0, len(rle), 2):
        run = rle[i] + 1
        val = rle[i + 1]
        zones[pos:pos + run] = bytes([val]) * run
        pos += run
    if pos != total:
        raise ValueError(f"RLE decoded {pos} != {total}")
    return {
        'width': w, 'height': h, 'layers': layers,
        'map_hash': f"{map_hash & 0xffffffff:08x}",
        'portal_version': pver,
        'zones': zones
    }

def read_portals_csv(path):
    portals = []
    if not path or not os.path.exists(path):
        return portals
    with open(path, 'r', encoding='utf-8', errors='ignore') as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith('#'):
                continue
            parts = line.split(',')
            if len(parts) >= 6:
                try:
                    ox, oy, oz, ix, iy, iz = [float(p) for p in parts[:6]]
                    bi = int(parts[6]) if len(parts) >= 7 else 1
                    portals.append({
                        'ox': round(ox, 2), 'oy': round(oy, 2), 'oz': round(oz, 2),
                        'ix': round(ix, 2), 'iy': round(iy, 2), 'iz': round(iz, 2),
                        'bi': bi
                    })
                except ValueError:
                    pass
    return portals

def collapse_2d_cells(nav, zinfo):
    """Project 6-layer 2.5D zones into a compact 2D display grid per (gx, gz):
       priority: DOORWAY (3) > INDOOR (2) > ROOF (4) > OUTDOOR (1) > INVALID (0),
       while also recording whether cell has roof+indoor (multi-story) and normalized elevation."""
    w, h, layers = nav['width'], nav['height'], nav['layers']
    zones = zinfo['zones']
    node_y = nav['node_y']

    # Compute min/max walkable height for subtle terrain shading
    ys = [node_y[i] for i in range(len(zones)) if (zones[i] & 0x0F) != 0]
    min_y = min(ys) if ys else 0.0
    max_y = max(ys) if ys else 1.0
    span_y = max(max_y - min_y, 1.0)

    cell_kind = bytearray(w * h)
    cell_elev = bytearray(w * h)
    cell_flags = bytearray(w * h)
    cell_hazard = bytearray(w * h)

    node_flags = nav['node_flags']
    walk_mask = nav['walk_mask']
    climb_mask = nav['climb_mask']

    stats = {
        'outdoor': 0, 'indoor': 0, 'doorway': 0, 'roof': 0, 'walkable': 0,
        'corner_cut': 0, 'dead_end': 0, 'choke': 0, 'climb': 0, 'wall_adj': 0
    }

    for cell in range(w * h):
        base = cell * layers
        has_out = False
        has_in = False
        has_door = False
        has_roof = False
        flags_acc = 0
        haz_acc = 0
        best_y = min_y
        for l in range(layers):
            nid = base + l
            raw = zones[nid]
            k = raw & 0x0F
            if k == 0:
                continue
            stats['walkable'] += 1
            flags_acc |= (raw & 0xF0)
            y = node_y[nid]
            if y > best_y:
                best_y = y
            if k == 1:
                has_out = True; stats['outdoor'] += 1
            elif k == 2:
                has_in = True; stats['indoor'] += 1
            elif k == 3:
                has_door = True; stats['doorway'] += 1
            elif k == 4:
                has_roof = True; stats['roof'] += 1

            if nid < len(walk_mask) and (node_flags[nid] & 1):
                wm = walk_mask[nid]
                cm = climb_mask[nid] if nid < len(climb_mask) else 0
                if wm != 0xFF:
                    haz_acc |= 0x10
                    stats['wall_adj'] += 1
                # Diagonal corner-cutting: diag bit set while at least 1 adjacent cardinal is blocked
                has_cc = False
                for d in (1, 3, 5, 7):
                    if wm & (1 << d):
                        c1 = 1 << ((d + 7) & 7)
                        c2 = 1 << ((d + 1) & 7)
                        if not ((wm & c1) and (wm & c2)):
                            has_cc = True
                            break
                if has_cc:
                    haz_acc |= 0x01
                    stats['corner_cut'] += 1
                card_cnt = ((wm & 1) != 0) + ((wm & 4) != 0) + ((wm & 16) != 0) + ((wm & 64) != 0)
                if card_cnt <= 1:
                    haz_acc |= 0x02
                    stats['dead_end'] += 1
                elif card_cnt == 2:
                    haz_acc |= 0x04
                    stats['choke'] += 1
                if cm != 0:
                    haz_acc |= 0x08
                    stats['climb'] += 1

        if has_door:
            cell_kind[cell] = 3
        elif has_in and has_roof:
            cell_kind[cell] = 5  # Multi-story: Indoor + Walkable Roof overhead
        elif has_in:
            cell_kind[cell] = 2
        elif has_roof:
            cell_kind[cell] = 4
        elif has_out:
            cell_kind[cell] = 1
        else:
            cell_kind[cell] = 0

        cell_flags[cell] = flags_acc
        cell_hazard[cell] = haz_acc
        cell_elev[cell] = int(max(0, min(255, ((best_y - min_y) / span_y) * 255.0)))

    return cell_kind, cell_elev, cell_flags, cell_hazard, stats, min_y, max_y

def generate_html(nav, zinfo, portals, out_html):
    cell_kind, cell_elev, cell_flags, cell_hazard, stats, min_y, max_y = collapse_2d_cells(nav, zinfo)
    kind_b64 = base64.b64encode(zlib.compress(bytes(cell_kind), 9)).decode('ascii')
    elev_b64 = base64.b64encode(zlib.compress(bytes(cell_elev), 9)).decode('ascii')
    flags_b64 = base64.b64encode(zlib.compress(bytes(cell_flags), 9)).decode('ascii')
    hazard_b64 = base64.b64encode(zlib.compress(bytes(cell_hazard), 9)).decode('ascii')

    meta = {
        'width': nav['width'],
        'height': nav['height'],
        'origin_x': nav['origin_x'],
        'origin_z': nav['origin_z'],
        'cell_size': nav['cell_size'],
        'map_hash': zinfo['map_hash'],
        'min_y': round(min_y, 2),
        'max_y': round(max_y, 2),
        'stats': stats,
        'objs': nav['objs'],
        'portals': portals
    }

    html = f"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<title>BF1 Pro Bot — 室内/室外与出入口战术视图 ({zinfo['map_hash']})</title>
<style>
  * {{ box-sizing: border-box; margin: 0; padding: 0; }}
  body {{ background: #0f141b; color: #e6edf3; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif; display: flex; height: 100vh; overflow: hidden; }}
  #sidebar {{ width: 310px; background: #161c26; border-right: 1px solid #283344; padding: 16px; display: flex; flex-direction: column; gap: 14px; overflow-y: auto; }}
  h1 {{ font-size: 16px; color: #58a6ff; }}
  .sub {{ font-size: 12px; color: #8b949e; }}
  .card {{ background: #1c2431; border: 1px solid #2a3648; border-radius: 8px; padding: 12px; }}
  .card h2 {{ font-size: 13px; color: #c9d1d9; margin-bottom: 8px; }}
  .row {{ display: flex; justify-content: space-between; font-size: 12px; padding: 3px 0; }}
  .legend {{ display: flex; flex-direction: column; gap: 6px; font-size: 12px; }}
  .legend label {{ display: flex; align-items: center; gap: 8px; cursor: pointer; }}
  .swatch {{ width: 14px; height: 14px; border-radius: 3px; display: inline-block; flex-shrink: 0; }}
  #canvas-wrap {{ flex: 1; position: relative; overflow: hidden; cursor: grab; }}
  #canvas-wrap:active {{ cursor: grabbing; }}
  canvas {{ display: block; width: 100%; height: 100%; }}
  #hud {{ position: absolute; bottom: 14px; left: 14px; background: rgba(15,20,27,0.88); border: 1px solid #303d50; border-radius: 6px; padding: 8px 12px; font-size: 12px; font-family: Consolas, monospace; pointer-events: none; }}
  .btn {{ background: #238636; color: #fff; border: none; border-radius: 6px; padding: 7px 10px; font-size: 12px; cursor: pointer; }}
  .btn:hover {{ background: #2ea043; }}
</style>
</head>
<body>
<div id="sidebar">
  <div>
    <h1>BF1 Pro Bot 室内外视图</h1>
    <div class="sub">Map Hash: {zinfo['map_hash']} · {nav['width']}×{nav['height']}×6 (cs={nav['cell_size']:.2f}m)</div>
  </div>

  <div class="card">
    <h2>区域统计（2.5D 全部可行走节点）</h2>
    <div class="row"><span>可行走总节点</span><strong id="st-total"></strong></div>
    <div class="row"><span>室外开阔 (Outdoor)</span><strong id="st-out" style="color:#9ecbff"></strong></div>
    <div class="row"><span>室内/顶棚下 (Indoor)</span><strong id="st-in" style="color:#ff9f43"></strong></div>
    <div class="row"><span>门洞/过渡 (Doorway)</span><strong id="st-door" style="color:#00e5ff"></strong></div>
    <div class="row"><span>屋顶/高台 (Roof)</span><strong id="st-roof" style="color:#c084fc"></strong></div>
    <div class="row"><span>人工出入口 (F7↔F8)</span><strong id="st-portals" style="color:#ffd43b"></strong></div>
  </div>

  <div class="card">
    <h2>卡墙高危统计（2.5D 节点）</h2>
    <div class="row"><span>斜向切墙角 (Corner-Cut)</span><strong id="st-cc" style="color:#ff1e42"></strong></div>
    <div class="row"><span>死胡同/孤立点 (Dead-End)</span><strong id="st-dead" style="color:#dc2626"></strong></div>
    <div class="row"><span>1格宽极窄通道 (Choke)</span><strong id="st-choke" style="color:#fb7185"></strong></div>
    <div class="row"><span>翻墙/爬越点 (Climb)</span><strong id="st-climb" style="color:#f472b6"></strong></div>
    <div class="row"><span>全部贴墙格 (Wall-Adj)</span><strong id="st-wall" style="color:#fca5a5"></strong></div>
  </div>

  <div class="card">
    <h2>图层开关</h2>
    <div class="legend">
      <label><input type="checkbox" id="chk-cc" checked><span class="swatch" style="background:#ff1e42"></span>【红】斜向切墙角高危点</label>
      <label><input type="checkbox" id="chk-dead" checked><span class="swatch" style="background:#991b1b"></span>【深红】死胡同 / 孤立卡死点</label>
      <label><input type="checkbox" id="chk-choke"><span class="swatch" style="background:#fb7185"></span>【浅红】1格宽窄通道</label>
      <label><input type="checkbox" id="chk-climb"><span class="swatch" style="background:#f472b6"></span>【粉】翻墙 / 爬越边</label>
      <label><input type="checkbox" id="chk-out" checked><span class="swatch" style="background:#4f6478"></span>室外开阔 (Outdoor)</label>
      <label><input type="checkbox" id="chk-in" checked><span class="swatch" style="background:#f97316"></span>单层室内 (Indoor)</label>
      <label><input type="checkbox" id="chk-multi" checked><span class="swatch" style="background:#eab308"></span>多层室内+屋顶 (Indoor+Roof)</label>
      <label><input type="checkbox" id="chk-roof" checked><span class="swatch" style="background:#a855f7"></span>独立屋顶/高台 (Roof)</label>
      <label><input type="checkbox" id="chk-door" checked><span class="swatch" style="background:#00e5ff"></span>门洞/室内外过渡 (Doorway)</label>
      <label><input type="checkbox" id="chk-narrow"><span class="swatch" style="background:#ef4444"></span>高亮窄道/贴墙位 (Narrow)</label>
      <label><input type="checkbox" id="chk-portals" checked><span class="swatch" style="background:#ffd43b"></span>人工出入口 (红虚线=&gt;6m超长警告)</label>
      <label><input type="checkbox" id="chk-objs" checked><span class="swatch" style="background:#38bdf8"></span>据点位置 (Objectives)</label>
    </div>
  </div>

  <button class="btn" id="btn-reset">重置视角 (适配全图)</button>
  <div class="sub">滚轮缩放 · 左键拖拽 · 悬停查看坐标与区域类型</div>
</div>

<div id="canvas-wrap">
  <canvas id="cv"></canvas>
  <div id="hud">移动鼠标查看世界坐标与室内外状态</div>
</div>

<script>
const META = {json.dumps(meta)};
const KIND_B64 = "{kind_b64}";
const ELEV_B64 = "{elev_b64}";
const FLAGS_B64 = "{flags_b64}";
const HAZARD_B64 = "{hazard_b64}";

async function decompressB64(b64) {{
  const bin = atob(b64);
  const bytes = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
  const ds = new DecompressionStream('deflate');
  const writer = ds.writable.getWriter();
  writer.write(bytes);
  writer.close();
  const out = await new Response(ds.readable).arrayBuffer();
  return new Uint8Array(out);
}}

const KIND_NAMES = ['不可行走', '室外 (Outdoor)', '单层室内 (Indoor)', '门洞/过渡 (Doorway)', '屋顶/高台 (Roof)', '多层室内+屋顶 (Indoor+Roof)'];

let kindArr, elevArr, flagsArr, hazardArr;
let offCanvas, offCtx;
const cv = document.getElementById('cv');
const ctx = cv.getContext('2d');
const hud = document.getElementById('hud');

let camX = META.width / 2, camZ = META.height / 2, zoom = 4;
let dragging = false, dragX = 0, dragY = 0;

function updateStats() {{
  const s = META.stats;
  const pct = (v) => s.walkable ? (100 * v / s.walkable).toFixed(1) + '%' : '0%';
  document.getElementById('st-total').textContent = s.walkable.toLocaleString();
  document.getElementById('st-out').textContent = `${{s.outdoor.toLocaleString()}} (${{pct(s.outdoor)}})`;
  document.getElementById('st-in').textContent = `${{s.indoor.toLocaleString()}} (${{pct(s.indoor)}})`;
  document.getElementById('st-door').textContent = s.doorway.toLocaleString();
  document.getElementById('st-roof').textContent = s.roof.toLocaleString();
  document.getElementById('st-portals').textContent = META.portals.length;
  document.getElementById('st-cc').textContent = `${{s.corner_cut.toLocaleString()}} (${{pct(s.corner_cut)}})`;
  document.getElementById('st-dead').textContent = s.dead_end.toLocaleString();
  document.getElementById('st-choke').textContent = s.choke.toLocaleString();
  document.getElementById('st-climb').textContent = s.climb.toLocaleString();
  document.getElementById('st-wall').textContent = `${{s.wall_adj.toLocaleString()}} (${{pct(s.wall_adj)}})`;
}}

function rebuildOffscreen() {{
  const W = META.width, H = META.height;
  const img = offCtx.createImageData(W, H);
  const d = img.data;
  const showOut = document.getElementById('chk-out').checked;
  const showIn = document.getElementById('chk-in').checked;
  const showMulti = document.getElementById('chk-multi').checked;
  const showRoof = document.getElementById('chk-roof').checked;
  const showDoor = document.getElementById('chk-door').checked;
  const showNarrow = document.getElementById('chk-narrow').checked;
  const showCC = document.getElementById('chk-cc').checked;
  const showDead = document.getElementById('chk-dead').checked;
  const showChoke = document.getElementById('chk-choke').checked;
  const showClimb = document.getElementById('chk-climb').checked;

  for (let i = 0; i < W * H; i++) {{
    const k = kindArr[i];
    const e = elevArr[i] / 255.0;
    const fl = flagsArr[i];
    const hz = hazardArr[i];
    let r = 15, g = 20, b = 27;
    if (k === 1 && showOut) {{
      r = Math.round(45 + e * 45); g = Math.round(58 + e * 50); b = Math.round(74 + e * 56);
    }} else if (k === 2 && showIn) {{
      r = 249; g = 115; b = 22;
    }} else if (k === 5 && showMulti) {{
      r = 234; g = 179; b = 8;
    }} else if (k === 4 && showRoof) {{
      r = 168; g = 85; b = 247;
    }} else if (k === 3 && showDoor) {{
      r = 0; g = 229; b = 255;
    }}
    if (showNarrow && k !== 0 && (fl & 0x20)) {{
      r = Math.min(255, r + 90); g = Math.max(0, g - 30); b = Math.max(0, b - 30);
    }}
    /* Wall-stuck hazard red overlays (highest priority) */
    if (showChoke && (hz & 0x04)) {{ r = 251; g = 113; b = 133; }}
    if (showClimb && (hz & 0x08)) {{ r = 244; g = 114; b = 182; }}
    if (showDead  && (hz & 0x02)) {{ r = 185; g = 28;  b = 28;  }}
    if (showCC    && (hz & 0x01)) {{ r = 255; g = 30;  b = 66;  }}
    const p = i * 4;
    d[p] = r; d[p+1] = g; d[p+2] = b; d[p+3] = 255;
  }}
  offCtx.putImageData(img, 0, 0);
  render();
}}

function worldToScreen(wx, wz) {{
  const gx = (wx - META.origin_x) / META.cell_size;
  const gz = (wz - META.origin_z) / META.cell_size;
  return [
    (gx - camX) * zoom + cv.width / 2,
    (gz - camZ) * zoom + cv.height / 2
  ];
}}

function render() {{
  cv.width = cv.clientWidth;
  cv.height = cv.clientHeight;
  ctx.fillStyle = '#0f141b';
  ctx.fillRect(0, 0, cv.width, cv.height);
  ctx.imageSmoothingEnabled = false;

  const dx = cv.width / 2 - camX * zoom;
  const dy = cv.height / 2 - camZ * zoom;
  ctx.drawImage(offCanvas, dx, dy, META.width * zoom, META.height * zoom);

  if (document.getElementById('chk-objs').checked) {{
    META.objs.forEach((o, idx) => {{
      const [sx, sy] = worldToScreen(o.x, o.z);
      ctx.beginPath();
      ctx.arc(sx, sy, Math.max(6, zoom * 1.4), 0, Math.PI * 2);
      ctx.fillStyle = o.team === 1 ? 'rgba(56,189,248,0.85)' : (o.team === 2 ? 'rgba(248,113,113,0.85)' : 'rgba(203,213,225,0.85)');
      ctx.fill();
      ctx.lineWidth = 2; ctx.strokeStyle = '#0f141b'; ctx.stroke();
      ctx.fillStyle = '#fff'; ctx.font = 'bold 11px sans-serif'; ctx.textAlign = 'center';
      ctx.fillText(String.fromCharCode(65 + (idx % 26)), sx, sy + 4);
    }});
  }}

  if (document.getElementById('chk-portals').checked) {{
    META.portals.forEach((p, idx) => {{
      const [ox, oy] = worldToScreen(p.ox, p.oz);
      const [ix, iy] = worldToScreen(p.ix, p.iz);
      const dist = Math.hypot(p.ox - p.ix, p.oy - p.iy, p.oz - p.iz);
      const tooLong = dist > 6.0;
      ctx.save();
      ctx.beginPath(); ctx.moveTo(ox, oy); ctx.lineTo(ix, iy);
      if (tooLong) {{ ctx.setLineDash([6, 4]); ctx.strokeStyle = '#ff1e42'; }}
      else {{ ctx.strokeStyle = '#ffd43b'; }}
      ctx.lineWidth = Math.max(2, zoom * 0.35); ctx.stroke();
      ctx.restore();
      if (tooLong) {{
        ctx.fillStyle = '#ff1e42'; ctx.font = 'bold 11px sans-serif'; ctx.textAlign = 'center';
        ctx.fillText(`#${{idx+1}} ${{dist.toFixed(1)}}m!`, (ox + ix) / 2, (oy + iy) / 2 - 5);
      }}
      // Outdoor A = Green
      ctx.beginPath(); ctx.arc(ox, oy, Math.max(4, zoom * 0.7), 0, Math.PI * 2);
      ctx.fillStyle = '#22c55e'; ctx.fill(); ctx.strokeStyle = '#000'; ctx.lineWidth = 1; ctx.stroke();
      // Indoor B = Red
      ctx.beginPath(); ctx.arc(ix, iy, Math.max(4, zoom * 0.7), 0, Math.PI * 2);
      ctx.fillStyle = '#ef4444'; ctx.fill(); ctx.stroke();
    }});
  }}
}}

function resetView() {{
  camX = META.width / 2; camZ = META.height / 2;
  zoom = Math.min(cv.clientWidth / META.width, cv.clientHeight / META.height) * 0.92;
  render();
}}

(async () => {{
  kindArr = await decompressB64(KIND_B64);
  elevArr = await decompressB64(ELEV_B64);
  flagsArr = await decompressB64(FLAGS_B64);
  hazardArr = await decompressB64(HAZARD_B64);
  offCanvas = document.createElement('canvas');
  offCanvas.width = META.width; offCanvas.height = META.height;
  offCtx = offCanvas.getContext('2d');
  updateStats();
  resetView();
  rebuildOffscreen();
}})();

['chk-cc','chk-dead','chk-choke','chk-climb','chk-out','chk-in','chk-multi','chk-roof','chk-door','chk-narrow','chk-portals','chk-objs'].forEach(id => {{
  document.getElementById(id).addEventListener('change', rebuildOffscreen);
}});
document.getElementById('btn-reset').addEventListener('click', resetView);
window.addEventListener('resize', render);

cv.addEventListener('wheel', e => {{
  e.preventDefault();
  const factor = e.deltaY < 0 ? 1.18 : 1 / 1.18;
  zoom = Math.max(0.5, Math.min(40, zoom * factor));
  render();
}}, {{ passive: false }});

cv.addEventListener('mousedown', e => {{ dragging = true; dragX = e.clientX; dragY = e.clientY; }});
window.addEventListener('mouseup', () => dragging = false);
window.addEventListener('mousemove', e => {{
  if (dragging) {{
    camX -= (e.clientX - dragX) / zoom;
    camZ -= (e.clientY - dragY) / zoom;
    dragX = e.clientX; dragY = e.clientY;
    render();
    return;
  }}
  const rect = cv.getBoundingClientRect();
  const gx = Math.floor((e.clientX - rect.left - cv.width / 2) / zoom + camX);
  const gz = Math.floor((e.clientY - rect.top - cv.height / 2) / zoom + camZ);
  if (gx >= 0 && gx < META.width && gz >= 0 && gz < META.height && kindArr) {{
    const idx = gz * META.width + gx;
    const wx = (META.origin_x + gx * META.cell_size).toFixed(1);
    const wz = (META.origin_z + gz * META.cell_size).toFixed(1);
    const hz = hazardArr ? hazardArr[idx] : 0;
    const tags = [];
    if (hz & 0x01) tags.push('斜向切墙角');
    if (hz & 0x02) tags.push('死胡同/孤立');
    if (hz & 0x04) tags.push('1格窄道');
    if (hz & 0x08) tags.push('翻墙/爬越');
    const hstr = tags.length ? ' | ⚠ ' + tags.join('+') : '';
    hud.textContent = `Grid(${{gx}}, ${{gz}}) | World(${{wx}}, ${{wz}}) | ${{KIND_NAMES[kindArr[idx]]}}${{hstr}}`;
  }}
}});
</script>
</body>
</html>
"""
    with open(out_html, 'w', encoding='utf-8') as f:
        f.write(html)
    print(f"Generated interactive visualizer: {out_html} ({os.path.getsize(out_html)} bytes)")

def main():
    if len(sys.argv) < 3:
        print("Usage: python zone_visualizer.py <navdump.bin> <zones.bf1io> [portals.csv] [out.html]")
        sys.exit(1)
    nav_p = sys.argv[1]
    io_p = sys.argv[2]
    portals_p = sys.argv[3] if len(sys.argv) >= 4 and sys.argv[3] != '-' else None
    out_p = sys.argv[4] if len(sys.argv) >= 5 else os.path.splitext(io_p)[0] + "_view.html"

    nav = read_navdump(nav_p)
    zinfo = read_bf1io(io_p)
    portals = read_portals_csv(portals_p)
    generate_html(nav, zinfo, portals, out_p)

if __name__ == '__main__':
    main()
