#!/usr/bin/env python3
"""Zero-dependency HTML5 Match Replay & HOT-Zone Pathfinding Visualizer.
Supports both:
  - New trace format: meta + path + hot (no pos required)
  - Legacy trace format: meta + path + pos
"""
import collections
import json
import math
import pathlib
import sys


def build_replay_html(trace_path: pathlib.Path, out_html: pathlib.Path):
    meta = None
    hot_frames = []   # [[t, chunk_m, [[cx,cz,wx,wz,t1,t2,cr], ...]], ...]
    tac_frames = []   # [{t, t1_line, t2_line, t1_atk, t2_atk, intense}, ...]
    trail_frames = [] # [[t, cell_m, [[tx,tz,wx,wz,w1,w2], ...]], ...]
    paths = []        # sampled/all path events
    bot_names = {}
    bot_teams = {}
    fb_counts = collections.Counter()
    ok_cnt = 0
    fail_cnt = 0
    climb_cnt = 0
    tot_long = 0
    back_long = 0

    with trace_path.open("r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                d = json.loads(line)
            except Exception:
                continue
            ev = d.get("ev")
            if ev == "meta":
                meta = d
            elif ev == "hot":
                hot_frames.append([d["t"], d.get("chunk_m", 64.0), d.get("chunks", [])])
            elif ev == "tac":
                tac_frames.append(d)
            elif ev == "trail":
                trail_frames.append([d["t"], d.get("cell_m", 8.0), d.get("cells", [])])
            elif ev == "path":
                ok = int(d.get("ok", 0))
                pts = d.get("pts", [])
                is_back = 0
                if ok:
                    ok_cnt += 1
                    for p in pts:
                        if len(p) >= 4 and p[3] == 1:
                            climb_cnt += 1
                    if len(pts) >= 2:
                        s, g, p1 = d["s"], d["g"], pts[1]
                        dg = math.hypot(g[0] - s[0], g[2] - s[2])
                        d1 = math.hypot(p1[0] - s[0], p1[2] - s[2])
                        if dg >= 20.0 and d1 >= 1.0:
                            tot_long += 1
                            cos_a = ((p1[0] - s[0]) * (g[0] - s[0]) + (p1[2] - s[2]) * (g[2] - s[2])) / (d1 * dg)
                            if cos_a < -0.5:
                                back_long += 1
                                is_back = 1
                else:
                    fail_cnt += 1
                    fb_counts[int(d.get("fb", 0))] += 1
                slot = int(d.get("bot", -1))
                nm = d.get("name", "Unknown")
                tm = int(d.get("team", 0))
                if slot >= 0:
                    bot_names[slot] = nm
                    bot_teams[slot] = tm
                # Keep pts compact (max 40 corners per path for smooth browser rendering)
                if len(pts) > 40:
                    step = max(1, len(pts) // 38)
                    pts = pts[::step] + ([pts[-1]] if pts[-1] != pts[::step][-1] else [])
                paths.append({
                    "t": d["t"],
                    "b": slot,
                    "tm": tm,
                    "ok": ok,
                    "fb": int(d.get("fb", 0)),
                    "bk": is_back,
                    "s": d.get("s", [0, 0, 0]),
                    "g": d.get("g", [0, 0, 0]),
                    "pts": pts,
                })

    # Compute world bounds
    xs, zs = [], []
    for p in paths:
        xs.append(p["s"][0]); zs.append(p["s"][2])
        xs.append(p["g"][0]); zs.append(p["g"][2])
    for _, cm, chs in hot_frames:
        for c in chs:
            xs.append(c[2]); zs.append(c[3])
    if not xs:
        xs, zs = [-100, 100], [-100, 100]
    bounds = {
        "minX": round(min(xs) - 40, 1),
        "maxX": round(max(xs) + 40, 1),
        "minZ": round(min(zs) - 40, 1),
        "maxZ": round(max(zs) + 40, 1),
    }

    t_start = min([p["t"] for p in paths[:1]] + [h[0] for h in hot_frames[:1]] + [0])
    t_end = max([p["t"] for p in paths[-1:]] + [h[0] for h in hot_frames[-1:]] + [1000])

    # Top HOT chunks across whole match
    peak_hot = {}
    for t, cm, chs in hot_frames:
        for c in chs:
            key = (c[0], c[1])
            tot = c[4] + c[5]
            if key not in peak_hot or tot > peak_hot[key]["tot"]:
                peak_hot[key] = {
                    "cx": c[0], "cz": c[1], "wx": c[2], "wz": c[3],
                    "t1": c[4], "t2": c[5], "cr": c[6], "tot": round(tot, 2), "t": t
                }
    top_hot = sorted(peak_hot.values(), key=lambda x: -x["tot"])[:30]

    payload = {
        "meta": meta or {"w": 0, "h": 0, "ox": 0, "oz": 0, "cs": 2.0, "seq": 0},
        "bounds": bounds,
        "tStart": t_start,
        "tEnd": t_end,
        "stats": {
            "ok": ok_cnt,
            "fail": fail_cnt,
            "hit_pct": round(100.0 * ok_cnt / max(1, ok_cnt + fail_cnt), 2),
            "fb": dict(fb_counts),
            "climbs": climb_cnt,
            "hot_frames": len(hot_frames),
            "duration_s": round((t_end - t_start) / 1000.0, 1),
            "back_pct": round(100.0 * back_long / max(1, tot_long), 1),
            "back_cnt": back_long,
        },
        "names": {str(k): v for k, v in sorted(bot_names.items())},
        "teams": {str(k): v for k, v in sorted(bot_teams.items())},
        "hotFrames": hot_frames,
        "tacFrames": tac_frames,
        "trailFrames": trail_frames,
        "topHot": top_hot,
        "paths": paths,
    }

    html = """<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<title>BF1 HPA* 寻路 + HOT 危险热区可视化</title>
<style>
  * { box-sizing: border-box; margin: 0; padding: 0; }
  body { background: #0d1117; color: #e6edf3; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif; display: flex; height: 100vh; overflow: hidden; }
  #sidebar { width: 350px; background: #161b22; border-right: 1px solid #30363d; display: flex; flex-direction: column; overflow: hidden; }
  .panel { padding: 12px 14px; border-bottom: 1px solid #30363d; }
  h1 { font-size: 15px; font-weight: 600; color: #58a6ff; margin-bottom: 6px; }
  .kpi { display: grid; grid-template-columns: 1fr 1fr; gap: 6px; font-size: 12px; }
  .kpi div { background: #0d1117; padding: 6px 8px; border-radius: 6px; border: 1px solid #21262d; }
  .kpi span { display: block; color: #8b949e; font-size: 11px; }
  .kpi strong { font-size: 13px; color: #e6edf3; }
  .controls label { display: flex; align-items: center; gap: 6px; font-size: 12px; margin: 4px 0; cursor: pointer; }
  select, button { background: #21262d; color: #e6edf3; border: 1px solid #30363d; border-radius: 5px; padding: 5px 8px; font-size: 12px; cursor: pointer; }
  button:hover { background: #30363d; }
  button.primary { background: #1f6feb; border-color: #388bfd; }
  #hot-list { flex: 1; overflow-y: auto; padding: 8px 10px; }
  .hot-item { background: #0d1117; border: 1px solid #30363d; border-left: 3px solid #f0883e; border-radius: 5px; padding: 7px 9px; margin-bottom: 6px; font-size: 12px; cursor: pointer; }
  .hot-item:hover { border-color: #58a6ff; background: #1c2128; }
  .hot-item .meta { color: #8b949e; font-size: 11px; margin-top: 2px; }
  #main { flex: 1; display: flex; flex-direction: column; position: relative; }
  #canvas { flex: 1; width: 100%; height: 100%; cursor: grab; display: block; }
  #canvas:active { cursor: grabbing; }
  #timeline { background: #161b22; border-top: 1px solid #30363d; padding: 10px 16px; display: flex; align-items: center; gap: 10px; }
  #scrubber { flex: 1; accent-color: #f0883e; }
  #hud { position: absolute; top: 10px; right: 12px; background: rgba(13,17,23,0.9); border: 1px solid #30363d; border-radius: 6px; padding: 8px 12px; font-size: 12px; pointer-events: none; }
  .legend { display: flex; gap: 8px; flex-wrap: wrap; font-size: 11px; color: #8b949e; margin-top: 6px; }
  .dot { display: inline-block; width: 8px; height: 8px; border-radius: 2px; margin-right: 4px; }
</style>
</head>
<body>
<div id="sidebar">
  <div class="panel">
    <h1>BF1 HPA* + HOT 危险区可视化</h1>
    <div class="kpi" id="kpis"></div>
  </div>
  <div class="panel controls">
    <div style="display:flex; gap:6px; margin-bottom:8px;">
      <select id="bot-select" style="flex:1;"><option value="-999">显示全部 Bot</option></select>
      <button id="btn-reset">重置视角</button>
    </div>
    <label><input type="checkbox" id="chk-tac" checked> 双方防线 / 进攻主力箭头 / 高烈度区</label>
    <label><input type="checkbox" id="chk-trail" checked> 8m 实走/交火经验走廊（绿=强化 紫=抑制）</label>
    <label><input type="checkbox" id="chk-hot" checked> 实时 HOT 危险热区方块（T1蓝/T2红）</label>
    <label><input type="checkbox" id="chk-paths" checked> 当前时间窗 HPA* 规划路径（近 6 秒）</label>
    <label><input type="checkbox" id="chk-back" checked> 高亮「起步反向」路径（橙黄色）</label>
    <label><input type="checkbox" id="chk-heat" checked> 全局路径骨架底图（淡蓝）</label>
    <label><input type="checkbox" id="chk-fb" checked> Fallback 回退点（红叉）</label>
    <div class="legend">
      <span><i class="dot" style="background:rgba(88,166,255,0.65)"></i>T1 HOT</span>
      <span><i class="dot" style="background:rgba(248,81,73,0.65)"></i>T2 HOT</span>
      <span><i class="dot" style="background:#39d353"></i>正向路径</span>
      <span><i class="dot" style="background:#f0883e"></i>反向绕路</span>
      <span><i class="dot" style="background:#56d4dd"></i>翻越点</span>
    </div>
  </div>
  <div style="padding:8px 14px 4px; font-size:12px; font-weight:600; color:#f0883e;">全局限峰值 HOT 热点排行（点击跳帧定位）</div>
  <div id="hot-list"></div>
</div>
<div id="main">
  <canvas id="canvas"></canvas>
  <div id="hud">滚轮缩放 / 拖拽平移</div>
  <div id="timeline">
    <button id="btn-play" class="primary">播放</button>
    <select id="speed">
      <option value="1">1x</option>
      <option value="2" selected>2x</option>
      <option value="5">5x</option>
      <option value="10">10x</option>
    </select>
    <input type="range" id="scrubber" min="0" max="1000" value="0">
    <span id="time-label" style="font-variant-numeric:tabular-nums; font-size:12px; min-width:115px; text-align:right;">0.0s / 0.0s</span>
  </div>
</div>
<script>
const DATA = __PAYLOAD_JSON__;
const canvas = document.getElementById('canvas');
const ctx = canvas.getContext('2d');
const hud = document.getElementById('hud');
const scrubber = document.getElementById('scrubber');
const timeLabel = document.getElementById('time-label');
const botSelect = document.getElementById('bot-select');

const st = DATA.stats;
document.getElementById('kpis').innerHTML = `
  <div><span>HPA* 命中率</span><strong>${st.hit_pct}% (${st.ok}/${st.ok+st.fail})</strong></div>
  <div><span>对局时长</span><strong>${st.duration_s}s (${st.hot_frames} HOT帧)</strong></div>
  <div><span>起步反向比例</span><strong style="color:#f0883e">${st.back_pct}% (${st.back_cnt})</strong></div>
  <div><span>回退 / 翻越点</span><strong>${st.fail} / ${st.climbs}</strong></div>
`;

Object.keys(DATA.names).sort((a,b)=>Number(a)-Number(b)).forEach(k => {
  const opt = document.createElement('option');
  opt.value = k;
  opt.textContent = `[#${k}] ${DATA.names[k]} (T${DATA.teams[k]||0})`;
  botSelect.appendChild(opt);
});

const hotList = document.getElementById('hot-list');
DATA.topHot.forEach((h, i) => {
  const div = document.createElement('div');
  div.className = 'hot-item';
  div.innerHTML = `<strong>#${i+1} Chunk (${h.cx},${h.cz}) — 峰值热度 ${h.tot}</strong>
    <div class="meta">中心 (${h.wx}, ${h.wz}) | T1:${h.t1} T2:${h.t2} Crowd:${h.cr} | @${((h.t-DATA.tStart)/1000).toFixed(1)}s</div>`;
  div.onclick = () => {
    camX = h.wx; camZ = h.wz; zoom = 3.0;
    curT = h.t;
    scrubber.value = Math.round((curT - DATA.tStart) / Math.max(1, DATA.tEnd - DATA.tStart) * 1000);
    draw();
  };
  hotList.appendChild(div);
});

let camX = (DATA.bounds.minX + DATA.bounds.maxX) / 2;
let camZ = (DATA.bounds.minZ + DATA.bounds.maxZ) / 2;
let zoom = 1.2;
let curT = DATA.tStart;
let playing = false, lastRaf = 0;

function resetView() {
  const w = canvas.width || 900, h = canvas.height || 600;
  camX = (DATA.bounds.minX + DATA.bounds.maxX) / 2;
  camZ = (DATA.bounds.minZ + DATA.bounds.maxZ) / 2;
  zoom = Math.min(w / Math.max(10, DATA.bounds.maxX - DATA.bounds.minX),
                  h / Math.max(10, DATA.bounds.maxZ - DATA.bounds.minZ)) * 0.92;
}
function w2s(wx, wz) { return [canvas.width / 2 + (wx - camX) * zoom, canvas.height / 2 + (wz - camZ) * zoom]; }
function s2w(sx, sz) { return [(sx - canvas.width / 2) / zoom + camX, (sz - canvas.height / 2) / zoom + camZ]; }

scrubber.oninput = () => {
  curT = DATA.tStart + (Number(scrubber.value) / 1000) * (DATA.tEnd - DATA.tStart);
  draw();
};
botSelect.onchange = draw;
document.getElementById('btn-reset').onclick = () => { botSelect.value = '-999'; resetView(); draw(); };
['chk-tac','chk-trail','chk-hot','chk-paths','chk-back','chk-heat','chk-fb'].forEach(id => { document.getElementById(id).onchange = draw; });

const btnPlay = document.getElementById('btn-play');
btnPlay.onclick = () => {
  playing = !playing;
  btnPlay.textContent = playing ? '暂停' : '播放';
  lastRaf = performance.now();
  if (playing) requestAnimationFrame(tick);
};
function tick(now) {
  if (!playing) return;
  const dt = Math.min(100, now - lastRaf) * Number(document.getElementById('speed').value);
  lastRaf = now;
  curT = Math.min(DATA.tEnd, curT + dt);
  scrubber.value = Math.round((curT - DATA.tStart) / Math.max(1, DATA.tEnd - DATA.tStart) * 1000);
  draw();
  if (curT < DATA.tEnd) requestAnimationFrame(tick);
  else { playing = false; btnPlay.textContent = '播放'; }
}

let dragging = false, dx0 = 0, dy0 = 0;
canvas.onmousedown = e => { dragging = true; dx0 = e.clientX; dy0 = e.clientY; };
window.onmouseup = () => { dragging = false; };
window.onmousemove = e => {
  const rect = canvas.getBoundingClientRect();
  const [wx, wz] = s2w(e.clientX - rect.left, e.clientY - rect.top);
  hud.textContent = `世界坐标 X=${wx.toFixed(1)} Z=${wz.toFixed(1)} | 缩放 ${zoom.toFixed(2)}x`;
  if (!dragging) return;
  camX -= (e.clientX - dx0) / zoom;
  camZ -= (e.clientY - dy0) / zoom;
  dx0 = e.clientX; dy0 = e.clientY;
  draw();
};
canvas.onwheel = e => {
  e.preventDefault();
  const rect = canvas.getBoundingClientRect();
  const [wx, wz] = s2w(e.clientX - rect.left, e.clientY - rect.top);
  zoom = Math.max(0.15, Math.min(35, zoom * (e.deltaY < 0 ? 1.18 : 1 / 1.18)));
  const [wx2, wz2] = s2w(e.clientX - rect.left, e.clientY - rect.top);
  camX += wx - wx2; camZ += wz - wz2;
  draw();
};
window.onresize = () => { canvas.width = canvas.clientWidth; canvas.height = canvas.clientHeight; draw(); };

function draw() {
  ctx.fillStyle = '#0d1117';
  ctx.fillRect(0, 0, canvas.width, canvas.height);
  timeLabel.textContent = `${((curT - DATA.tStart)/1000).toFixed(1)}s / ${((DATA.tEnd - DATA.tStart)/1000).toFixed(1)}s`;
  const filterBot = Number(botSelect.value);

  // 1. Global path skeleton backdrop
  if (document.getElementById('chk-heat').checked) {
    ctx.strokeStyle = 'rgba(88, 166, 255, 0.04)';
    ctx.lineWidth = 1;
    ctx.beginPath();
    for (let i = 0; i < DATA.paths.length; i += 2) {
      const p = DATA.paths[i];
      if (!p.ok || p.pts.length < 2) continue;
      if (filterBot !== -999 && p.b !== filterBot) continue;
      const [x0, y0] = w2s(p.pts[0][0], p.pts[0][2]);
      ctx.moveTo(x0, y0);
      for (let k = 1; k < p.pts.length; k++) {
        const [xk, yk] = w2s(p.pts[k][0], p.pts[k][2]);
        ctx.lineTo(xk, yk);
      }
    }
    ctx.stroke();
  }

  // 1b. 8m Experience TrailGrid (emerald = verified/combat-reinforced, purple = instant-death trap)
  if (document.getElementById('chk-trail').checked && DATA.trailFrames && DATA.trailFrames.length) {
    let tf = DATA.trailFrames[0];
    for (let i = 0; i < DATA.trailFrames.length; i++) {
      if (DATA.trailFrames[i][0] <= curT) tf = DATA.trailFrames[i]; else break;
    }
    const cm = tf[1], half = cm / 2;
    const sz = Math.max(2, cm * zoom);
    for (const c of tf[2]) {
      const [tx, tz, wx, wz, w1, w2] = c;
      const w = Math.abs(w1) >= Math.abs(w2) ? w1 : w2;
      if (Math.abs(w) < 0.15) continue;
      const [sx0, sy0] = w2s(wx - half, wz - half);
      if (w > 0) {
        const a = Math.min(0.65, 0.15 + w * 0.28);
        ctx.fillStyle = `rgba(46, 213, 115, ${a.toFixed(2)})`;
      } else {
        const a = Math.min(0.65, 0.18 + (-w) * 0.45);
        ctx.fillStyle = `rgba(188, 108, 255, ${a.toFixed(2)})`;
      }
      ctx.fillRect(sx0, sy0, sz, sz);
    }
  }

  // 2. Active HOT zone chunks at curT
  if (document.getElementById('chk-hot').checked && DATA.hotFrames.length) {
    let hf = DATA.hotFrames[0];
    for (let i = 0; i < DATA.hotFrames.length; i++) {
      if (DATA.hotFrames[i][0] <= curT) hf = DATA.hotFrames[i]; else break;
    }
    const cm = hf[1];
    const half = cm / 2;
    ctx.font = '10px sans-serif';
    for (const c of hf[2]) {
      const [cx, cz, wx, wz, t1, t2, cr] = c;
      const [sx0, sy0] = w2s(wx - half, wz - half);
      const sz = cm * zoom;
      const maxH = Math.max(t1, t2);
      if (maxH >= 0.3) {
        const alpha = Math.min(0.68, 0.12 + maxH / 25.0);
        ctx.fillStyle = t1 >= t2 ? `rgba(88, 166, 255, ${alpha.toFixed(2)})` : `rgba(248, 81, 73, ${alpha.toFixed(2)})`;
        ctx.fillRect(sx0, sy0, sz, sz);
        ctx.strokeStyle = t1 >= t2 ? 'rgba(88,166,255,0.6)' : 'rgba(248,81,73,0.6)';
        ctx.lineWidth = 1;
        ctx.strokeRect(sx0, sy0, sz, sz);
        if (sz > 28) {
          ctx.fillStyle = '#e6edf3';
          ctx.fillText(`T1:${t1.toFixed(1)} T2:${t2.toFixed(1)}`, sx0 + 3, sy0 + 12);
        }
      }
    }
  }

  // 3. Active paths in [curT - 6000, curT]
  if (document.getElementById('chk-paths').checked) {
    const showBack = document.getElementById('chk-back').checked;
    const showFb = document.getElementById('chk-fb').checked;
    for (const p of DATA.paths) {
      if (p.t > curT) break;
      if (p.t < curT - 6000) continue;
      if (filterBot !== -999 && p.b !== filterBot) continue;
      if (!p.ok) {
        if (!showFb) continue;
        const [sx, sy] = w2s(p.s[0], p.s[2]);
        ctx.strokeStyle = '#ff7b72'; ctx.lineWidth = 1.8;
        ctx.beginPath();
        ctx.moveTo(sx-4, sy-4); ctx.lineTo(sx+4, sy+4);
        ctx.moveTo(sx+4, sy-4); ctx.lineTo(sx-4, sy+4);
        ctx.stroke();
        continue;
      }
      if (p.pts.length < 2) continue;
      ctx.strokeStyle = (showBack && p.bk) ? 'rgba(240, 136, 62, 0.85)' : 'rgba(57, 211, 83, 0.72)';
      ctx.lineWidth = filterBot !== -999 ? 2.2 : 1.3;
      ctx.beginPath();
      const [x0, y0] = w2s(p.pts[0][0], p.pts[0][2]);
      ctx.moveTo(x0, y0);
      for (let k = 1; k < p.pts.length; k++) {
        const [xk, yk] = w2s(p.pts[k][0], p.pts[k][2]);
        ctx.lineTo(xk, yk);
      }
      ctx.stroke();
      // Start dot
      ctx.fillStyle = p.tm === 1 ? '#58a6ff' : '#f85149';
      ctx.beginPath(); ctx.arc(x0, y0, 3.2, 0, Math.PI * 2); ctx.fill();
      // Climb markers
      for (const pt of p.pts) {
        if (pt.length >= 4 && pt[3] === 1) {
          const [cx, cy] = w2s(pt[0], pt[2]);
          ctx.fillStyle = '#56d4dd';
          ctx.fillRect(cx - 2.5, cy - 2.5, 5, 5);
        }
      }
    }
  }
  // 4. Tactical Situation Layer: Frontlines, Main Attack Force Arrows, High-Intensity Zones
  if (document.getElementById('chk-tac').checked && DATA.tacFrames && DATA.tacFrames.length) {
    let tf = DATA.tacFrames[0];
    for (let i = 0; i < DATA.tacFrames.length; i++) {
      if (DATA.tacFrames[i].t <= curT) tf = DATA.tacFrames[i]; else break;
    }
    // High-Intensity Combat Zones
    for (const iz of (tf.intense || [])) {
      const [wx, wz, rad, score, n1, n2, fire] = iz;
      const [sx, sy] = w2s(wx, wz);
      const rPx = Math.max(14, rad * zoom);
      ctx.fillStyle = 'rgba(255, 166, 0, 0.16)';
      ctx.beginPath(); ctx.arc(sx, sy, rPx, 0, Math.PI * 2); ctx.fill();
      ctx.strokeStyle = '#ffa657';
      ctx.lineWidth = 2.0;
      ctx.setLineDash([6, 4]);
      ctx.beginPath(); ctx.arc(sx, sy, rPx, 0, Math.PI * 2); ctx.stroke();
      ctx.setLineDash([]);
      ctx.fillStyle = '#ffa657';
      ctx.font = 'bold 11px sans-serif';
      ctx.fillText(`高烈度 ${score.toFixed(1)} (T1:${n1} T2:${n2} 火:${fire})`, sx - 55, sy - rPx - 4);
    }
    // Frontlines (T1 Blue, T2 Red)
    const drawLine = (pts, col, label) => {
      if (!pts || pts.length < 2) return;
      ctx.strokeStyle = col;
      ctx.lineWidth = 3.2;
      ctx.beginPath();
      pts.forEach((p, idx) => {
        const [sx, sy] = w2s(p[0], p[1]);
        if (idx === 0) ctx.moveTo(sx, sy); else ctx.lineTo(sx, sy);
      });
      ctx.stroke();
      const mid = pts[Math.floor(pts.length / 2)];
      const [mx, my] = w2s(mid[0], mid[1]);
      ctx.fillStyle = col;
      ctx.font = 'bold 11px sans-serif';
      ctx.fillText(label, mx + 6, my - 6);
    };
    drawLine(tf.t1_line, '#58a6ff', 'T1 防线');
    drawLine(tf.t2_line, '#f85149', 'T2 防线');

    // Main Attack Force Arrows
    const drawAtk = (atk, col, label) => {
      if (!atk || atk[4] < 2) return;
      const [x0, z0, tx, tz, cnt] = atk;
      const [sx0, sy0] = w2s(x0, z0);
      const [sx1, sy1] = w2s(tx, tz);
      const ang = Math.atan2(sy1 - sy0, sx1 - sx0);
      ctx.strokeStyle = col; ctx.fillStyle = col; ctx.lineWidth = 3.5;
      ctx.beginPath(); ctx.moveTo(sx0, sy0); ctx.lineTo(sx1, sy1); ctx.stroke();
      // Arrowhead
      const hl = 12;
      ctx.beginPath();
      ctx.moveTo(sx1, sy1);
      ctx.lineTo(sx1 - hl * Math.cos(ang - 0.45), sy1 - hl * Math.sin(ang - 0.45));
      ctx.lineTo(sx1 - hl * Math.cos(ang + 0.45), sy1 - hl * Math.sin(ang + 0.45));
      ctx.closePath(); ctx.fill();
      // Origin badge
      ctx.beginPath(); ctx.arc(sx0, sy0, 7, 0, Math.PI * 2); ctx.fill();
      ctx.font = 'bold 12px sans-serif';
      ctx.fillText(`${label} (${cnt}人)`, sx0 + 10, sy0 + 4);
    };
    drawAtk(tf.t1_atk, '#79c0ff', 'T1 进攻主力');
    drawAtk(tf.t2_atk, '#ff7b72', 'T2 进攻主力');
  }
}

canvas.width = canvas.clientWidth;
canvas.height = canvas.clientHeight;
resetView();
draw();
</script>
</body>
</html>
"""
    html = html.replace("__PAYLOAD_JSON__", json.dumps(payload, separators=(",", ":")))
    out_html.write_text(html, encoding="utf-8")
    print(f"Generated {out_html} ({out_html.stat().st_size:,} bytes)")


if __name__ == "__main__":
    src = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else pathlib.Path(
        r"W:\project\bFProject\bf1bot-local-build\hpa-nav\hpa_nav_trace.jsonl"
    )
    dst = pathlib.Path(sys.argv[2]) if len(sys.argv) > 2 else src.with_name("hpa_nav_replay.html")
    build_replay_html(src, dst)
