#pragma once

#include <string>

namespace zerocap {

// Self-contained pure-NVIDIA dark studio SPA for MaxFrame v0.7.6 WebView2 shell.
// - Zero external CDNs, zero telemetry, zero innerHTML with untrusted data (100% DOM textContent)
// - Streamlined Studio layout: big video player on the left, calm Clips rail on the right,
//   unified playback bar + direct one-click Slow-Mo strip, pop-out Trim & Discord/Share drawers
//   with live upfront 10 MB feasibility validation, and Simple/Advanced Settings preserving 100%
//   of NVENC Pro, WASAPI Mic DSP, RAM/SSD Replay Buffer, and Hardware controls.
inline std::wstring GetZeroCapUiHtml() {
    static constexpr const wchar_t* kCss1 = LR"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<title>MaxFrame</title>
<style>
  :root {
    --bg: #080b0d;
    --panel: #0f1419;
    --card: #151c23;
    --card-hover: #1c2630;
    --border: #24303c;
    --text: #eef3f7;
    --muted: #8fa1b0;
    --nv: #76b900;
    --nv-bright: #91db00;
    --nv-soft: rgba(118,185,0,.16);
    --red: #ef4444;
    --red-soft: rgba(239,68,68,.18);
    --cyan: #38bdf8;
    --cyan-soft: rgba(56,189,248,.16);
    --amber: #f59e0b;
    --amber-soft: rgba(245,158,11,.16);
  }
  * { box-sizing: border-box; margin: 0; padding: 0; }
  body {
    font-family: 'Segoe UI', system-ui, sans-serif;
    background: var(--bg); color: var(--text);
    height: 100vh; display: flex; flex-direction: column; overflow: hidden; user-select: none;
  }
  button, select, input { font-family: inherit; color: var(--text); }
  button { cursor: pointer; }

  header {
    display: flex; align-items: center; justify-content: space-between; gap: 12px;
    padding: 9px 16px; background: var(--panel); border-bottom: 1px solid var(--border); flex-shrink: 0;
  }
  .h-left { display: flex; align-items: center; gap: 10px; min-width: 0; }
  .brand { display: flex; align-items: center; gap: 9px; flex-shrink: 0; }
  .logo-svg { width: 32px; height: 32px; flex-shrink: 0; display: block; filter: drop-shadow(0 0 10px rgba(118,185,0,.28)); }
  .brand-text h1 { font-size: 15px; font-weight: 800; letter-spacing: .25px; line-height: 1.1; }
  .brand-text h1 small { font-size: 9.5px; font-weight: 700; color: var(--nv-bright); margin-left: 5px; letter-spacing: .5px; }
  .pill {
    display: inline-block; margin-top: 2px; font-size: 9.5px; font-weight: 700;
    padding: 1px 7px; border-radius: 99px; border: 1px solid var(--border); color: var(--muted);
    text-transform: uppercase; letter-spacing: .4px;
  }
  .pill.rec { color: #fecaca; border-color: var(--red); background: var(--red-soft); }
  .pill.rep { color: #d9f99d; border-color: var(--nv); background: var(--nv-soft); }
  .pill.armed { color: #fde68a; border-color: var(--amber); background: var(--amber-soft); }

  .rel { position: relative; }
  .tel-pill {
    display: inline-flex; align-items: center; gap: 7px; padding: 6px 11px; border-radius: 99px;
    border: 1px solid var(--border); background: var(--card); font-size: 11.5px; transition: .13s;
    max-width: 310px; font-variant-numeric: tabular-nums;
  }
  .tel-pill:hover { border-color: var(--nv); background: var(--card-hover); }
  .tel-pill .target-pill {
    font-weight: 700; color: var(--text); max-width: 150px;
    overflow: hidden; text-overflow: ellipsis; white-space: nowrap;
  }
  .tel-pill .target-pill.locked { color: #d9f99d; }
  .tel-pill .tel-mini { color: var(--muted); white-space: nowrap; }
  .dot { width: 7px; height: 7px; border-radius: 50%; background: var(--muted); flex-shrink: 0; }
  .dot.on { background: var(--nv-bright); box-shadow: 0 0 6px var(--nv-bright); }
  .dot.rec { background: var(--red); box-shadow: 0 0 6px var(--red); }
  .dot.armed { background: var(--amber); box-shadow: 0 0 6px var(--amber); }

  .h-center { display: flex; align-items: center; gap: 7px; flex-wrap: nowrap; }
  .cap-btn {
    display: inline-flex; align-items: center; gap: 6px; padding: 7px 12px; border-radius: 8px;
    border: 1px solid var(--border); background: var(--card); font-size: 12px; font-weight: 700;
    transition: .13s; white-space: nowrap;
  }
  .cap-btn:hover:not(:disabled) { border-color: var(--nv); background: var(--card-hover); }
  .cap-btn:disabled { opacity: .4; cursor: default; }
  .cap-btn.rep-on { border-color: var(--nv); background: var(--nv-soft); }
  .cap-btn.rep-on .dot { background: var(--nv-bright); box-shadow: 0 0 6px var(--nv-bright); }
  .cap-btn.rep-armed { border-color: var(--amber); background: var(--amber-soft); color: #fde68a; }
  .cap-btn.rep-armed .dot { background: var(--amber); box-shadow: 0 0 6px var(--amber); }
  .cap-btn.desk-on { border-color: var(--cyan); background: var(--cyan-soft); color: #bae6fd; }
  .cap-btn.desk-on .dot { background: var(--cyan); box-shadow: 0 0 6px var(--cyan); }
  .cap-btn.rec-on { border-color: var(--red); background: var(--red-soft); }
  .cap-btn.rec-on .dot { background: var(--red); box-shadow: 0 0 6px var(--red); }
  .cap-btn.save-ready { border-color: var(--cyan); background: var(--cyan-soft); color: #e0f2fe; }
  .cap-btn.save-ready .dot { background: var(--cyan); }
  .cap-sub { font-size: 10.5px; font-weight: 600; color: var(--muted); font-variant-numeric: tabular-nums; }
  .split-grp { display: inline-flex; }
  .split-grp > .cap-btn:first-child { border-radius: 8px 0 0 8px; }
  .split-grp > .cap-btn:last-of-type { border-radius: 0 8px 8px 0; border-left: none; padding: 7px 9px; }

  nav { display: flex; gap: 5px; flex-shrink: 0; }
  nav button {
    font-size: 12px; font-weight: 700; padding: 7px 13px; border-radius: 8px;
    border: 1px solid transparent; background: transparent; color: var(--muted); transition: .13s;
  }
  nav button:hover { color: var(--text); background: var(--card); }
  nav button.active { color: #081102; background: var(--nv); border-color: var(--nv); }
)HTML";

    static constexpr const wchar_t* kCss2 = LR"HTML(
  .popover {
    display: none; position: absolute; z-index: 80;
    background: #121920; border: 1px solid #304050; border-radius: 11px;
    box-shadow: 0 18px 42px rgba(0,0,0,.68); padding: 11px;
  }
  .popover.open { display: block; }
  .pop-menu { width: 248px; padding: 6px; top: calc(100% + 7px); right: 0; }
  .pop-menu button {
    width: 100%; display: flex; align-items: center; justify-content: space-between; gap: 8px;
    padding: 8px 10px; border-radius: 7px; border: none; background: transparent;
    font-size: 12px; font-weight: 600; text-align: left;
  }
  .pop-menu button:hover:not(:disabled) { background: var(--card-hover); }
  .pop-menu button:disabled { opacity: .4; cursor: default; }
  .pop-menu .sub { color: var(--muted); font-size: 10.5px; font-weight: 500; }
  .pop-tel { width: 332px; top: calc(100% + 7px); left: 0; }
  .pop-head {
    display: flex; justify-content: space-between; align-items: center; margin-bottom: 9px;
    font-size: 10.5px; font-weight: 800; text-transform: uppercase; letter-spacing: .5px; color: var(--muted);
  }
  .stat-grid { display: grid; grid-template-columns: repeat(3, 1fr); gap: 7px; margin-bottom: 10px; }
  .stat-box { background: var(--panel); border: 1px solid var(--border); border-radius: 8px; padding: 7px; text-align: center; }
  .stat-box .slbl { font-size: 10px; color: var(--muted); }
  .stat-box .sval { font-size: 13px; font-weight: 800; font-variant-numeric: tabular-nums; margin-top: 2px; }
  .pop-speed { width: 274px; bottom: calc(100% + 9px); right: 0; }

  main { flex: 1; overflow: hidden; display: flex; flex-direction: column; min-height: 0; }
  .tab { display: none; flex: 1; overflow-y: auto; padding: 12px 16px; min-height: 0; }
  .tab.active { display: flex; flex-direction: column; }

  #tab-home.active {
    display: grid; grid-template-columns: minmax(0, 1fr) 324px; gap: 12px;
    height: 100%; min-height: 0; overflow: hidden;
  }
  #tab-home.theater.active { grid-template-columns: minmax(0, 1fr); }
  #tab-home.theater .clips-rail { display: none; }

  .stage-col { display: flex; flex-direction: column; height: 100%; min-height: 0; overflow: hidden; }
  .player-card {
    background: var(--card); border: 1px solid var(--border); border-radius: 11px;
    padding: 10px 12px; display: flex; flex-direction: column; gap: 8px;
    flex: 1 1 0; min-height: 220px; overflow: hidden;
  }
  .player-head { display: flex; align-items: center; justify-content: space-between; gap: 8px; flex-shrink: 0; }
  .player-title { font-size: 13.5px; font-weight: 700; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
  .player-sub { font-size: 11px; color: var(--muted); }
  .video-wrap {
    position: relative; width: 100%; flex: 1 1 0; min-height: 170px;
    background: #030507; border-radius: 8px; overflow: hidden; border: 1px solid var(--border);
  }
  video { width: 100%; height: 100%; object-fit: contain; display: block; background: #000; cursor: pointer; }
  .codec-banner, .empty-stage {
    position: absolute; inset: 0; display: flex; flex-direction: column;
    align-items: center; justify-content: center; gap: 8px; padding: 22px; text-align: center;
  }
  .codec-banner { display: none; background: rgba(8,10,12,.92); color: #fecaca; z-index: 4; }
  .empty-stage { color: var(--muted); background: radial-gradient(circle at center, #11181e, #050708); z-index: 3; }

  .timeline-wrap {
    position: relative; height: 28px; background: #090d11; border: 1px solid var(--border);
    border-radius: 7px; flex-shrink: 0; cursor: pointer; overflow: hidden;
  }
  .tl-range {
    position: absolute; top: 0; bottom: 0; background: rgba(118,185,0,.22);
    border-left: 2px solid var(--nv); border-right: 2px solid var(--nv); pointer-events: none;
  }
  .tl-playhead {
    position: absolute; top: 0; bottom: 0; width: 2px; background: #fff;
    box-shadow: 0 0 6px rgba(255,255,255,.75); pointer-events: none;
  }
  .tl-handle {
    position: absolute; top: 0; bottom: 0; width: 11px; background: var(--nv);
    cursor: ew-resize; z-index: 2; display: flex; align-items: center; justify-content: center;
    color: #091103; font-size: 9px; font-weight: 900; border-radius: 2px; transform: translateX(-50%);
  }
  .tl-label {
    position: absolute; inset: 0; display: flex; align-items: center; justify-content: space-between;
    padding: 0 10px; font-size: 10px; color: var(--muted); pointer-events: none; font-variant-numeric: tabular-nums;
  }
  .tl-chapters { position: absolute; inset: 0; pointer-events: none; z-index: 3; }
  .tl-pin {
    position: absolute; top: 3px; width: 6px; height: 20px; background: var(--amber);
    border-radius: 3px; transform: translateX(-50%); pointer-events: auto; cursor: pointer;
    box-shadow: 0 0 6px rgba(245,158,11,.8); transition: transform .1s;
  }
  .tl-pin:hover { background: #fde68a; transform: translateX(-50%) scale(1.25); }
)HTML";

    static constexpr const wchar_t* kCss3 = LR"HTML(
  .drawer {
    display: none; background: var(--panel); border: 1px solid #2d3c4a;
    border-radius: 9px; padding: 9px 11px; flex-shrink: 0;
  }
  .drawer.open { display: flex; flex-direction: column; gap: 7px; }
  .drawer-head { display: flex; align-items: center; justify-content: space-between; gap: 8px; }
  .drawer-title { font-size: 10.5px; font-weight: 800; text-transform: uppercase; letter-spacing: .6px; color: var(--nv-bright); }
  .drawer-row { display: flex; align-items: center; gap: 8px; flex-wrap: wrap; }
  .drawer-row .spacer, .media-bar .spacer, .slowmo-bar .spacer { flex: 1; }
  .trim-group { display: flex; align-items: center; gap: 4px; }
  .trim-group label { font-size: 11px; color: var(--muted); }
  .trim-group input[type="number"] { width: 64px; padding: 4px 6px; font-size: 11px; }

  .feas-box {
    border-radius: 7px; padding: 7px 10px; border: 1px solid var(--border);
    display: flex; align-items: center; justify-content: space-between; gap: 10px; font-size: 11.5px;
  }
  .feas-box.ok { background: var(--nv-soft); border-color: rgba(118,185,0,.5); }
  .feas-box.warn { background: var(--amber-soft); border-color: rgba(245,158,11,.55); }
  .feas-box.err { background: var(--red-soft); border-color: rgba(239,68,68,.6); }
  .feas-title { font-weight: 700; }
  .feas-sub { font-size: 10.5px; color: #cbd5e1; margin-top: 1px; }

  .export-bar { display: none; align-items: center; gap: 8px; flex-shrink: 0; }
  .export-bar.show { display: flex; }
  .prog-track { flex: 1; height: 8px; background: #0a0e12; border-radius: 99px; overflow: hidden; border: 1px solid var(--border); }
  .prog-fill { height: 100%; width: 0%; background: linear-gradient(90deg, var(--nv), var(--cyan)); transition: width .12s; }

  .media-bar { display: flex; align-items: center; gap: 7px; flex-wrap: wrap; flex-shrink: 0; }
  .play-main {
    padding: 7px 15px; border-radius: 7px; border: 1px solid var(--nv);
    background: var(--nv); color: #081102; font-size: 12px; font-weight: 800;
  }
  .play-main:hover { background: var(--nv-bright); }
  .step-group {
    display: inline-flex; border: 1px solid var(--border); border-radius: 7px;
    overflow: hidden; background: var(--panel);
  }
  .step-group button {
    border: none; border-right: 1px solid var(--border); background: transparent;
    padding: 6px 8px; font-size: 11px; font-weight: 600; color: var(--muted);
  }
  .step-group button:last-child { border-right: none; }
  .step-group button:hover { background: var(--card-hover); color: var(--text); }
  .time-readout { font-size: 11.5px; font-weight: 700; font-variant-numeric: tabular-nums; color: var(--muted); }
  .vol-pill {
    display: inline-flex; align-items: center; gap: 5px; padding: 3px 8px;
    border-radius: 7px; border: 1px solid var(--border); background: var(--panel);
  }

  .slowmo-bar {
    display: flex; align-items: center; gap: 7px; flex-wrap: wrap; flex-shrink: 0;
    padding-top: 7px; border-top: 1px solid var(--border);
  }
  .spd-seg {
    display: inline-flex; gap: 2px; padding: 2px; border-radius: 7px;
    border: 1px solid var(--border); background: var(--panel);
  }
  .spd-btn {
    font-size: 11px; font-weight: 700; padding: 4px 8px; border-radius: 5px;
    border: 1px solid transparent; background: transparent; color: var(--muted);
  }
  .spd-btn:hover { color: var(--text); background: var(--card-hover); }
  .spd-btn.active { background: var(--nv); border-color: var(--nv); color: #081102; }
  .preset-row .spd-btn { border-color: var(--border); background: var(--panel); }
  .preset-row .spd-btn.active { background: var(--nv); border-color: var(--nv); color: #081102; }
  .audio-badge {
    font-size: 10px; font-weight: 700; padding: 3px 8px; border-radius: 99px;
    background: var(--panel); border: 1px solid var(--border); color: var(--muted);
  }
  .audio-badge.wa { color: #bae6fd; border-color: var(--cyan); background: var(--cyan-soft); }

  button.btn {
    font-size: 11.5px; font-weight: 600; padding: 5px 10px; border-radius: 7px;
    border: 1px solid var(--border); background: var(--panel); color: var(--text); transition: .12s;
  }
  button.btn:hover:not(:disabled) { border-color: var(--nv); background: var(--card-hover); }
  button.btn:disabled { opacity: .42; cursor: default; }
  button.btn.nv { background: var(--nv); border-color: var(--nv); color: #081102; font-weight: 700; }
  button.btn.nv:hover:not(:disabled) { background: var(--nv-bright); }
  button.btn.cyan { background: var(--cyan-soft); border-color: var(--cyan); color: #e0f2fe; }
  button.btn.danger { background: var(--red-soft); border-color: var(--red); color: #fecaca; }
  button.btn.active { background: var(--nv-soft); border-color: var(--nv); color: #d9f99d; }

  .clips-rail {
    background: var(--card); border: 1px solid var(--border); border-radius: 11px;
    padding: 10px; display: flex; flex-direction: column; min-height: 0; overflow: hidden;
  }
  .rail-head { display: flex; align-items: center; justify-content: space-between; margin-bottom: 8px; gap: 6px; }
  .rail-title { font-size: 13px; font-weight: 700; display: flex; align-items: center; gap: 6px; }
  .count-badge {
    font-size: 10px; font-weight: 700; padding: 1px 7px; border-radius: 99px;
    background: var(--panel); border: 1px solid var(--border); color: var(--muted);
  }
  .clip-search { width: 100%; margin-bottom: 8px; }
  .clip-list { flex: 1; overflow-y: auto; display: flex; flex-direction: column; gap: 6px; padding-right: 2px; }
  .clip-item {
    padding: 8px 9px; border-radius: 8px; border: 1px solid var(--border);
    background: var(--panel); cursor: pointer; transition: .12s;
  }
  .clip-item:hover { border-color: #3c4a58; background: #161d23; }
  .clip-item.active { border-color: var(--nv); background: var(--nv-soft); }
  .clip-name { font-size: 12px; font-weight: 600; word-break: break-word; line-height: 1.25; }
  .clip-meta { font-size: 10.5px; color: var(--muted); margin-top: 5px; display: flex; align-items: center; justify-content: space-between; gap: 6px; }
  .clip-acts { display: flex; gap: 4px; opacity: .28; transition: opacity .12s; }
  .clip-item:hover .clip-acts, .clip-item.active .clip-acts, .clip-item.armed-card .clip-acts { opacity: 1; }
  .clip-acts button { font-size: 10px; padding: 2px 6px; }
  .clip-acts button.del-btn { min-width: 58px; text-align: center; }
  .clip-acts button.del-btn.armed { background: #dc2626; border-color: #f87171; color: #fff; font-weight: 700; }
  .clip-ren-row { display: flex; gap: 4px; margin-top: 5px; }
  .clip-ren-row input { flex: 1; min-width: 0; font-size: 11px; padding: 2px 6px; }
  .rail-empty { font-size: 12px; color: var(--muted); text-align: center; padding: 24px 10px; line-height: 1.5; }
)HTML";

    static constexpr const wchar_t* kCss4 = LR"HTML(
  .set-shell { max-width: 1160px; width: 100%; margin: 0 auto; display: grid; grid-template-columns: 210px minmax(0, 1fr); gap: 14px; align-items: start; }
  .set-nav { background: var(--card); border: 1px solid var(--border); border-radius: 11px; padding: 8px; display: flex; flex-direction: column; gap: 4px; position: sticky; top: 0; }
  .set-nav button {
    text-align: left; padding: 9px 11px; border-radius: 8px; border: 1px solid transparent;
    background: transparent; color: var(--muted); font-size: 12px; font-weight: 700; transition: .12s;
  }
  .set-nav button:hover { color: var(--text); background: var(--panel); }
  .set-nav button.active { color: #081102; background: var(--nv); }
  .set-panel { display: none; flex-direction: column; gap: 12px; }
  .set-panel.active { display: flex; }

  .grid-2 { display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 12px; }
  .card { background: var(--card); border: 1px solid var(--border); border-radius: 11px; padding: 14px; }
  .card h2 { font-size: 11px; text-transform: uppercase; letter-spacing: .7px; color: var(--nv-bright); margin-bottom: 10px; }
  .row { display: flex; align-items: center; justify-content: space-between; gap: 10px; margin-bottom: 8px; }
  .row:last-child { margin-bottom: 0; }
  .row label { font-size: 12px; color: var(--text); }
  .row select, .row input[type="number"], .row input[type="text"] { min-width: 175px; max-width: 240px; }
  .chk { display: flex; align-items: center; gap: 5px; font-size: 11.5px; color: var(--text); cursor: pointer; }
  input[type="checkbox"] { width: 14px; height: 14px; accent-color: var(--nv); cursor: pointer; }
  select, input[type="number"], input[type="text"] {
    background: var(--panel); color: var(--text); border: 1px solid var(--border);
    border-radius: 6px; padding: 4px 7px; font-size: 12px;
  }
  select:focus, input:focus { outline: none; border-color: var(--nv); }
  .preset-row { display: flex; gap: 5px; flex-wrap: wrap; margin-bottom: 8px; }

  details.adv-card { background: var(--card); border: 1px solid var(--border); border-radius: 11px; padding: 12px 14px; }
  details.adv-card summary {
    cursor: pointer; font-size: 11.5px; font-weight: 800; text-transform: uppercase;
    letter-spacing: .6px; color: var(--nv-bright); display: flex; justify-content: space-between; list-style: none;
  }
  details.adv-card .adv-body { margin-top: 12px; padding-top: 12px; border-top: 1px solid var(--border); }

  .vu-row { display: flex; align-items: center; gap: 8px; margin-bottom: 8px; font-size: 11px; }
  .vu-track { flex: 1; height: 8px; background: #0a0e12; border-radius: 99px; overflow: hidden; border: 1px solid var(--border); }
  .vu-fill { height: 100%; width: 0%; background: linear-gradient(90deg, var(--nv), #eab308 75%, var(--red)); }
  .vu-db { width: 52px; text-align: right; color: var(--muted); font-variant-numeric: tabular-nums; }
  table { width: 100%; border-collapse: collapse; font-size: 12px; }
  th, td { text-align: left; padding: 6px 7px; border-bottom: 1px solid var(--border); }
  th { color: var(--muted); font-weight: 600; }
  .stat { font-size: 11px; color: var(--muted); margin-top: 6px; line-height: 1.4; }
  .stat.warn { color: #fde68a; }
  .buf-modes { display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 8px; margin-bottom: 8px; }
  .buf-opt {
    text-align: left; padding: 9px 10px; border-radius: 8px; border: 1px solid var(--border);
    background: var(--panel); color: var(--text); cursor: pointer; transition: .13s;
    display: flex; flex-direction: column; gap: 4px;
  }
  .buf-opt:hover { border-color: #3c4a58; background: var(--card-hover); }
  .buf-opt.active { border-color: var(--nv); background: var(--nv-soft); box-shadow: inset 0 0 0 1px rgba(118,185,0,.25); }
  .buf-opt-head { display: flex; align-items: center; justify-content: space-between; gap: 6px; font-size: 12px; font-weight: 700; }
  .buf-badge {
    font-size: 9px; font-weight: 800; padding: 1px 6px; border-radius: 99px;
    text-transform: uppercase; letter-spacing: .3px; flex-shrink: 0;
    background: rgba(118,185,0,.2); border: 1px solid var(--nv); color: #d9f99d;
  }
  .buf-badge.cyan { background: var(--cyan-soft); border-color: var(--cyan); color: #bae6fd; }
  .buf-desc { font-size: 10.5px; color: #cbd5e1; line-height: 1.38; font-weight: 400; }
  .buf-meta { font-size: 10px; color: var(--muted); line-height: 1.32; }
  .buf-why {
    background: #0c1116; border: 1px solid var(--border); border-left: 3px solid var(--nv);
    border-radius: 6px; padding: 7px 9px; margin-bottom: 10px; font-size: 10.5px; color: #cbd5e1; line-height: 1.42;
  }
  .buf-why strong { color: var(--nv-bright); }
  .release-notes {
    margin-top: 8px; max-height: 140px; overflow-y: auto; white-space: pre-wrap;
    background: var(--panel); border: 1px solid var(--border); border-radius: 6px;
    padding: 8px; font-size: 11px; color: #cbd5e1; display: none;
  }
  .toast {
    position: fixed; bottom: 14px; left: 50%; transform: translateX(-50%);
    background: #0d1216; border: 1px solid var(--nv); color: var(--text);
    padding: 8px 15px; border-radius: 8px; font-size: 12px; font-weight: 600;
    display: none; box-shadow: 0 8px 24px rgba(0,0,0,.55); z-index: 9998;
  }
  .toast.error { border-color: var(--red); color: #fecaca; }
</style>
</head>
)HTML";

    static constexpr const wchar_t* kBody1 = LR"HTML(
<body>
<header>
  <div class="h-left">
    <div class="brand">
      <svg class="logo-svg" viewBox="0 0 64 64" aria-hidden="true">
        <defs>
          <linearGradient id="mfBg" x1="0" y1="0" x2="1" y2="1"><stop offset="0%" stop-color="#141d26"/><stop offset="100%" stop-color="#05080b"/></linearGradient>
          <linearGradient id="mfRim" x1="0" y1="0" x2="1" y2="1"><stop offset="0%" stop-color="#98ee10"/><stop offset="100%" stop-color="#283c4e"/></linearGradient>
          <linearGradient id="mfM" x1="0" y1="0" x2="1" y2="1"><stop offset="0%" stop-color="#c2ff1c"/><stop offset="100%" stop-color="#56aa00"/></linearGradient>
        </defs>
        <rect x="2.5" y="2.5" width="59" height="59" rx="13" fill="url(#mfBg)" stroke="url(#mfRim)" stroke-width="2.2"/>
        <path d="M9 17V9h8M47 9h8v8M9 47v8h8M47 55h8v-8" fill="none" stroke="#9cf216" stroke-width="2.4" stroke-linecap="square"/>
        <polygon points="12,49 17,15.5 25,15.5 32,33 39,15.5 47,15.5 52,49 43.2,49 40.5,28.5 32,48.5 23.5,28.5 20.8,49" fill="url(#mfM)"/>
        <polygon points="25,15.5 32,33 39,15.5 36.2,15.5 32,26.8 27.8,15.5" fill="#38d8ff"/>
      </svg>
      <div class="brand-text">
        <h1>MaxFrame<small>NVENC</small></h1>
        <span id="statusPill" class="pill">Idle</span>
      </div>
    </div>

    <div class="rel">
      <button id="btnTelemetry" type="button" class="tel-pill" onclick="togglePop('popTel')" title="Click for live capture stats &amp; quick capture target switcher">
        <span id="telDot" class="dot"></span>
        <span id="telTarget" class="target-pill">Auto-Lock Game</span>
        <span class="tel-mini">• <strong id="telFps">0.0</strong> FPS • <span id="telRam">RAM 0.0 MB</span></span>
        <span style="color:var(--muted);">▾</span>
      </button>
      <div id="popTel" class="popover pop-tel">
        <div class="pop-head"><span>Live Capture Telemetry</span><span id="telEnc" style="color:var(--nv-bright);">NVIDIA NVENC Ready</span></div>
        <div class="stat-grid">
          <div class="stat-box"><div class="slbl">Buffer</div><div id="telBufSec" class="sval">00:00 / 20:00</div></div>
          <div class="stat-box"><div class="slbl">Dropped</div><div id="telDrop" class="sval" style="color:var(--nv-bright);">0</div></div>
          <div class="stat-box"><div class="slbl">Storage</div><div id="telStoreShort" class="sval">RAM Ring</div></div>
        </div>
        <div style="display:flex;flex-direction:column;gap:5px;">
          <label for="captureTargetQuick" style="font-size:11px;color:var(--muted);">Capture Source (EAC-Safe)</label>
          <select id="captureTargetQuick" style="width:100%;" onchange="setCaptureTarget(this.value)"></select>
        </div>
        <div style="margin-top:9px;padding-top:8px;border-top:1px solid var(--border);display:flex;justify-content:space-between;font-size:10.5px;color:var(--muted);">
          <span id="telMode">Local • Zero Telemetry</span>
          <span>0% DLL Hooks</span>
        </div>
      </div>
    </div>
  </div>

  <div class="h-center">
    <button id="btnRep" class="cap-btn" onclick="send({cmd:'toggleReplay'})">
      <span class="dot"></span><span id="lblRep">Instant Replay</span>
      <span id="keyRep" class="cap-sub">Alt+Shift+F10</span>
    </button>
    <button id="btnDesktopCap" type="button" class="cap-btn" onclick="send({cmd:'toggleDesktopCapture'})" title="Game Only (default): Replay waits until a game launches. Desktop ON: Instant Replay can also record your desktop.">
      <span class="dot"></span><span id="lblDesktopCap">Game Only</span>
    </button>

    <div class="rel split-grp">
      <button id="btnSave" class="cap-btn" onclick="send({cmd:'saveReplay'})" disabled>
        <span class="dot"></span>Save Clip <span class="cap-sub">F10</span>
      </button>
      <button id="btnSaveMore" class="cap-btn" onclick="togglePop('popSaveMore')" title="More save &amp; bookmark actions">▾</button>
      <div id="popSaveMore" class="popover pop-menu">
        <button id="btnSave30" onclick="send({cmd:'saveReplay',lastSec:30});closePops()" disabled><span>Save Last 30s</span><span class="sub">Tail Clip</span></button>
        <button id="btnProxyDiscord" onclick="send({cmd:'saveDiscordProxy'});closePops()" disabled title="Zero-transcode 30s &lt;10MB clip from parallel 2nd NVENC engine, auto-copied to clipboard"><span>Instant Discord (30s)</span><span class="sub">&lt;10 MB Proxy</span></button>
        <button id="btnBookmark" onclick="send({cmd:'bookmark'});closePops()" disabled><span>Drop Bookmark</span><span class="sub">Alt+B</span></button>
      </div>
    </div>

    <button id="btnRec" class="cap-btn" onclick="send({cmd:'toggleRecord'})">
      <span class="dot"></span><span id="lblRec">Record</span>
      <span class="cap-sub">Alt+F9</span>
    </button>
  </div>

  <nav>
    <button id="navHome" class="active" onclick="showTab('home', this)">Studio</button>
    <button id="navSettings" onclick="showTab('settings', this)">Settings</button>
  </nav>
</header>
)HTML";

    static constexpr const wchar_t* kBody2 = LR"HTML(
<main>
  <section id="tab-home" class="tab active">
    <div class="stage-col">
      <div class="player-card">
        <div class="player-head">
          <div style="min-width:0;">
            <div id="previewTitle" class="player-title">No clip selected</div>
            <div id="previewMeta" class="player-sub">Select a clip from the right rail to play, trim, slow-mo, or share.</div>
          </div>
          <div style="display:flex;gap:5px;flex-shrink:0;">
            <button id="btnTheater" class="btn" onclick="toggleTheater()">Wide</button>
            <div class="rel">
              <button class="btn" onclick="togglePop('popClipMore')">More ▾</button>
              <div id="popClipMore" class="popover pop-menu" style="width:190px;">
                <button onclick="doCopy();closePops()"><span>Copy File</span></button>
                <button onclick="send({cmd:'openFolder'});closePops()"><span>Open Clips Folder</span></button>
                <button onclick="toggleFullscreen();closePops()"><span>Fullscreen</span><span class="sub">F</span></button>
              </div>
            </div>
          </div>
        </div>

        <div id="videoWrap" class="video-wrap">
          <video id="preview" controls preload="metadata" crossorigin="anonymous" ondblclick="toggleFullscreen()"></video>
          <div id="codecBanner" class="codec-banner">
            <strong>Cannot decode this clip in WebView2</strong>
            <span>Windows may be missing a codec extension for this legacy file. Export via Discord / Share to convert it to universal H.264 using native NVDEC/dav1d + NVENC.</span>
          </div>
          <div id="emptyStage" class="empty-stage">
            <strong>Your MaxFrame Clips Appear Here</strong>
            <span>Use <b>Instant Replay (Alt+Shift+F10)</b>, press <b>F10</b> to save a clip, or <b>Record (Alt+F9)</b>. Zero DLL hooks, zero accounts, 100% local.</span>
          </div>
        </div>

        <div id="timelineWrap" class="timeline-wrap" title="Click to seek, drag green handles to set In / Out trim points, click amber pins for highlights">
          <div id="tlRange" class="tl-range" style="left:0%;width:100%;"></div>
          <div id="tlChapters" class="tl-chapters"></div>
          <div id="tlPlayhead" class="tl-playhead" style="left:0%;"></div>
          <div id="tlHandleIn" class="tl-handle in" style="left:0%;">[</div>
          <div id="tlHandleOut" class="tl-handle out" style="left:100%;">]</div>
          <div class="tl-label"><span id="tlInLbl">IN 00:00.00</span><span id="tlOutLbl">OUT 00:00.00</span></div>
        </div>

        <div id="drawerTrim" class="drawer">
)HTML";

    static constexpr const wchar_t* kBody2b = LR"HTML(          <div class="drawer-head">
            <span class="drawer-title">Trim Clip</span>
            <div style="display:flex;gap:6px;align-items:center;">
              <button id="btnLoopTrim" class="btn" onclick="toggleLoopTrim()">Loop In→Out</button>
              <button class="btn" onclick="closeDrawers()">✕</button>
            </div>
          </div>
          <div class="drawer-row">
            <div class="trim-group">
              <label for="trimStart">In</label>
              <input id="trimStart" type="number" step="0.1" min="0" value="0" onchange="syncTimelineFromInputs()">
              <button class="btn" onclick="setTrimPoint('start')">Set</button>
            </div>
            <div class="trim-group">
              <label for="trimEnd">Out</label>
              <input id="trimEnd" type="number" step="0.1" min="0" value="0" onchange="syncTimelineFromInputs()">
              <button class="btn" onclick="setTrimPoint('end')">Set</button>
            </div>
            <label class="chk" title="Re-encodes only the leading partial GOP via NVDEC->NVENC for frame-accurate cuts"><input id="smartCutChk" type="checkbox" checked>Smart-Cut</label>
            <span class="spacer"></span>
            <button class="btn nv" onclick="doTrim()">Save Trimmed Clip</button>
          </div>
        </div>

        <div id="drawerExport" class="drawer">
          <div class="drawer-head">
            <span class="drawer-title" style="color:var(--cyan);">Discord / Social GPU Export</span>
            <button class="btn" onclick="closeDrawers()">✕</button>
          </div>
          <div id="exportFeasBox" class="feas-box ok">
            <div>
              <div id="exportFeasTitle" class="feas-title">Select a clip to check export fit</div>
              <div id="exportFeasSub" class="feas-sub">MaxFrame validates file-size feasibility upfront before encoding.</div>
            </div>
            <button id="btnAutoRange45" class="btn" style="display:none;flex-shrink:0;" onclick="autoSelectHighlightRange()">Auto-Select 45s Here</button>
          </div>
          <div class="drawer-row">
            <select id="exportSizeMb" style="min-width:116px;" title="Target output size" onchange="updateExportFeasibility()">
              <option value="8">8 MB</option>
              <option value="9.95" selected>10 MB Discord</option>
              <option value="25">25 MB</option>
              <option value="50">50 MB</option>
              <option value="100">100 MB</option>
            </select>
            <label class="chk" title="Export only the selected In/Out range"><input id="exportTrimOnly" type="checkbox" onchange="updateExportFeasibility()">Trim Range</label>
            <label class="chk" title="Center-crop to 9:16 vertical for Shorts/TikTok/Reels"><input id="exportVertical" type="checkbox">9:16 Vertical</label>
            <span class="spacer"></span>
            <button id="btnExport" class="btn cyan" onclick="doDiscord()">Export</button>
          </div>
        </div>

        <div id="exportBar" class="export-bar">
          <span id="exportLbl" style="font-size:11px;color:#bae6fd;min-width:116px;">Exporting...</span>
          <div class="prog-track"><div id="exportFill" class="prog-fill"></div></div>
          <button class="btn danger" onclick="send({cmd:'cancelExport'})">Cancel</button>
        </div>

        <div class="media-bar">
          <button id="btnPlayPause" class="play-main" onclick="togglePlayPause()">Play</button>
          <div class="step-group">
            <button onclick="stepSeconds(-5)" title="Back 5s">-5s</button>
            <button onclick="stepFrames(-1)" title="Previous Frame (,)">-1F</button>
            <button onclick="stepFrames(1)" title="Next Frame (.)">+1F</button>
            <button onclick="stepSeconds(5)" title="Forward 5s">+5s</button>
          </div>
          <span id="timeReadout" class="time-readout">00:00.00 / 00:00.00</span>
          <span class="spacer"></span>
          <div class="vol-pill">
            <button id="btnMute" class="btn" style="padding:3px 7px;border:none;background:transparent;" onclick="toggleMute()">Mute</button>
            <input id="volSlider" type="range" min="0" max="1" step="0.02" value="1" oninput="setVolume(Number(this.value))" style="width:72px;accent-color:var(--cyan);">
          </div>
          <button id="btnDrawerTrim" class="btn" onclick="toggleDrawer('drawerTrim','btnDrawerTrim')">✂ Trim</button>
          <button id="btnDrawerExport" class="btn cyan" onclick="toggleDrawer('drawerExport','btnDrawerExport')">↗ Discord / Share</button>
        </div>

        <div class="slowmo-bar">
          <span style="font-size:11px;font-weight:700;color:var(--muted);">Slow-Mo</span>
          <div class="spd-seg">
            <button class="spd-btn" data-spd="0.1" onclick="setSpeed(0.1)">0.1×</button>
            <button class="spd-btn" data-spd="0.25" onclick="setSpeed(0.25)">0.25×</button>
            <button class="spd-btn" data-spd="0.5" onclick="setSpeed(0.5)">0.5×</button>
            <button class="spd-btn" data-spd="0.75" onclick="setSpeed(0.75)">0.75×</button>
            <button class="spd-btn active" data-spd="1" onclick="setSpeed(1)">1×</button>
            <button class="spd-btn" data-spd="1.5" onclick="setSpeed(1.5)">1.5×</button>
            <button class="spd-btn" data-spd="2" onclick="setSpeed(2)">2×</button>
          </div>
          <span class="spacer"></span>
          <span id="audioModeBadge" class="audio-badge">Native Audio</span>
          <button id="btnSfxFocus" class="btn" title="Optional: emphasizes gunshots &amp; impacts while gently lowering background ambience in slow motion" onclick="toggleSfxFocus()">SFX Focus</button>
          <div class="rel">
            <button id="btnSpeedTune" class="btn" onclick="togglePop('popSpeed')"><span id="speedReadout">1.00×</span> Tune ▾</button>
            <div id="popSpeed" class="popover pop-speed">
              <div class="pop-head"><span>Fine Speed &amp; Audio Engine</span><span id="speedPopVal" style="color:var(--nv-bright);">1.00×</span></div>
              <input id="speedSlider" type="range" min="0.1" max="2.0" step="0.05" value="1" oninput="setSpeed(Number(this.value))" style="width:100%;accent-color:var(--nv);margin-bottom:10px;">
              <select id="pitchMode" onchange="setPitchMode(this.value)" style="width:100%;" title="Auto Cinema adapts by speed: Clean Pitch (0.7-2x), Lanczos4 Slow-Mo (0.42-0.69x), Bullet-Time SFX Engine (0.1-0.41x)">
                <option value="auto" selected>Auto Cinema (Adaptive)</option>
                <option value="keep">Natural Pitch (WSOLA)</option>
                <option value="deep">Pure Varispeed</option>
              </select>
            </div>
          </div>
        </div>
      </div>
    </div>

    <aside class="clips-rail">
      <div class="rail-head">
        <div class="rail-title">Your Clips <span id="clipCount" class="count-badge">0</span></div>
        <button class="btn" onclick="send({cmd:'refreshClips'})">Refresh</button>
      </div>
      <input id="clipSearch" class="clip-search" type="text" placeholder="Filter clips..." oninput="renderClips()">
      <div id="clipList" class="clip-list"></div>
    </aside>
  </section>
)HTML";

    static constexpr const wchar_t* kBody3 = LR"HTML(
  <section id="tab-settings" class="tab">
    <div class="set-shell">
      <aside class="set-nav">
        <button id="snav-video" class="active" onclick="showSetCat('video', this)">Capture &amp; Replay</button>
        <button id="snav-audio" onclick="showSetCat('audio', this)">Audio &amp; Mic DSP</button>
        <button id="snav-storage" onclick="showSetCat('storage', this)">Storage &amp; Behavior</button>
        <button id="snav-hw" onclick="showSetCat('hw', this)">Hardware &amp; Updates</button>
      </aside>

      <div>
        <div id="sp-video" class="set-panel active">
          <div class="card">
            <h2>Essential Capture &amp; Codec</h2>
            <div class="preset-row">
              <button class="btn nv" onclick="applyPerfPreset('gaming')" title="Pure fixed-function NVENC ASIC: 1-Pass, 0% CUDA/3D usage, DXGI DDA, Overlay OFF">⚡ Zero-Latency Gaming (0% 3D)</button>
              <button class="btn" onclick="applyPerfPreset('quality')" title="Higher compression efficiency using CUDA Lookahead + Spatial/Temporal AQ + 2-Pass">Archival Quality (Uses CUDA)</button>
            </div>
            <div class="grid-2">
              <div>
                <div class="row"><label>Target Monitor</label><select id="monitorIndex" onchange="save()"></select></div>
                <div class="row"><label>Capture Source (EAC-Safe)</label><select id="captureTarget" onchange="setCaptureTarget(this.value)"></select></div>
                <div class="row"><label>Output Resolution</label>
                  <select id="outputHeight" onchange="save()">
                    <option value="0">Native Monitor Resolution</option>
                    <option value="1440">1440p (2560×1440)</option>
                    <option value="1080">1080p (1920×1080)</option>
                    <option value="720">720p (1280×720)</option>
                  </select>
                </div>
              </div>
              <div>
                <div class="row"><label>Frame Rate</label>
                  <select id="fps" onchange="save()">
                    <option value="30">30 FPS</option>
                    <option value="59.94">59.94 FPS (NTSC)</option>
                    <option value="60">60 FPS</option>
                    <option value="120">120 FPS</option>
                    <option value="144">144 FPS</option>
                    <option value="240">240 FPS</option>
                  </select>
                </div>
                <div class="row"><label>Codec</label>
                  <select id="codec" onchange="save()">
                    <option value="auto">Auto (AV1 → HEVC → H.264)</option>
                    <option value="av1">AV1 (Best Quality / Size)</option>
                    <option value="hevc">HEVC / H.265 (10-bit Ready)</option>
                    <option value="h264">H.264 (Universal)</option>
                  </select>
                </div>
                <div class="row"><label>Capture Mouse Cursor</label><input id="captureCursor" type="checkbox" checked onchange="save()"></div>
                <div class="row"><label>Record Desktop (When No Game)</label><input id="recordDesktop" type="checkbox" onchange="save()"></div>
              </div>
            </div>
          </div>

          <div class="card">
            <h2>Instant Replay Buffer</h2>
            <input id="replayStorageMode" type="hidden" value="ram">
            <div class="buf-modes">
              <button id="optBufRam" type="button" class="buf-opt active" onclick="setReplayStorageMode('ram')">
                <div class="buf-opt-head"><span>RAM Ring Buffer</span><span class="buf-badge">Default • 0% Wear</span></div>
                <div class="buf-desc">Holds compressed NVENC packets strictly in system RAM and writes to your drive <b>only once</b> when you press Save (F10).</div>
                <div class="buf-meta">Zero continuous SSD wear (~15–25 GB/hr saved), zero background disk I/O while games stream textures, &lt;1 ms save snapshots, and auto-trims if free RAM drops below 1 GiB.</div>
              </button>
              <button id="optBufDisk" type="button" class="buf-opt" onclick="setReplayStorageMode('disk')">
                <div class="buf-opt-head"><span>SSD Disk Cache</span><span class="buf-badge cyan">Optional • Low RAM</span></div>
                <div class="buf-desc">Coalesces ~4s (or 16 MiB) keyframe chunks into single sequential low-I/O-priority SSD writes (~10–20 MB RAM) and auto-deletes them on stop/exit.</div>
                <div class="buf-meta">Built for 8–16 GB RAM PCs running memory-heavy games, or ultra-long 30–60 min high-bitrate replay windows without using system RAM.</div>
              </button>
            </div>
            <div class="buf-why">
              <strong>Why MaxFrame offers both (unlike NVIDIA App):</strong> NVIDIA App / ShadowPlay hardcodes continuous SSD disk buffering (~15–25 GB/hr) so 20-min replays work on older low-RAM PCs—with no option to switch to RAM. MaxFrame defaults to zero-wear RAM for modern gaming rigs while letting you opt into SSD caching anytime.
            </div>
            <div class="row"><label>Replay Window (sec, up to 60m)</label><input id="replayWindowSec" type="number" min="15" max="3600" value="1200" onchange="save();updateRamEstimate();"></div>
            <div class="preset-row">
              <button class="spd-btn" data-rsec="30" onclick="setReplayPreset(30)">30s</button>
              <button class="spd-btn" data-rsec="60" onclick="setReplayPreset(60)">1m</button>
              <button class="spd-btn" data-rsec="120" onclick="setReplayPreset(120)">2m</button>
              <button class="spd-btn" data-rsec="300" onclick="setReplayPreset(300)">5m</button>
              <button class="spd-btn" data-rsec="600" onclick="setReplayPreset(600)">10m</button>
              <button class="spd-btn active" data-rsec="1200" onclick="setReplayPreset(1200)">20m</button>
              <button class="spd-btn" data-rsec="1800" onclick="setReplayPreset(1800)">30m</button>
              <button class="spd-btn" data-rsec="3600" onclick="setReplayPreset(3600)">60m</button>
            </div>
            <div id="ramCapRow" class="row"><label>Max RAM Cap (MiB)</label>
              <div style="display:flex;gap:5px;">
                <input id="maxRamMb" type="number" min="128" max="16384" step="128" value="4096" style="min-width:96px;width:96px;" onchange="save();updateRamEstimate();">
                <button class="btn" onclick="autoSizeRamCap()">Auto-Size</button>
              </div>
            </div>
            <div id="diskCapRow" class="row" style="display:none;"><label>Max SSD Cache Cap (MiB)</label>
              <div style="display:flex;gap:5px;">
                <input id="maxDiskMb" type="number" min="256" max="65536" step="256" value="8192" style="min-width:96px;width:96px;" onchange="save();updateRamEstimate();">
                <button class="btn" onclick="autoSizeDiskCap()">Auto-Size</button>
              </div>
            </div>
            <div id="diskDirRow" class="row" style="display:none;"><label>SSD Temp Cache Folder</label>
              <div style="display:flex;gap:5px;align-items:center;">
                <span id="replayDiskDirText" style="font-size:11px;color:var(--muted);max-width:135px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;"></span>
                <button class="btn" onclick="send({cmd:'pickReplayDiskFolder'})">Change</button>
                <button class="btn" onclick="send({cmd:'resetReplayDiskFolder'})" title="Reset to default MaxFrame ReplayCache folder">Default</button>
              </div>
            </div>
            <div id="ramEstimate" class="stat"></div>
            <div class="row"><label>Clear Buffer on Save</label><input id="resetOnSave" type="checkbox" onchange="save()"></div>
          </div>
)HTML";

    static constexpr const wchar_t* kBody4 = LR"HTML(
          <details class="adv-card">
            <summary><span>Advanced NVENC Pro &amp; Color Pipeline (All 19 Expert Controls)</span><span>Expand ▾</span></summary>
            <div class="adv-body grid-2">
              <div>
                <div class="row"><label>Capture Backend</label>
                  <select id="captureMode" onchange="save()">
                    <option value="dda" selected>DXGI DDA (Zero-Latency Direct Flip)</option>
                    <option value="wgc">WGC (DRM-Safe / Frame Gen)</option>
                  </select>
                </div>
                <div class="row"><label>Frame Pacing Mode</label>
                  <select id="timingMode" onchange="save()">
                    <option value="cfr">CFR (Constant Frame Rate — NLE Ready)</option>
                    <option value="vrr">VRR / G-SYNC Native VFR (Zero Duplicates)</option>
                  </select>
                </div>
                <div class="row"><label>GPU Downscale Filter</label>
                  <select id="scaleFilter" onchange="save()">
                    <option value="auto">Auto (4×4 Lanczos2 Downscale / 1:1 Fast)</option>
                    <option value="lanczos2">Lanczos2 4×4 (Sharpest)</option>
                    <option value="bilinear">Bilinear (Fastest)</option>
                  </select>
                </div>
                <div class="row"><label>10-Bit SDR Color (P010 BT.709)</label><input id="tenBitSdr" type="checkbox" onchange="save()"></div>
                <div class="row"><label>HDR10 Capture</label>
                  <select id="hdrMode" onchange="save()">
                    <option value="auto">Auto (Match Monitor)</option>
                    <option value="off">Off (Always SDR)</option>
                    <option value="on">Force FP16 HDR</option>
                  </select>
                </div>
                <div class="row"><label>HDR→SDR Tone Map</label>
                  <select id="toneMap" onchange="save()">
                    <option value="bt2390">BT.2390 (Broadcast Reference)</option>
                    <option value="mobius">Mobius (Balanced)</option>
                    <option value="hable">Hable / Filmic</option>
                    <option value="reinhard">Reinhard (Simple)</option>
                    <option value="none">None (Native 10-bit P010 HDR10)</option>
                  </select>
                </div>
                <div class="row"><label>NVENC Preset</label>
                  <select id="nvencPreset" onchange="save()">
                    <option value="p1">P1 (Fastest)</option>
                    <option value="p2">P2 (Faster)</option>
                    <option value="p3">P3 (Fast)</option>
                    <option value="p4" selected>P4 (Balanced Pure ASIC)</option>
                    <option value="p5">P5 (Quality)</option>
                    <option value="p6">P6 (Higher Quality)</option>
                    <option value="p7">P7 (Slowest / Best)</option>
                  </select>
                </div>
                <div class="row"><label>NVENC Tuning (SDK 13.1)</label>
                  <select id="nvencTuning" onchange="save()">
                    <option value="hq">High Quality (HQ)</option>
                    <option value="uhq">Ultra High Quality (UHQ — Blackwell/Ada)</option>
                    <option value="ll">Low Latency (LL)</option>
                    <option value="ull">Ultra Low Latency (ULL)</option>
                  </select>
                </div>
                <div class="row"><label>Multi-Pass Mode</label>
                  <select id="nvencMultipass" onchange="save()">
                    <option value="disabled" selected>Single-Pass (Pure ASIC — Lowest Power)</option>
                    <option value="qres">Two-Pass Quarter-Res (Higher Quality)</option>
                    <option value="fullres">Two-Pass Full-Res (Max Quality)</option>
                  </select>
                </div>
              </div>
              <div>
                <div class="row"><label>Rate Control</label>
                  <select id="rateControl" onchange="save()">
                    <option value="vbr">Peak-Constrained VBR</option>
                    <option value="cqp">Constant QP (Quality)</option>
                    <option value="cbr">CBR (Constant Bitrate)</option>
                  </select>
                </div>
                <div class="row"><label>CQP Quality (lower = sharper)</label><input id="cqpQp" type="number" min="12" max="40" value="20" onchange="save()"></div>
                <div class="row"><label>Bitrate (kbps, 0 = Auto)</label><input id="bitrateKbps" type="number" min="0" max="200000" value="0" onchange="save()"></div>
                <div class="row"><label>B-Frames (0 = Lowest Latency)</label><input id="bFrames" type="number" min="0" max="7" value="0" onchange="save()"></div>
                <div class="row"><label>Lookahead Frames (0 = Off / 0% CUDA)</label><input id="lookaheadFrames" type="number" min="0" max="31" value="0" onchange="save()"></div>
                <div class="row"><label>Lookahead Level (when LA &gt; 0)</label>
                  <select id="lookaheadLevel" onchange="save()">
                    <option value="0" selected>Level 0 (Fastest)</option>
                    <option value="1">Level 1</option>
                    <option value="2">Level 2</option>
                    <option value="3">Level 3 (Heavy CUDA)</option>
                    <option value="15">Auto (NVENC 13+)</option>
                  </select>
                </div>
                <div class="row"><label>Blackwell Temporal Filter (TF=4)</label><input id="temporalFilter" type="checkbox" onchange="save()"></div>
                <div class="row"><label>Competitive ROI QP Map (Crosshair/HUD)</label><input id="roiCompetitiveMode" type="checkbox" onchange="save()"></div>
                <div class="row"><label>Spatial AQ (Uses GPU CUDA)</label><input id="spatialAq" type="checkbox" onchange="save()"></div>
                <div class="row"><label>Temporal AQ (Uses GPU CUDA)</label><input id="temporalAq" type="checkbox" onchange="save()"></div>
                <div class="row"><label>Split-Frame Multi-NVENC (4K120+)</label><input id="splitFrameAuto" type="checkbox" onchange="save()"></div>
              </div>
            </div>
          </details>
        </div>
)HTML";

    static constexpr const wchar_t* kBody5 = LR"HTML(
        <div id="sp-audio" class="set-panel">
          <div class="grid-2">
            <div class="card">
              <h2>Multi-Track WASAPI Routing</h2>
              <div class="row"><label>Track 1: Master Mix (Soft Limiter)</label><input id="audioMaster" type="checkbox" checked onchange="save()"></div>
              <div class="row"><label>System Audio (PC Sounds)</label><input id="audioSystem" type="checkbox" checked onchange="save()"></div>
              <div class="row"><label>System Output Device (Locked ID)</label><select id="audioSystemId" onchange="save()"><option value="">Default Playback Device</option></select></div>
              <div class="row"><label>Record Microphone</label><input id="audioMic" type="checkbox" checked onchange="save()"></div>
              <div class="row"><label>Microphone Device (Locked ID)</label><select id="audioMicId" onchange="save()"><option value="">Default Capture Mic</option></select></div>
              <div class="row"><label>Audio Codec</label>
                <select id="audioCodec" onchange="save()">
                  <option value="aac">AAC-LC (Universal MP4 / Discord)</option>
                  <option value="flac">FLAC Lossless (RFC 9639 Bit-Perfect)</option>
                </select>
              </div>
              <div class="row"><label>AAC-LC Bitrate</label>
                <select id="audioBitrateKbps" onchange="save()">
                  <option value="128">128 kbps</option>
                  <option value="192" selected>192 kbps (Recommended)</option>
                  <option value="256">256 kbps</option>
                  <option value="320">320 kbps</option>
                </select>
              </div>
              <div class="row"><label>Include Only App (.exe)</label><select id="includeExe" onchange="save()"><option value="">Disabled</option></select></div>
              <div class="row"><label>Exclude App (.exe)</label><select id="excludeExe" onchange="save()"><option value="">Disabled</option></select></div>
              <div class="row">
                <button class="btn" onclick="send({cmd:'refreshProcesses'})">Refresh Apps</button>
                <button id="btnMicMute" class="btn" onclick="send({cmd:'toggleMicMute'})">Mute Mic (Alt+M)</button>
              </div>
              <div style="margin-top:10px;">
                <div class="vu-row"><span style="width:46px;">System</span><div class="vu-track"><div id="vuSys" class="vu-fill"></div></div><span id="dbSys" class="vu-db">-96 dB</span></div>
                <div class="vu-row"><span style="width:46px;">Mic</span><div class="vu-track"><div id="vuMic" class="vu-fill"></div></div><span id="dbMic" class="vu-db">-96 dB</span></div>
              </div>
            </div>

            <div class="card">
              <h2>Mic DSP Studio</h2>
              <div class="row"><label>Input Gain (dB)</label><input id="dspGainDb" type="number" min="-24" max="24" step="1" value="0" onchange="save()"></div>
              <div class="row"><label>Mono XLR Downmix (L+R)</label><input id="dspMono" type="checkbox" onchange="save()"></div>
              <div class="row"><label>80 Hz High-Pass Rumble Filter</label><input id="dspHpf" type="checkbox" checked onchange="save()"></div>
              <div class="row"><label>256-pt STFT Spectral FFT Denoiser</label><input id="dspNs" type="checkbox" onchange="save()"></div>
              <div class="row"><label>Noise Gate</label><input id="dspGate" type="checkbox" onchange="save()"></div>
              <div class="row"><label>Gate Threshold (dB)</label><input id="dspGateDb" type="number" min="-80" max="-10" step="1" value="-42" onchange="save()"></div>
              <div class="row"><label>3:1 Voice Compressor</label><input id="dspComp" type="checkbox" checked onchange="save()"></div>
              <div class="row"><label>Push-to-Talk Mode</label><div style="display:flex;align-items:center;gap:8px;"><span id="pttBadge" class="audio-badge" style="display:none;">PTT: GATED</span><input id="dspPtt" type="checkbox" onchange="save()"></div></div>
              <div class="row"><label>Push-to-Talk Key</label>
                <select id="pttKey" onchange="save()">
                  <option value="V">V</option>
                  <option value="CAPS">Caps Lock</option>
                  <option value="LALT">Left Alt</option>
                  <option value="TILDE">~ (Tilde)</option>
                  <option value="MOUSE4">Mouse 4</option>
                  <option value="MOUSE5">Mouse 5</option>
                </select>
              </div>
              <div class="stat">All tracks capture at 48 kHz with QPC PI clock-drift lock (&lt; 2 ms drift over 2 hours) and save by executable name &amp; device ID.</div>
            </div>
          </div>
        </div>
)HTML";

    static constexpr const wchar_t* kBody5b = LR"HTML(
        <div id="sp-storage" class="set-panel">
          <div class="card">
            <h2>Behavior &amp; Storage</h2>
            <div class="grid-2">
              <div>
                <div class="row"><label>Clips Folder</label>
                  <div style="display:flex;gap:5px;align-items:center;">
                    <span id="clipsDirText" style="font-size:11px;color:var(--muted);max-width:155px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;"></span>
                    <button class="btn" onclick="send({cmd:'pickFolder'})">Change</button>
                  </div>
                </div>
                <div class="row"><label>Storage Quota (GB, 0 = Off)</label><input id="maxClipsGb" type="number" min="0" max="5000" step="1" value="0" onchange="save()"></div>
                <div class="row"><label>On-Screen Status HUD (Off = Best FPS)</label><input id="hudEnabled" type="checkbox" onchange="save()"></div>
                <div class="row"><label>Audible Feedback Chimes</label><input id="chimesEnabled" type="checkbox" checked onchange="save()"></div>
                <div class="row"><label>Auto-Detect Foreground Games</label><input id="autoDetectGames" type="checkbox" checked onchange="save()"></div>
                <div class="row"><label>Auto-Start Replay on Game</label><input id="autoStartReplayOnGame" type="checkbox" onchange="save()"></div>
              </div>
              <div>
                <div class="row"><label>OBS-Class Hybrid MP4 (Crash-Safe → Classic)</label><input id="hybridMp4" type="checkbox" checked onchange="save()"></div>
                <div class="row"><label>Dual-NVENC Instant Discord Proxy (&lt;10 MB)</label><input id="instantDiscordProxy" type="checkbox" onchange="save()"></div>
                <div class="row"><label>Smart Auto-Highlights (100% Local)</label>
                  <select id="autoHighlightMode" onchange="save()">
                    <option value="off">Off</option>
                    <option value="low">Low (Clutch Moments Only)</option>
                    <option value="balanced">Balanced (Action + Audio Peaks)</option>
                    <option value="high">High (Frequent Highlights)</option>
                  </select>
                </div>
                <div class="row"><label>Start with Windows (Tray)</label><input id="startWithWindows" type="checkbox" checked onchange="save()"></div>
                <div class="row"><label>Auto-Start Replay on Launch</label><input id="autoStartReplayOnLaunch" type="checkbox" onchange="save()"></div>
              </div>
            </div>
          </div>
        </div>

        <div id="sp-hw" class="set-panel">
          <div class="grid-2">
            <div class="card">
              <h2>NVIDIA GPUs &amp; Monitors</h2>
              <table id="gpuTable"><thead><tr><th>GPU</th><th>Vendor</th><th>VRAM</th></tr></thead><tbody></tbody></table>
              <table id="monTable" style="margin-top:12px;"><thead><tr><th>Display</th><th>Mode</th><th>HDR / Link</th></tr></thead><tbody></tbody></table>
            </div>
            <div class="card">
              <h2>NVENC / NVDEC &amp; Updates</h2>
              <table id="encTable"><thead><tr><th>Codec</th><th>B-Frames</th><th>Details</th></tr></thead><tbody></tbody></table>
              <div id="gateInfo" class="stat"></div>
              <div class="row" style="margin-top:12px;">
                <button class="btn nv" onclick="send({cmd:'checkUpdate'})">Check GitHub Releases</button>
                <button id="btnOpenRelease" class="btn cyan" style="display:none;" onclick="openUpdateUrl()">Open Release</button>
              </div>
              <div id="updateStatus" class="stat">Manual check only — zero background telemetry.</div>
              <div id="releaseNotes" class="release-notes"></div>
            </div>
          </div>
        </div>
      </div>
    </div>
  </section>
</main>
<div id="toast" class="toast"></div>
)HTML";

    static constexpr const wchar_t* kScript1 = LR"HTML(
<script>
let selectedClip = '';
let selectedClipUrl = '';
let selectedClipBytes = 0;
let clipItems = [];
let playbackSpeed = 1.0;
let pitchMode = 'auto';
let sfxFocus = false;
let updatingPreviewAudio = false;
let isMuted = false;
let volLevel = 1.0;
let loopTrim = false;
let theaterMode = false;
let totalRamGb = 16;
let currentFps = 60;
let primaryMon = { width: 1920, height: 1080, hz: 60 };
let savedMonitorIndex = 0;
let savedCaptureTarget = 'auto_game';
let cachedProcItems = [];
let probedRecCodec = 'av1';
let currentReplayWinSec = 1200;
let pendingDeleteClip = '';
let pendingDeleteTimer = null;
let renamingClip = '';
let pendingSelectAfterRename = '';
let clipsLoaded = false;
let probeLoaded = false;
let procsLoaded = false;
let savedMicId = '';
let savedSystemId = '';
let savedIncludeExe = '';
let savedExcludeExe = '';
let updateRepoUrl = '';
let dragHandle = null;
let currentChapters = [];
let activeTab = 'home';
let activeSetCat = 'video';
let exportInProgress = false;

let waCtx = null, waNode = null, waWorkletReady = false, waWorkletLoading = null, waLastErr = '';
let waStartGen = 0, waStartInFlight = false, waSyncTimer = null, waFetchCtrl = null, waFetchInFlight = false;
let waFetchPromise = null, waFetchMeta = { clip: '', startSec: 0, endSec: 0 };
let waCache = { clip: '', startSec: 0, endSec: 0, sampleRate: 48000, frames: 0, reqId: 0 };
let waQaResolver = null;
const WA_WIN_SEC = 45.0;

function send(obj) {
  if (window.chrome && window.chrome.webview) {
    window.chrome.webview.postMessage(JSON.stringify(obj));
  }
}

function closePops(exceptId) {
  document.querySelectorAll('.popover.open').forEach(p => { if (p.id !== exceptId) p.classList.remove('open'); });
}
function togglePop(id) {
  const p = document.getElementById(id);
  if (!p) return;
  const will = !p.classList.contains('open');
  closePops(will ? id : null);
  p.classList.toggle('open', will);
}
function closeDrawers() {
  ['drawerTrim', 'drawerExport'].forEach(i => { const d = document.getElementById(i); if (d) d.classList.remove('open'); });
  ['btnDrawerTrim', 'btnDrawerExport'].forEach(i => { const b = document.getElementById(i); if (b) b.classList.remove('active'); });
}
function toggleDrawer(did, bid) {
  const d = document.getElementById(did);
  if (!d) return;
  const will = !d.classList.contains('open');
  closeDrawers();
  if (will) {
    d.classList.add('open');
    const b = document.getElementById(bid);
    if (b) b.classList.add('active');
    if (did === 'drawerExport') updateExportFeasibility();
  }
}

function showTab(id, btn) {
  closePops();
  activeTab = id;
  document.querySelectorAll('.tab').forEach(t => t.classList.remove('active'));
  document.querySelectorAll('nav button').forEach(b => b.classList.remove('active'));
  const t = document.getElementById('tab-' + id);
  if (t) t.classList.add('active');
  if (btn) btn.classList.add('active');
}
function showSetCat(cat, btn) {
  activeSetCat = cat;
  document.querySelectorAll('.set-panel').forEach(p => p.classList.remove('active'));
  document.querySelectorAll('.set-nav button').forEach(b => b.classList.remove('active'));
  const p = document.getElementById('sp-' + cat);
  if (p) p.classList.add('active');
  if (btn) btn.classList.add('active');
}

function toast(text, isErr) {
  const el = document.getElementById('toast');
  el.textContent = text;
  el.className = 'toast' + (isErr ? ' error' : '');
  el.style.display = 'block';
  clearTimeout(window._t);
  window._t = setTimeout(() => { el.style.display = 'none'; }, 3800);
}

function fmtBytes(b) { return b >= 1073741824 ? ((b / 1073741824).toFixed(2) + ' GiB') : ((b / 1048576).toFixed(2) + ' MiB'); }
function fmtTime(sec) {
  if (!isFinite(sec) || sec < 0) sec = 0;
  const m = Math.floor(sec / 60);
  return String(m).padStart(2, '0') + ':' + (sec - m * 60).toFixed(2).padStart(5, '0');
}
function fmtMmSs(sec) {
  if (!isFinite(sec) || sec < 0) sec = 0;
  const tot = Math.floor(sec);
  return String(Math.floor(tot / 60)).padStart(2, '0') + ':' + String(tot % 60).padStart(2, '0');
}

function el(tag, cls, txt) {
  const n = document.createElement(tag);
  if (cls) n.className = cls;
  if (txt !== undefined) n.textContent = txt;
  return n;
}

function save() {
  if (probeLoaded) {
    savedMicId = audioMicId.value;
    savedSystemId = audioSystemId.value;
    savedMonitorIndex = Number(monitorIndex.value || 0);
  }
  if (procsLoaded) {
    savedIncludeExe = includeExe.value;
    savedExcludeExe = excludeExe.value;
  }
  currentFps = Number(fps.value) || 60;
  send({
    cmd: 'saveSettings',
    captureMode: captureMode.value,
    captureTarget: savedCaptureTarget,
    monitorIndex: probeLoaded ? Number(monitorIndex.value || 0) : savedMonitorIndex,
    outputHeight: Number(outputHeight.value || 0),
    captureCursor: captureCursor.checked,
    codec: codec.value,
    nvencPreset: nvencPreset.value,
    nvencTuning: nvencTuning.value,
    nvencMultipass: nvencMultipass.value,
    scaleFilter: scaleFilter.value,
    timingMode: timingMode.value,
    rateControl: rateControl.value,
    cqpQp: Number(cqpQp.value || 20),
    fps: fps.value,
    bitrateKbps: Number(bitrateKbps.value || 0),
    bFrames: (bFrames.value === '' ? 0 : Number(bFrames.value)),
    spatialAq: spatialAq.checked,
    temporalAq: temporalAq.checked,
    lookaheadFrames: (lookaheadFrames.value === '' ? 0 : Number(lookaheadFrames.value)),
    lookaheadLevel: Number(lookaheadLevel.value ?? 0),
    temporalFilter: temporalFilter.checked,
    roiCompetitiveMode: roiCompetitiveMode.checked,
    tenBitSdr: tenBitSdr.checked,
    splitFrameAuto: splitFrameAuto.checked,
    hybridMp4: hybridMp4.checked,
    instantDiscordProxy: instantDiscordProxy.checked,
    autoHighlightMode: autoHighlightMode.value,
    hdrMode: hdrMode.value,
    toneMap: toneMap.value,
    replayStorageMode: replayStorageMode.value || 'ram',
    replayWindowSec: Number(replayWindowSec.value || 60),
    maxRamMb: Number(maxRamMb.value || 2048),
    maxDiskMb: Number(maxDiskMb.value || 8192),
    resetOnSave: resetOnSave.checked,
    chimesEnabled: chimesEnabled.checked,
    hudEnabled: hudEnabled.checked,
    autoDetectGames: autoDetectGames.checked,
    recordDesktop: recordDesktop.checked,
    autoStartReplayOnGame: autoStartReplayOnGame.checked,
    startWithWindows: startWithWindows.checked,
    autoStartReplayOnLaunch: autoStartReplayOnLaunch.checked,
    maxClipsGb: Number(maxClipsGb.value || 0),
    audioMaster: audioMaster.checked,
    audioSystem: audioSystem.checked,
    audioSystemId: probeLoaded ? audioSystemId.value : savedSystemId,
    audioMic: audioMic.checked,
    audioMicId: probeLoaded ? audioMicId.value : savedMicId,
    audioBitrateKbps: Number(audioBitrateKbps.value || 192),
    audioCodec: audioCodec.value,
    includeExe: procsLoaded ? includeExe.value : savedIncludeExe,
    excludeExe: procsLoaded ? excludeExe.value : savedExcludeExe,
    pttKey: pttKey.value || 'V',
    micDsp: {
      gainDb: Number(dspGainDb.value || 0),
      monoDownmix: dspMono.checked,
      highPass80Hz: dspHpf.checked,
      noiseSuppress: dspNs.checked,
      noiseGate: dspGate.checked,
      gateThresholdDb: Number(dspGateDb.value || -42),
      compressor: dspComp.checked,
      pushToTalk: dspPtt.checked
    }
  });
}
)HTML";

    static constexpr const wchar_t* kScript1b = LR"HTML(
function applyPerfPreset(mode) {
  if (mode === 'gaming') {
    captureMode.value = 'dda';
    nvencPreset.value = 'p5';
    nvencTuning.value = 'hq';
    nvencMultipass.value = 'disabled';
    bFrames.value = 0;
    lookaheadFrames.value = 0;
    lookaheadLevel.value = '0';
    spatialAq.checked = false;
    temporalAq.checked = false;
    temporalFilter.checked = false;
    roiCompetitiveMode.checked = true;
    tenBitSdr.checked = true;
    splitFrameAuto.checked = false;
    instantDiscordProxy.checked = false;
    hudEnabled.checked = false;
    toast('Applied Zero-Latency Gaming (Pure ASIC P5, 10-bit SDR, ROI Focus, 0% CUDA)');
  } else {
    nvencPreset.value = 'p5';
    nvencTuning.value = 'hq';
    nvencMultipass.value = 'qres';
    bFrames.value = 2;
    lookaheadFrames.value = 8;
    lookaheadLevel.value = '15';
    spatialAq.checked = true;
    temporalAq.checked = true;
    toast('Applied Archival Quality preset (uses GPU CUDA for AQ/Lookahead)');
  }
  save();
}

function setDbBar(fillEl, lblEl, db) {
  const v = (isFinite(db) ? db : -96);
  const pct = Math.max(0, Math.min(100, ((v + 60) / 60) * 100));
  fillEl.style.width = pct.toFixed(1) + '%';
  lblEl.textContent = v <= -90 ? '-∞ dB' : (v.toFixed(0) + ' dB');
}

function calcReplayEstMb() {
  const win = Math.max(15, Number(replayWindowSec.value || 1200));
  const outH = Number(outputHeight.value || 0);
  const w = (outH > 0 && outH < primaryMon.height) ? Math.round(outH * (primaryMon.width / primaryMon.height)) : primaryMon.width;
  const h = (outH > 0 && outH < primaryMon.height) ? outH : primaryMon.height;
  const scale = (w * h) / (3840 * 2160);
  const effCodec = (codec.value === 'auto') ? probedRecCodec : codec.value;
  const base = effCodec === 'av1' ? 32000 : effCodec === 'hevc' ? 40000 : 60000;
  const kbps = Number(bitrateKbps.value || 0) > 0
    ? Number(bitrateKbps.value)
    : Math.max(4000, Math.round(base * Math.pow(scale * (currentFps / 60), 0.85)));
  const estMb = Math.ceil((kbps * win) / 8192 * 1.2);
  return { win, kbps, effCodec, estMb };
}
function syncReplayStorageUi() {
  const isDisk = (replayStorageMode.value === 'disk');
  optBufRam.classList.toggle('active', !isDisk);
  optBufDisk.classList.toggle('active', isDisk);
  ramCapRow.style.display = isDisk ? 'none' : 'flex';
  diskCapRow.style.display = isDisk ? 'flex' : 'none';
  diskDirRow.style.display = isDisk ? 'flex' : 'none';
  updateRamEstimate();
}
function setReplayStorageMode(mode) {
  replayStorageMode.value = (mode === 'disk') ? 'disk' : 'ram';
  syncReplayStorageUi();
  save();
  toast(mode === 'disk'
    ? 'Replay Buffer set to SSD Disk Cache (takes effect on next Replay start)'
    : 'Replay Buffer set to Zero-Wear RAM Ring (takes effect on next Replay start)');
}
function updateRamEstimate() {
  const { win, kbps, effCodec, estMb } = calcReplayEstMb();
  const isDisk = (replayStorageMode.value === 'disk');
  if (isDisk) {
    const cap = Number(maxDiskMb.value || 8192);
    const gbPerHr = ((kbps * 3600) / (8 * 1024 * 1024)).toFixed(1);
    ramEstimate.textContent = 'Est. SSD Cache (' + effCodec.toUpperCase() + '): ~' + estMb + ' MiB (~' + gbPerHr + ' GB/hr background writes • ~10 MB RAM used)';
    ramEstimate.className = 'stat' + (estMb > cap ? ' warn' : '');
  } else {
    const cap = Number(maxRamMb.value || 4096);
    ramEstimate.textContent = 'Est. RAM (' + effCodec.toUpperCase() + '): ~' + estMb + ' MiB (' + kbps + ' kbps × ' + fmtMmSs(win) + ' + headroom) • 0 MB/hr SSD writes';
    ramEstimate.className = 'stat' + (estMb > cap ? ' warn' : '');
  }
  document.querySelectorAll('.spd-btn[data-rsec]').forEach(b => {
    b.classList.toggle('active', Number(b.dataset.rsec) === win);
  });
}
function setReplayPreset(sec) {
  replayWindowSec.value = sec;
  if (replayStorageMode.value === 'disk') autoSizeDiskCap();
  else autoSizeRamCap();
}
function autoSizeRamCap() {
  const { estMb } = calcReplayEstMb();
  const est = Math.ceil(estMb / 128) * 128;
  const maxAllowed = Math.min(16384, Math.max(1024, Math.round(totalRamGb * 1024 * 0.45)));
  maxRamMb.value = Math.max(256, Math.min(maxAllowed, est));
  save();
  updateRamEstimate();
}
function autoSizeDiskCap() {
  const { estMb } = calcReplayEstMb();
  const est = Math.ceil(estMb / 256) * 256;
  maxDiskMb.value = Math.max(512, Math.min(65536, est));
  save();
  updateRamEstimate();
}

function evaluateUiDiscordFeasibility(durSec, targetMb) {
  const dur = Math.max(0.5, Number(durSec) || 0);
  const mb = Math.max(1.0, Number(targetMb) || 9.95);
  const usableBits = mb * 1024 * 1024 * 0.94 * 0.975 * 8;
  const totalKbps = usableBits / (dur * 1000);
  const audioKbps = totalKbps >= 800 ? 128 : 96;
  const videoKbps = totalKbps - audioKbps;
  const maxFitSec = Math.floor(usableBits / ((96 + 110) * 1000));
  return {
    canFit: videoKbps >= 110,
    lowQuality: videoKbps >= 110 && videoKbps < 500,
    videoKbps: Math.max(0, Math.floor(videoKbps)),
    audioKbps,
    maxFitSec,
    dur
  };
}
function updateExportFeasibility() {
  if (!exportFeasBox) return;
  if (!selectedClip || !(preview.duration > 0)) {
    exportFeasBox.className = 'feas-box ok';
    exportFeasTitle.textContent = 'Select a clip to check export fit';
    exportFeasSub.textContent = 'MaxFrame validates file-size feasibility upfront before encoding.';
    btnAutoRange45.style.display = 'none';
    if (!exportInProgress) btnExport.disabled = !selectedClip;
    return;
  }
  const targetMb = Number(exportSizeMb.value || 9.95);
  const useRange = exportTrimOnly.checked;
  const s = Math.max(0, Number(trimStart.value || 0));
  let e = Number(trimEnd.value || 0);
  if (e <= s || e > preview.duration) e = preview.duration;
  const dur = useRange ? Math.max(0.5, e - s) : preview.duration;
  const f = evaluateUiDiscordFeasibility(dur, targetMb);
  if (!f.canFit) {
    exportFeasBox.className = 'feas-box err';
    exportFeasTitle.textContent = 'Cannot fit ' + fmtMmSs(dur) + ' into ' + targetMb + ' MB — blocked upfront';
    exportFeasSub.textContent = 'Max ~' + fmtMmSs(f.maxFitSec) + ' at ' + targetMb + ' MB (96 kbps audio alone uses ' + ((96 * dur) / 8192).toFixed(1) + ' MB). Trim to ≤ 90s or raise target size.';
    btnAutoRange45.style.display = 'inline-block';
    btnExport.disabled = true;
  } else if (f.lowQuality) {
    exportFeasBox.className = 'feas-box warn';
    exportFeasTitle.textContent = 'Fits ' + targetMb + ' MB at low quality (360p–540p • ~' + f.videoKbps + ' kbps)';
    exportFeasSub.textContent = (useRange ? 'Trimmed ' : 'Full clip ') + fmtMmSs(dur) + ' • Tip: trimming to 15–60s yields crisp 720p60–1080p60.';
    btnAutoRange45.style.display = 'inline-block';
    if (!exportInProgress) btnExport.disabled = false;
  } else {
    const tier = f.videoKbps >= 3200 ? '1080p60' : f.videoKbps >= 1600 ? '720p60' : f.videoKbps >= 900 ? '720p30' : '540p30';
    exportFeasBox.className = 'feas-box ok';
    exportFeasTitle.textContent = 'Ready for ' + targetMb + ' MB — ' + tier + ' (~' + (f.videoKbps / 1000).toFixed(1) + ' Mbps video)';
    exportFeasSub.textContent = (useRange ? 'Trimmed range: ' : 'Full clip: ') + fmtMmSs(dur) + ' • Fits cleanly under limit.';
    btnAutoRange45.style.display = 'none';
    if (!exportInProgress) btnExport.disabled = false;
  }
}
function autoSelectHighlightRange() {
  const dur = preview.duration || 0;
  if (!(dur > 0)) return;
  const cur = preview.currentTime || 0;
  const s = Math.max(0, Math.min(Math.max(0, dur - 45), cur - 22.5));
  const e = Math.min(dur, s + 45);
  trimStart.value = s.toFixed(2);
  trimEnd.value = e.toFixed(2);
  exportTrimOnly.checked = true;
  syncTimelineFromInputs();
  toast('Selected 45s range around playhead & enabled Trim Range');
}
)HTML";

    static constexpr const wchar_t* kScript2 = LR"HTML(
function useWebAudio() {
  return !isMuted && (Math.abs(playbackSpeed - 1.0) > 0.01 || pitchMode === 'deep');
}
function slowMoBadgeLabel() {
  if (!useWebAudio()) return 'Native Audio';
  if (pitchMode === 'deep') return 'Pure Varispeed';
  if (pitchMode === 'keep') return 'Natural Pitch';
  if (playbackSpeed < 0.46) return sfxFocus ? 'Auto: Cinema + SFX' : 'Auto: Cinema Slow-Mo';
  if (playbackSpeed < 0.70) return sfxFocus ? 'Auto: Cinema + SFX' : 'Auto: Cinema Slow-Mo';
  return 'Auto: Clean Pitch';
}
function postWorkletConfig(playingOverride) {
  if (!waNode) return;
  waNode.port.postMessage({
    type: 'config',
    speed: playbackSpeed,
    mode: pitchMode,
    sfxFocus: sfxFocus,
    volume: volLevel,
    muted: isMuted,
    playing: (typeof playingOverride === 'boolean') ? playingOverride : (!preview.paused && useWebAudio())
  });
}
function stopWebAudio() {
  waStartGen++;
  waStartInFlight = false;
  if (waSyncTimer) { clearInterval(waSyncTimer); waSyncTimer = null; }
  if (waNode) {
    try { waNode.port.postMessage({ type: 'config', playing: false }); } catch (_) {}
  }
}
function releaseWebAudioCache() {
  stopWebAudio();
  if (waFetchCtrl) { try { waFetchCtrl.abort(); } catch (_) {} waFetchCtrl = null; }
  waFetchInFlight = false;
  waFetchPromise = null;
  waFetchMeta = { clip: '', startSec: 0, endSec: 0 };
  waCache = { clip: '', startSec: 0, endSec: 0, sampleRate: 48000, frames: 0, reqId: waCache.reqId + 1 };
  if (waNode) {
    try { waNode.port.postMessage({ type: 'clear' }); } catch (_) {}
  }
}
async function ensureAudioWorklet() {
  if (waWorkletReady && waNode && waCtx) {
    if (waCtx.state === 'suspended') waCtx.resume().catch(() => {});
    return true;
  }
  if (waWorkletLoading) return await waWorkletLoading;
  waWorkletLoading = (async () => {
    try {
      waLastErr = '';
      if (!waCtx) {
        try { waCtx = new (window.AudioContext || window.webkitAudioContext)({ sampleRate: 48000, latencyHint: 'interactive' }); }
        catch (_) { waCtx = new (window.AudioContext || window.webkitAudioContext)(); }
      }
      if (!waCtx.audioWorklet) { waLastErr = 'no audioWorklet'; return false; }
      const resp = await fetch('https://app.zerocap.local/slowmo-worklet.js');
      if (!resp.ok) { waLastErr = 'worklet http ' + resp.status; return false; }
      const code = await resp.text();
      const blobUrl = URL.createObjectURL(new Blob([code], { type: 'application/javascript' }));
      try {
        await waCtx.audioWorklet.addModule(blobUrl);
      } finally {
        URL.revokeObjectURL(blobUrl);
      }
      waNode = new AudioWorkletNode(waCtx, 'zerocap-slowmo', {
        numberOfInputs: 0,
        numberOfOutputs: 1,
        outputChannelCount: [2]
      });
      waNode.port.onmessage = ev => {
        const m = ev.data;
        if (m && m.type === 'qaResult' && waQaResolver) {
          const r = waQaResolver; waQaResolver = null; r(m.res);
        }
      };
      waNode.connect(waCtx.destination);
      waWorkletReady = true;
      if (waCtx.state === 'suspended') waCtx.resume().catch(() => {});
      return true;
    } catch (e) {
      waLastErr = e && e.message ? e.message : String(e);
      waWorkletReady = false;
      return false;
    } finally {
      waWorkletLoading = null;
    }
  })();
  return await waWorkletLoading;
}
function parseWavToStereoFloat(ab) {
  if (!ab || ab.byteLength <= 44) return null;
  const dv = new DataView(ab);
  const fmtTag = dv.getUint16(20, true);
  const channels = dv.getUint16(22, true) || 2;
  const sampleRate = dv.getUint32(24, true) || 48000;
  const bitsPerSample = dv.getUint16(34, true) || 16;
  const bytesPerSample = Math.max(2, bitsPerSample >> 3);
  const dataBytes = Math.min(dv.getUint32(40, true), ab.byteLength - 44);
  const frames = Math.floor(dataBytes / (channels * bytesPerSample));
  if (frames <= 0) return null;
  const chL = new Float32Array(frames);
  const chR = new Float32Array(frames);
  if (fmtTag === 3 && bitsPerSample === 32) {
    const f32 = new Float32Array(ab, 44, frames * channels);
    if (channels >= 2) {
      for (let i = 0; i < frames; i++) { chL[i] = f32[i * channels]; chR[i] = f32[i * channels + 1]; }
    } else {
      for (let i = 0; i < frames; i++) chL[i] = chR[i] = f32[i];
    }
  } else {
    const pcm = new Int16Array(ab, 44, frames * channels);
    const inv = 1.0 / 32768.0;
    if (channels >= 2) {
      for (let i = 0; i < frames; i++) { chL[i] = pcm[i * channels] * inv; chR[i] = pcm[i * channels + 1] * inv; }
    } else {
      for (let i = 0; i < frames; i++) chL[i] = chR[i] = pcm[i] * inv;
    }
  }
  return { sampleRate, chL, chR, frames, durSec: frames / sampleRate };
}
)HTML";

    static constexpr const wchar_t* kScript2_play = LR"HTML(
async function ensureWebAudioWindow(targetSec, seamless) {
  if (!selectedClip) return false;
  if (!(await ensureAudioWorklet())) return false;
  const t = Math.max(0, Number(targetSec) || 0);
  if (!seamless && waCache.clip === selectedClip && waCache.frames > 0 && t >= waCache.startSec - 0.05 && t <= waCache.endSec - 0.15) {
    return true;
  }
  if (waFetchPromise && waFetchMeta.clip === selectedClip && t >= waFetchMeta.startSec - 0.1 && t <= waFetchMeta.endSec - 0.2) {
    return await waFetchPromise;
  }
  if (waFetchInFlight && waCache.clip === selectedClip && seamless) return true;
  if (waFetchCtrl) { try { waFetchCtrl.abort(); } catch (_) {} waFetchCtrl = null; }
  const ctrl = new AbortController();
  waFetchCtrl = ctrl;
  waFetchInFlight = true;
  const clipSnap = selectedClip;
  const reqId = waCache.reqId + 1;
  const winStart = Math.max(0, seamless ? (t - 2.0) : (t - 1.5));
  waFetchMeta = { clip: clipSnap, startSec: winStart, endSec: winStart + WA_WIN_SEC };
  const p = (async () => {
    try {
      const url = 'https://audio.zerocap.local/' + encodeURIComponent(clipSnap) + '?start=' + winStart.toFixed(3) + '&dur=' + WA_WIN_SEC.toFixed(1);
      const resp = await fetch(url, { signal: ctrl.signal });
      if (!resp.ok) { waLastErr = 'wav http ' + resp.status; return false; }
      const hdrStart = parseFloat(resp.headers.get('X-Audio-Start'));
      const ab = await resp.arrayBuffer();
      if (ctrl.signal.aborted || selectedClip !== clipSnap || !waNode) return false;
      const dec = parseWavToStereoFloat(ab);
      if (!dec) { waLastErr = 'wav parse failed (' + ab.byteLength + 'B)'; return false; }
      const actualStart = isFinite(hdrStart) ? hdrStart : winStart;
      waCache = {
        clip: clipSnap, startSec: actualStart, endSec: actualStart + dec.durSec,
        sampleRate: dec.sampleRate, frames: dec.frames, reqId
      };
      const bufL = dec.chL.buffer, bufR = dec.chR.buffer;
      waNode.port.postMessage({
        type: 'buffer',
        bufL, bufR,
        startSec: actualStart,
        sampleRate: dec.sampleRate,
        targetSec: t,
        seamless: Boolean(seamless)
      }, [bufL, bufR]);
      return true;
    } catch (e) {
      if (!ctrl.signal.aborted) waLastErr = 'wav fetch: ' + (e && e.message ? e.message : String(e));
      return false;
    } finally {
      if (waFetchCtrl === ctrl) {
        waFetchCtrl = null;
        waFetchInFlight = false;
        waFetchPromise = null;
      }
    }
  })();
  waFetchPromise = p;
  return await p;
}
async function syncWebAudioStart() {
  const gen = ++waStartGen;
  if (!useWebAudio() || preview.paused || !selectedClip) { stopWebAudio(); return; }
  waStartInFlight = true;
  try {
    if (!(await ensureAudioWorklet()) || gen !== waStartGen) return;
    const curT = preview.currentTime || 0;
    if (!(await ensureWebAudioWindow(curT, false)) || gen !== waStartGen || preview.paused || !useWebAudio()) return;
    if (waCtx && waCtx.state === 'suspended') waCtx.resume().catch(() => {});
    if (gen !== waStartGen || preview.paused || !useWebAudio()) return;
    postWorkletConfig(true);
    waNode.port.postMessage({ type: 'sync', t: preview.currentTime || 0, playing: true });
    if (waSyncTimer) clearInterval(waSyncTimer);
    waSyncTimer = setInterval(() => {
      if (!waNode || !useWebAudio() || preview.paused) { stopWebAudio(); return; }
      const t = preview.currentTime || 0;
      waNode.port.postMessage({ type: 'sync', t, playing: true });
      const dur = preview.duration || 0;
      if (!waFetchInFlight && waCache.frames > 0 && ((t > waCache.endSec - 6.0 && waCache.endSec < dur - 0.5) || t < waCache.startSec - 0.1)) {
        ensureWebAudioWindow(t, true);
      }
    }, 50);
  } finally {
    if (gen === waStartGen) waStartInFlight = false;
  }
}
function handleWorkletSeek() {
  if (!useWebAudio() || !selectedClip) return;
  const t = preview.currentTime || 0;
  if (waNode && waCache.clip === selectedClip && waCache.frames > 0 && t >= waCache.startSec && t <= waCache.endSec - 0.2) {
    waNode.port.postMessage({ type: 'seek', t });
    if (!preview.paused && !waSyncTimer) syncWebAudioStart();
  } else if (!preview.paused) {
    syncWebAudioStart();
  }
}
function applyPlaybackConfig() {
  preview.playbackRate = playbackSpeed;
  preview.preservesPitch = (pitchMode !== 'deep');
  updatingPreviewAudio = true;
  preview.volume = isMuted ? 0 : volLevel;
  const wa = useWebAudio();
  preview.muted = isMuted || wa;
  updatingPreviewAudio = false;
  if (wa) {
    audioModeBadge.textContent = slowMoBadgeLabel();
    audioModeBadge.className = 'audio-badge wa';
    postWorkletConfig(!preview.paused);
    if (!preview.paused && !waSyncTimer && !waStartInFlight) syncWebAudioStart();
  } else {
    releaseWebAudioCache();
    audioModeBadge.textContent = 'Native Audio';
    audioModeBadge.className = 'audio-badge';
  }
  const spTxt = playbackSpeed.toFixed(2) + '×';
  speedReadout.textContent = spTxt;
  if (speedPopVal) speedPopVal.textContent = spTxt;
  speedSlider.value = playbackSpeed;
  if (btnSfxFocus) btnSfxFocus.classList.toggle('active', sfxFocus);
  document.querySelectorAll('.spd-btn[data-spd]').forEach(b => b.classList.toggle('active', Math.abs(Number(b.dataset.spd) - playbackSpeed) < 0.01));
}
function setSpeed(s) { playbackSpeed = Math.max(0.1, Math.min(2.0, s)); applyPlaybackConfig(); }
function setPitchMode(m) { pitchMode = m; applyPlaybackConfig(); }
function toggleSfxFocus() { sfxFocus = !sfxFocus; applyPlaybackConfig(); }
function toggleMute() { isMuted = !isMuted; btnMute.textContent = isMuted ? 'Unmute' : 'Mute'; applyPlaybackConfig(); }
function setVolume(v) { volLevel = v; applyPlaybackConfig(); }
function togglePlayPause() { if (preview.paused) preview.play().catch(() => {}); else preview.pause(); }
function stepSeconds(d) { preview.currentTime = Math.max(0, Math.min(preview.duration || 0, preview.currentTime + d)); }
function stepFrames(n) { preview.pause(); const f = currentFps > 0 ? currentFps : 60; preview.currentTime = Math.max(0, Math.min(preview.duration || 0, preview.currentTime + n / f)); }
function toggleLoopTrim() { loopTrim = !loopTrim; btnLoopTrim.classList.toggle('active', loopTrim); }
function toggleTheater() { theaterMode = !theaterMode; document.getElementById('tab-home').classList.toggle('theater', theaterMode); btnTheater.textContent = theaterMode ? 'Show Clips' : 'Wide'; }
function toggleFullscreen() { if (document.fullscreenElement) document.exitFullscreen(); else videoWrap.requestFullscreen?.(); }
)HTML";

    static constexpr const wchar_t* kScript2a = LR"HTML(
function syncTimelineFromInputs() {
  const dur = preview.duration || 0;
  const s = Math.max(0, Math.min(dur, Number(trimStart.value || 0)));
  let e = Number(trimEnd.value || 0);
  if (e <= 0 || e > dur) e = dur;
  const sp = dur > 0 ? (s / dur) * 100 : 0;
  const ep = dur > 0 ? (e / dur) * 100 : 100;
  tlRange.style.left = sp + '%';
  tlRange.style.width = Math.max(0, ep - sp) + '%';
  tlHandleIn.style.left = sp + '%';
  tlHandleOut.style.left = ep + '%';
  tlInLbl.textContent = 'IN ' + fmtTime(s);
  tlOutLbl.textContent = 'OUT ' + fmtTime(e);
  updateExportFeasibility();
}
function setTrimPoint(which) {
  const t = Number(preview.currentTime.toFixed(2));
  if (which === 'start') trimStart.value = t;
  else trimEnd.value = t;
  syncTimelineFromInputs();
}
tlHandleIn.addEventListener('pointerdown', ev => { ev.stopPropagation(); dragHandle = 'in'; tlHandleIn.setPointerCapture(ev.pointerId); });
tlHandleOut.addEventListener('pointerdown', ev => { ev.stopPropagation(); dragHandle = 'out'; tlHandleOut.setPointerCapture(ev.pointerId); });
timelineWrap.addEventListener('pointerdown', ev => {
  if (dragHandle || !(preview.duration > 0)) return;
  const r = timelineWrap.getBoundingClientRect();
  preview.currentTime = Math.max(0, Math.min(1, (ev.clientX - r.left) / r.width)) * preview.duration;
});
window.addEventListener('pointermove', ev => {
  if (!dragHandle || !(preview.duration > 0)) return;
  const r = timelineWrap.getBoundingClientRect();
  const frac = Math.max(0, Math.min(1, (ev.clientX - r.left) / r.width));
  const t = Number((frac * preview.duration).toFixed(2));
  if (dragHandle === 'in') trimStart.value = Math.min(t, Math.max(0, Number(trimEnd.value || preview.duration) - 0.1));
  else trimEnd.value = Math.max(t, Number(trimStart.value || 0) + 0.1);
  syncTimelineFromInputs();
});
window.addEventListener('pointerup', () => { dragHandle = null; });

function renderChapterPins() {
  tlChapters.textContent = '';
  const dur = preview.duration || 0;
  if (!(dur > 0) || !currentChapters.length) return;
  for (const ch of currentChapters) {
    const pct = Math.max(0, Math.min(100, (ch.timeSec / dur) * 100));
    const pin = el('div', 'tl-pin');
    pin.style.left = pct.toFixed(2) + '%';
    pin.title = (ch.title || 'Highlight') + ' (' + fmtTime(ch.timeSec) + ')';
    pin.addEventListener('pointerdown', ev => {
      ev.stopPropagation();
      preview.currentTime = Math.max(0, Math.min(dur, ch.timeSec));
    });
    tlChapters.appendChild(pin);
  }
}

preview.addEventListener('loadedmetadata', () => {
  trimStart.value = 0;
  trimEnd.value = Number((preview.duration || 0).toFixed(2));
  syncTimelineFromInputs();
  renderChapterPins();
  timeReadout.textContent = fmtTime(0) + ' / ' + fmtTime(preview.duration);
  previewMeta.textContent = fmtMmSs(preview.duration) + ' • ' + fmtBytes(selectedClipBytes) + ' • Local Playback';
});
preview.addEventListener('play', () => { btnPlayPause.textContent = 'Pause'; if (useWebAudio()) syncWebAudioStart(); });
preview.addEventListener('pause', () => { btnPlayPause.textContent = 'Play'; stopWebAudio(); });
preview.addEventListener('ended', () => { btnPlayPause.textContent = 'Play'; stopWebAudio(); });
preview.addEventListener('seeked', () => handleWorkletSeek());
preview.addEventListener('volumechange', () => {
  if (updatingPreviewAudio) return;
  if (useWebAudio()) {
    // Prevent native <video> audio from ever playing on top of AudioWorklet slow-mo!
    if (!preview.muted) {
      volLevel = preview.volume;
      isMuted = false;
      btnMute.textContent = 'Mute';
      volSlider.value = volLevel;
      updatingPreviewAudio = true;
      preview.muted = true;
      updatingPreviewAudio = false;
      postWorkletConfig();
    } else if (Math.abs(preview.volume - volLevel) > 0.01) {
      volLevel = preview.volume;
      volSlider.value = volLevel;
      postWorkletConfig();
    }
  } else {
    volLevel = preview.volume;
    isMuted = preview.muted;
    btnMute.textContent = isMuted ? 'Unmute' : 'Mute';
    volSlider.value = volLevel;
  }
});
preview.addEventListener('error', () => {
  if (!selectedClip || !preview.getAttribute('src')) return;
  const err = preview.error;
  const names = { 1: 'MEDIA_ERR_ABORTED', 2: 'MEDIA_ERR_NETWORK', 3: 'MEDIA_ERR_DECODE', 4: 'MEDIA_ERR_SRC_NOT_SUPPORTED' };
  const codeName = err ? (names[err.code] || ('ERR_' + err.code)) : 'UNKNOWN';
  const detail = (err && err.message) ? (': ' + err.message) : '';
  const strong = codecBanner.querySelector('strong');
  const span = codecBanner.querySelector('span');
  if (strong) strong.textContent = 'Cannot decode this clip in WebView2 (' + codeName + ')';
  if (span) span.textContent = 'Error ' + codeName + detail + ' — File: ' + selectedClip + '. Try Discord / Share Export to convert to universal H.264.';
  codecBanner.style.display = 'flex';
});
preview.addEventListener('timeupdate', () => {
  const dur = preview.duration || 0;
  timeReadout.textContent = fmtTime(preview.currentTime) + ' / ' + fmtTime(dur);
  if (dur > 0) tlPlayhead.style.left = ((preview.currentTime / dur) * 100) + '%';
  if (loopTrim) {
    const s = Number(trimStart.value || 0), e = Number(trimEnd.value || dur);
    if (e > s && preview.currentTime >= e) preview.currentTime = s;
  }
});
)HTML";

    static constexpr const wchar_t* kScript2b = LR"HTML(
function selectClip(item, autoPlay) {
  releaseWebAudioCache();
  selectedClip = item.name;
  selectedClipUrl = item.url;
  selectedClipBytes = item.sizeBytes || 0;
  currentChapters = [];
  renderChapterPins();
  previewTitle.textContent = item.name;
  previewMeta.textContent = fmtBytes(selectedClipBytes) + ' • Local Playback';
  emptyStage.style.display = 'none';
  codecBanner.style.display = 'none';
  preview.src = item.url;
  applyPlaybackConfig();
  if (autoPlay) preview.play().catch(() => {});
  send({ cmd: 'getChapters', name: item.name });
  renderClips();
  updateExportFeasibility();
}

function clearSelectedClip() {
  releaseWebAudioCache();
  try { preview.pause(); } catch (_) {}
  selectedClip = '';
  selectedClipUrl = '';
  selectedClipBytes = 0;
  currentChapters = [];
  renderChapterPins();
  preview.removeAttribute('src');
  preview.load();
  codecBanner.style.display = 'none';
  emptyStage.style.display = 'flex';
  previewTitle.textContent = 'No clip selected';
  previewMeta.textContent = 'Select a clip from the right rail to play, trim, slow-mo, or share.';
  trimStart.value = 0;
  trimEnd.value = 0;
  timeReadout.textContent = '00:00.00 / 00:00.00';
  tlPlayhead.style.left = '0%';
  syncTimelineFromInputs();
}

function disarmDelete() {
  if (pendingDeleteTimer) { clearTimeout(pendingDeleteTimer); pendingDeleteTimer = null; }
  pendingDeleteClip = '';
  document.querySelectorAll('.del-btn.armed').forEach(b => {
    b.classList.remove('armed');
    b.textContent = 'Del';
    const card = b.closest('.clip-item');
    if (card) card.classList.remove('armed-card');
  });
}

function requestRenameClip(oldName, newNameRaw) {
  let nn = (newNameRaw || '').trim();
  if (!nn) return;
  if (!nn.toLowerCase().endsWith('.mp4')) nn += '.mp4';
  renamingClip = '';
  if (nn === oldName) { renderClips(); return; }
  const wasSelected = (oldName === selectedClip);
  if (wasSelected) {
    pendingSelectAfterRename = nn;
    clearSelectedClip();
    setTimeout(() => send({ cmd: 'renameClip', name: oldName, newName: nn, wasSelected: true }), 60);
  } else {
    send({ cmd: 'renameClip', name: oldName, newName: nn, wasSelected: false });
  }
  renderClips();
}

function renderClips() {
  const q = (clipSearch.value || '').trim().toLowerCase();
  const list = clipItems.filter(c => !q || c.name.toLowerCase().includes(q));
  clipCount.textContent = String(list.length);
  clipList.textContent = '';
  if (!list.length) {
    clipList.appendChild(el('div', 'rail-empty', clipItems.length ? 'No clips match filter.' : 'No clips saved yet.'));
    return;
  }
  for (const item of list) {
    const isArmed = (pendingDeleteClip === item.name);
    const card = el('div', 'clip-item' + (item.name === selectedClip ? ' active' : '') + (isArmed ? ' armed-card' : ''));
    card.dataset.clipName = item.name;
    card.appendChild(el('div', 'clip-name', item.name));
    if (renamingClip === item.name) {
      const rr = el('div', 'clip-ren-row');
      const inp = el('input', '');
      inp.type = 'text';
      inp.value = item.name;
      inp.onclick = ev => ev.stopPropagation();
      inp.onkeydown = ev => {
        ev.stopPropagation();
        if (ev.key === 'Enter') requestRenameClip(item.name, inp.value);
        else if (ev.key === 'Escape') { renamingClip = ''; renderClips(); }
      };
      const okBtn = el('button', 'btn nv', 'Save');
      okBtn.onclick = ev => { ev.stopPropagation(); requestRenameClip(item.name, inp.value); };
      const cxBtn = el('button', 'btn', 'Esc');
      cxBtn.onclick = ev => { ev.stopPropagation(); renamingClip = ''; renderClips(); };
      rr.append(inp, okBtn, cxBtn);
      card.appendChild(rr);
      setTimeout(() => { inp.focus(); inp.select(); }, 0);
    }
    const meta = el('div', 'clip-meta');
    meta.appendChild(el('span', '', fmtBytes(item.sizeBytes || 0)));
    const acts = el('div', 'clip-acts');
    const ren = el('button', 'btn', 'Ren');
    ren.onclick = ev => {
      ev.stopPropagation();
      disarmDelete();
      renamingClip = (renamingClip === item.name) ? '' : item.name;
      renderClips();
    };
    const del = el('button', 'btn danger del-btn' + (isArmed ? ' armed' : ''), isArmed ? 'Confirm' : 'Del');
    del.onclick = ev => {
      ev.stopPropagation();
      if (pendingDeleteClip === item.name) {
        disarmDelete();
        if (item.name === selectedClip) {
          clearSelectedClip();
          setTimeout(() => send({ cmd: 'deleteClip', name: item.name }), 60);
        } else {
          send({ cmd: 'deleteClip', name: item.name });
        }
      } else {
        disarmDelete();
        pendingDeleteClip = item.name;
        card.classList.add('armed-card');
        del.classList.add('armed');
        del.textContent = 'Confirm';
        pendingDeleteTimer = setTimeout(disarmDelete, 4000);
      }
    };
    acts.append(ren, del);
    meta.appendChild(acts);
    card.appendChild(meta);
    card.onclick = () => selectClip(item, true);
    clipList.appendChild(card);
  }
}
document.addEventListener('click', ev => {
  if (!ev.target || !ev.target.closest || !ev.target.closest('.rel')) closePops();
  if (pendingDeleteClip && (!ev.target || !ev.target.closest || !ev.target.closest('.del-btn'))) {
    disarmDelete();
  }
});

function doCopy() { if (selectedClip) send({ cmd: 'copyClip', name: selectedClip }); }
)HTML";

    static constexpr const wchar_t* kScript2b2 = LR"HTML(function doTrim() {
  if (!selectedClip) return toast('Select a clip first', true);
  send({ cmd: 'trimClip', name: selectedClip, startSec: Number(trimStart.value || 0), endSec: Number(trimEnd.value || 0), smartCut: smartCutChk.checked });
}
function doDiscord() {
  if (!selectedClip) return toast('Select a clip first', true);
  const useRange = exportTrimOnly.checked;
  const targetMb = Number(exportSizeMb.value || 9.95);
  if (preview.duration > 0) {
    const s = Math.max(0, Number(trimStart.value || 0));
    let e = Number(trimEnd.value || 0);
    if (e <= s || e > preview.duration) e = preview.duration;
    const dur = useRange ? Math.max(0.5, e - s) : preview.duration;
    const f = evaluateUiDiscordFeasibility(dur, targetMb);
    if (!f.canFit) {
      return toast('Clip (' + fmtMmSs(dur) + ') exceeds ' + targetMb + ' MB limit — trim to ≤ 90s or pick a larger size', true);
    }
  }
  send({
    cmd: 'discordExport', name: selectedClip, codec: 'auto', toneMap: toneMap.value || 'bt2390',
    targetMb, vertical: exportVertical.checked,
    startSec: useRange ? Number(trimStart.value || 0) : 0,
    endSec: useRange ? Number(trimEnd.value || -1) : -1
  });
}
function openUpdateUrl() { if (updateRepoUrl) send({ cmd: 'openUrl', url: updateRepoUrl }); }

function setTxt(node, val) {
  if (node && node.textContent !== val) node.textContent = val;
}
function applyState(m) {
  const st = m.state || 'idle';
  const isRec = (st === 'recording' || st === 'both');
  const isRep = (st === 'replay' || st === 'both');
  const isArmed = (st === 'armed');
  const isDesk = Boolean(m.recordDesktop);
  btnRec.classList.toggle('rec-on', isRec);
  setTxt(lblRec, isRec ? 'Stop Record' : 'Record');
  btnRep.classList.toggle('rep-on', isRep);
  btnRep.classList.toggle('rep-armed', isArmed);
  setTxt(lblRep, isRep ? 'Replay ON' : isArmed ? 'Replay Armed' : 'Instant Replay');
  if (btnDesktopCap) {
    btnDesktopCap.classList.toggle('desk-on', isDesk);
    setTxt(lblDesktopCap, isDesk ? 'Desktop: ON' : 'Game Only');
  }
  btnSave.disabled = !isRep;
  btnSave30.disabled = !isRep;
  btnSave.classList.toggle('save-ready', isRep);
  btnSaveMore.classList.toggle('save-ready', isRep);
  btnBookmark.disabled = !(isRec || isRep);
  const hasProxy = Boolean(m.discordProxyActive);
  btnProxyDiscord.disabled = !hasProxy;
  setTxt(statusPill, (isRec && isRep) ? 'Rec + Replay' : isRec ? 'Recording' : isRep ? 'Replay ON' : isArmed ? 'Armed' : 'Idle');
  const pillCls = 'pill' + (isRec ? ' rec' : isRep ? ' rep' : isArmed ? ' armed' : '');
  if (statusPill.className !== pillCls) statusPill.className = pillCls;
  telDot.className = 'dot' + (isRec ? ' rec' : isRep ? ' on' : isArmed ? ' armed' : '');
  setTxt(telFps, (m.liveFps || 0).toFixed(1));
  if (m.bufferStorageMode === 'disk') {
    setTxt(telRam, 'SSD ' + (m.bufferDiskMb || 0).toFixed(1) + ' MB');
    setTxt(telStoreShort, 'SSD Cache');
  } else {
    setTxt(telRam, 'RAM ' + (m.bufferRamMb || 0).toFixed(1) + ' MB');
    setTxt(telStoreShort, 'RAM Ring');
  }
  currentReplayWinSec = Number(m.replayWindowSec || replayWindowSec.value || 1200);
  const timerStr = fmtMmSs(m.bufferSec || 0) + ' / ' + fmtMmSs(currentReplayWinSec);
  setTxt(telBufSec, timerStr);
  setTxt(keyRep, isRep ? fmtMmSs(m.bufferSec || 0) : isArmed ? 'Waiting' : 'Alt+Shift+F10');
  setTxt(telDrop, String(m.droppedFrames || 0));
  if (m.captureTargetLabel) setTxt(telTarget, m.captureTargetLabel);
  telTarget.classList.toggle('locked', Boolean(m.windowLocked || (m.activeGame && m.activeGame.length > 0)));
  if (m.activeEncoder) setTxt(telEnc, m.activeEncoder);
  setTxt(telMode, (m.portable ? 'Portable Mode' : 'Installed') + ' • v' + (m.version || '0.7.6'));
  setTxt(btnMicMute, m.micMuted ? 'Unmute Mic (Alt+M)' : 'Mute Mic (Alt+M)');
  if (pttBadge) {
    pttBadge.style.display = m.pttEnabled ? 'inline-block' : 'none';
    const pk = m.pttKey || 'V';
    setTxt(pttBadge, m.pttActive ? ('PTT: LIVE [' + pk + ']') : ('PTT: GATED [' + pk + ']'));
    pttBadge.className = 'audio-badge' + (m.pttActive ? ' wa' : '');
  }
  if (activeTab === 'settings' && activeSetCat === 'audio') {
    setDbBar(vuMic, dbMic, m.micPeakDb);
    setDbBar(vuSys, dbSys, m.sysPeakDb);
  }
}
)HTML";

    static constexpr const wchar_t* kScript2c = LR"HTML(
function applySettings(s) {
  captureMode.value = s.captureMode || 'dda';
  savedCaptureTarget = s.captureTarget || 'auto_game';
  populateTargetSelects(cachedProcItems);
  savedMonitorIndex = s.monitorIndex || 0;
  outputHeight.value = String(s.outputHeight || 0);
  captureCursor.checked = s.captureCursor !== false;
  codec.value = s.codec || 'auto';
  nvencPreset.value = s.nvencPreset || 'p4';
  nvencTuning.value = s.nvencTuning || 'hq';
  nvencMultipass.value = s.nvencMultipass || 'disabled';
  scaleFilter.value = s.scaleFilter || 'auto';
  timingMode.value = s.timingMode || 'cfr';
  rateControl.value = s.rateControl || 'vbr';
  cqpQp.value = s.cqpQp ?? 20;
  fps.value = s.fps || '60';
  currentFps = Number(s.fps) || 60;
  bitrateKbps.value = s.bitrateKbps || 0;
  bFrames.value = s.bFrames ?? 0;
  lookaheadFrames.value = s.lookaheadFrames ?? 0;
  lookaheadLevel.value = String(s.lookaheadLevel ?? 0);
  temporalFilter.checked = !!s.temporalFilter;
  roiCompetitiveMode.checked = !!s.roiCompetitiveMode;
  tenBitSdr.checked = !!s.tenBitSdr;
  spatialAq.checked = !!s.spatialAq;
  temporalAq.checked = !!s.temporalAq;
  splitFrameAuto.checked = !!s.splitFrameAuto;
  hybridMp4.checked = s.hybridMp4 !== false;
  instantDiscordProxy.checked = !!s.instantDiscordProxy;
  autoHighlightMode.value = s.autoHighlightMode || 'off';
  hdrMode.value = s.hdrMode || 'auto';
  toneMap.value = s.toneMap || 'bt2390';
  replayStorageMode.value = (s.replayStorageMode === 'disk') ? 'disk' : 'ram';
  replayWindowSec.value = s.replayWindowSec || 1200;
  maxRamMb.value = s.maxRamMb || 4096;
  maxDiskMb.value = s.maxDiskMb || 8192;
  replayDiskDirText.textContent = s.effectiveReplayDiskDir || '';
  replayDiskDirText.title = s.effectiveReplayDiskDir || '';
  resetOnSave.checked = !!s.resetOnSave;
  chimesEnabled.checked = s.chimesEnabled !== false;
  hudEnabled.checked = !!s.hudEnabled;
  autoDetectGames.checked = s.autoDetectGames !== false;
  recordDesktop.checked = !!s.recordDesktop;
  autoStartReplayOnGame.checked = s.autoStartReplayOnGame !== false;
  startWithWindows.checked = s.startWithWindows !== false;
  autoStartReplayOnLaunch.checked = !!s.autoStartReplayOnLaunch;
  pttKey.value = s.pttKey || 'V';
  if (btnDesktopCap) {
    btnDesktopCap.classList.toggle('desk-on', !!s.recordDesktop);
    setTxt(lblDesktopCap, s.recordDesktop ? 'Desktop: ON' : 'Game Only');
  }
  maxClipsGb.value = s.maxClipsGb || 0;
  clipsDirText.textContent = s.clipsDir || '';
  audioMaster.checked = s.audioMaster !== false;
  audioSystem.checked = s.audioSystem !== false;
  savedSystemId = s.audioSystemId || '';
  audioMic.checked = s.audioMic !== false;
  savedMicId = s.audioMicId || '';
  audioBitrateKbps.value = String(s.audioBitrateKbps || 192);
  audioCodec.value = s.audioCodec || 'aac';
  savedIncludeExe = s.includeExe || '';
  savedExcludeExe = s.excludeExe || '';
  if (s.micDsp) {
    dspGainDb.value = s.micDsp.gainDb ?? 0;
    dspMono.checked = !!s.micDsp.monoDownmix;
    dspHpf.checked = s.micDsp.highPass80Hz !== false;
    dspNs.checked = !!s.micDsp.noiseSuppress;
    dspGate.checked = !!s.micDsp.noiseGate;
    dspGateDb.value = s.micDsp.gateThresholdDb ?? -42;
    dspComp.checked = s.micDsp.compressor !== false;
    dspPtt.checked = !!s.micDsp.pushToTalk;
  }
  syncReplayStorageUi();
}

function applyProbe(p) {
  totalRamGb = p.totalRamGb || 16;
  gpuTable.querySelector('tbody').textContent = '';
  for (const g of (p.gpus || [])) {
    const tr = el('tr');
    tr.append(el('td', '', g.name), el('td', '', g.vendor + (g.isNvidia ? ' ★' : '')), el('td', '', g.vramMb + ' MiB'));
    gpuTable.querySelector('tbody').appendChild(tr);
  }
  monTable.querySelector('tbody').textContent = '';
  monitorIndex.textContent = '';
  for (const m of (p.monitors || [])) {
    const opt = el('option', '', '[' + m.index + '] ' + m.name + ' (' + m.width + '×' + m.height + ' @ ' + Number(m.hz).toFixed(0) + 'Hz)');
    opt.value = String(m.index);
    monitorIndex.appendChild(opt);
    const tr = el('tr');
    tr.append(el('td', '', m.name), el('td', '', m.width + '×' + m.height + ' @ ' + Number(m.hz).toFixed(2) + ' Hz'),
      el('td', '', (m.hdr ? 'HDR10' : 'SDR') + ' / ' + (m.nvidiaOwned ? 'NV-Direct' : 'Cross-GPU')));
    monTable.querySelector('tbody').appendChild(tr);
  }
  if (p.monitors && p.monitors.length) {
    const idx = Math.min(savedMonitorIndex, p.monitors.length - 1);
    monitorIndex.value = String(idx);
    primaryMon = p.monitors[idx] || p.monitors[0];
  }
  probedRecCodec = p.nvencAv1 ? 'av1' : p.nvencHevc ? 'hevc' : 'h264';
  encTable.querySelector('tbody').textContent = '';
  for (const e of (p.encoders || [])) {
    const tr = el('tr');
    const flags = [];
    if (e.uhq) flags.push('UHQ');
    if (e.temporalFilter) flags.push('TF');
    if (e.yuv422) flags.push('4:2:2');
    const detail = e.name + ' (' + (e.engines || 1) + '× eng' + (flags.length ? ' • ' + flags.join('/') : '') + ')';
    tr.append(el('td', '', e.codec), el('td', '', String(e.bFrames ?? 0)), el('td', '', detail));
    encTable.querySelector('tbody').appendChild(tr);
  }
  gateInfo.textContent = 'NVENC API ' + (p.nvencApi || 'N/A') + (p.dualNvenc ? ' • Multi-NVENC' : '') +
    ' | NVDEC HEVC: ' + (p.nvdecHevc ? 'YES' : 'NO') + ' | AV1: ' + (p.nvdecAv1 ? 'YES' : 'NO') +
    ' | Mic Denoiser: 256-pt STFT FFT';

  audioMicId.textContent = '';
  const defOpt = el('option', '', 'Default Capture Mic');
  defOpt.value = '';
  audioMicId.appendChild(defOpt);
  for (const m of (p.mics || [])) {
    const o = el('option', '', m.name + (m.isDefault ? ' [Default]' : ''));
    o.value = m.id;
    audioMicId.appendChild(o);
  }
  audioMicId.value = savedMicId;
  audioSystemId.textContent = '';
  const defSysOpt = el('option', '', 'Default Playback Device');
  defSysOpt.value = '';
  audioSystemId.appendChild(defSysOpt);
  for (const r of (p.renderDevices || [])) {
    const o = el('option', '', r.name + (r.isDefault ? ' [Default]' : ''));
    o.value = r.id;
    audioSystemId.appendChild(o);
  }
  audioSystemId.value = savedSystemId;
  probeLoaded = true;
  updateRamEstimate();
}

function populateTargetSelects(items) {
  const fill = (sel) => {
    if (!sel) return;
    sel.textContent = '';
    const autoO = el('option', '', 'Auto-Lock Game (EAC-Safe)');
    autoO.value = 'auto_game';
    const monO = el('option', '', 'Entire Display');
    monO.value = 'monitor';
    sel.append(autoO, monO);
    const seen = new Set();
    if (savedCaptureTarget && savedCaptureTarget.startsWith('window:')) {
      const sv = el('option', '', savedCaptureTarget.slice(7) + ' (locked)');
      sv.value = savedCaptureTarget;
      sel.appendChild(sv);
      seen.add(savedCaptureTarget);
    }
    for (const it of (items || [])) {
      if (!it.exe) continue;
      const val = 'window:' + it.exe;
      if (seen.has(val)) continue;
      seen.add(val);
      const lbl = (it.title ? (it.title.slice(0, 26) + ' (') : '(') + it.exe + ')';
      const o = el('option', '', lbl);
      o.value = val;
      sel.appendChild(o);
    }
    sel.value = savedCaptureTarget;
    if (sel.value !== savedCaptureTarget) sel.value = 'auto_game';
  };
  fill(captureTarget);
  fill(captureTargetQuick);
}
function setCaptureTarget(val) {
  savedCaptureTarget = val || 'auto_game';
  populateTargetSelects(cachedProcItems);
  save();
}

function applyProcesses(items) {
  cachedProcItems = items || [];
  populateTargetSelects(cachedProcItems);
  const seen = new Set();
  const populate = (sel, savedVal) => {
    sel.textContent = '';
    const d = el('option', '', 'Disabled');
    d.value = '';
    sel.appendChild(d);
    if (savedVal) {
      const s = el('option', '', savedVal + ' (saved)');
      s.value = savedVal;
      sel.appendChild(s);
    }
    for (const it of items) {
      if (!it.exe || seen.has(sel.id + it.exe)) continue;
      seen.add(sel.id + it.exe);
      const o = el('option', '', it.exe + ' — ' + it.title);
      o.value = it.exe;
      sel.appendChild(o);
    }
    sel.value = savedVal;
  };
  populate(includeExe, savedIncludeExe);
  populate(excludeExe, savedExcludeExe);
  procsLoaded = true;
}
)HTML";

    static constexpr const wchar_t* kScript2d = LR"HTML(
function runSmokePlay(name) {
  let reported = false;
  const finish = (errStr) => {
    if (reported) return;
    reported = true;
    let avgLuma = 0;
    try {
      if (preview.videoWidth > 0 && preview.videoHeight > 0) {
        const cv = document.createElement('canvas');
        cv.width = 32; cv.height = 18;
        const cx = cv.getContext('2d');
        cx.drawImage(preview, 0, 0, 32, 18);
        const d = cx.getImageData(0, 0, 32, 18).data;
        let sum = 0;
        for (let i = 0; i < d.length; i += 4) sum += 0.2126 * d[i] + 0.7152 * d[i + 1] + 0.0722 * d[i + 2];
        avgLuma = sum / (32 * 18);
      }
    } catch (_) {}
    send({
      cmd: 'playbackReport',
      videoWidth: preview.videoWidth || 0,
      videoHeight: preview.videoHeight || 0,
      duration: isFinite(preview.duration) ? preview.duration : 0,
      avgLuma: avgLuma,
      error: errStr || ''
    });
  };
  const onErr = () => {
    const e = preview.error;
    const names = { 1: 'MEDIA_ERR_ABORTED', 2: 'MEDIA_ERR_NETWORK', 3: 'MEDIA_ERR_DECODE', 4: 'MEDIA_ERR_SRC_NOT_SUPPORTED' };
    finish((e ? (names[e.code] || ('ERR_' + e.code)) : 'UNKNOWN') + (e && e.message ? ': ' + e.message : ''));
  };
  const onReady = () => setTimeout(() => finish(''), 250);
  preview.addEventListener('error', onErr, { once: true });
  preview.addEventListener('loadeddata', onReady, { once: true });
  setTimeout(() => finish(preview.videoWidth > 0 ? '' : 'TIMEOUT_NO_FRAME'), 4000);
  const found = clipItems.find(c => c.name === name);
  const target = found || { name: name, url: 'https://clips.zerocap.local/' + encodeURIComponent(name), sizeBytes: 0 };
  isMuted = true;
  selectClip(target, true);
}

if (window.chrome && window.chrome.webview) {
  window.chrome.webview.addEventListener('message', ev => {
    const m = typeof ev.data === 'string' ? JSON.parse(ev.data) : ev.data;
    if (m.type === 'state') applyState(m);
    else if (m.type === 'settings') applySettings(m.data);
    else if (m.type === 'probe') applyProbe(m);
    else if (m.type === 'processes') applyProcesses(m.items || []);
    else if (m.type === 'clips') {
      clipsLoaded = true;
      clipItems = m.items || [];
      if (pendingSelectAfterRename) {
        const match = clipItems.find(c => c.name === pendingSelectAfterRename);
        if (match) {
          pendingSelectAfterRename = '';
          selectClip(match, true);
          return;
        }
      }
      if (selectedClip && !clipItems.some(c => c.name === selectedClip)) {
        clearSelectedClip();
      }
      renderClips();
    }
    else if (m.type === 'clipDeleted') {
      if (m.name && m.name === selectedClip) clearSelectedClip();
    }
    else if (m.type === 'clipRenamed') {
      if (m.wasSelected && m.newName) {
        pendingSelectAfterRename = m.newName;
        const match = clipItems.find(c => c.name === m.newName);
        if (match) {
          pendingSelectAfterRename = '';
          selectClip(match, true);
        }
      }
    }
    else if (m.type === 'chapters') {
      if (m.name && m.name === selectedClip) {
        currentChapters = m.items || [];
        renderChapterPins();
      }
    }
    else if (m.type === 'smokePlay') runSmokePlay(m.name || '');
    else if (m.type === 'smokeQa') runSmokeQa(m.clipLarge || '', m.clipRename || '');
    else if (m.type === 'trimMemory') { if (preview && preview.paused) releaseWebAudioCache(); }
    else if (m.type === 'toast') toast(m.text, m.level === 'error');
    else if (m.type === 'exportProgress') {
      if (m.percent < 0) {
        exportInProgress = false;
        exportBar.classList.remove('show');
        updateExportFeasibility();
      } else {
        exportInProgress = true;
        exportBar.classList.add('show');
        btnExport.disabled = true;
        exportFill.style.width = m.percent + '%';
        const passTag = (m.pass && m.maxPasses) ? ('Pass ' + m.pass + '/' + m.maxPasses + ' • ') : '';
        exportLbl.textContent = passTag + m.percent + '%';
      }
    } else if (m.type === 'update') {
      if (!m.ok) { updateStatus.textContent = 'Error: ' + m.error; btnOpenRelease.style.display = 'none'; }
      else if (m.available) {
        updateStatus.textContent = 'Update available: ' + m.latest + ' (current v' + m.current + ')';
        updateRepoUrl = m.url || '';
        btnOpenRelease.style.display = updateRepoUrl ? 'inline-block' : 'none';
        if (m.notes) { releaseNotes.textContent = m.notes; releaseNotes.style.display = 'block'; }
      } else { updateStatus.textContent = 'Up to date (v' + m.current + ')'; btnOpenRelease.style.display = 'none'; }
    }
  });
}

window.addEventListener('keydown', ev => {
  if (ev.key === 'F10') { ev.preventDefault(); return; }
  if (ev.target && /INPUT|SELECT|TEXTAREA/.test(ev.target.tagName)) return;
  if (ev.code === 'Space') { ev.preventDefault(); togglePlayPause(); }
  else if (ev.key === ',') stepFrames(-1);
  else if (ev.key === '.') stepFrames(1);
  else if (ev.key === 'f' || ev.key === 'F') toggleFullscreen();
});
</script>
)HTML";

    static constexpr const wchar_t* kScript2e = LR"HTML(
<script>
async function runSmokeQa(clipLarge, clipRename) {
  const checks = {};
  const sleep = ms => new Promise(r => setTimeout(r, ms));
  const waitFor = async (fn, ms) => {
    const end = Date.now() + ms;
    while (Date.now() < end) { const v = fn(); if (v) return v; await sleep(40); }
    return null;
  };
  const waitEvt = (el, ev, ms) => new Promise((res, rej) => {
    const t = setTimeout(() => { el.removeEventListener(ev, ok); el.removeEventListener('error', bad); rej(new Error('timeout:' + ev)); }, ms);
    const ok = () => { clearTimeout(t); el.removeEventListener('error', bad); res(); };
    const bad = () => { clearTimeout(t); el.removeEventListener(ev, ok); rej(new Error('media_err:' + (el.error ? el.error.code + ':' + el.error.message : 'unknown'))); };
    el.addEventListener(ev, ok, { once: true });
    el.addEventListener('error', bad, { once: true });
  });
  let errOut = '';
  try {
    // 1. F10 hotkey label check
    const saveTxt = btnSave.textContent || '';
    checks.f10LabelOk = saveTxt.includes('F10') && !saveTxt.includes('Alt+F10');

    // 2. 20-minute preset + RAM auto-size check
    const btn20m = document.querySelector('.spd-btn[data-rsec="1200"]');
    if (!btn20m) throw new Error('missing 20m preset');
    btn20m.click();
    await sleep(120);
    checks.preset20mOk = Number(replayWindowSec.value) === 1200 && Number(maxRamMb.value) >= 512 && Number(maxRamMb.value) <= 16384;
    checks.replayWindowSec = Number(replayWindowSec.value);
    checks.autoMaxRamMb = Number(maxRamMb.value);

    // 3. Large ~40s AV1 + 2-track AAC Replay playback + multi-point seek
    const loaded = await waitFor(() => clipsLoaded && clipItems.some(c => c.name === clipLarge), 5000);
    if (!loaded) throw new Error('clipLarge not found: ' + clipLarge);
    const largeItem = clipItems.find(c => c.name === clipLarge);
    isMuted = true;
    const readyP = waitEvt(preview, 'loadeddata', 7000);
    selectClip(largeItem, true);
    await readyP;
    checks.videoWidth = preview.videoWidth || 0;
    checks.videoHeight = preview.videoHeight || 0;
    checks.duration = Number((preview.duration || 0).toFixed(2));

    let sampleLuma = 0;
    for (const ts of [0.5, 12.0, 24.5, 35.0]) {
      if (ts >= (preview.duration || 0) - 0.5) continue;
      const sp = waitEvt(preview, 'seeked', 5000);
      preview.currentTime = ts;
      await sp;
      if (Math.abs(ts - 24.5) < 0.2) {
        await sleep(80);
        const cv = document.createElement('canvas'); cv.width = 32; cv.height = 18;
        const cx = cv.getContext('2d'); cx.drawImage(preview, 0, 0, 32, 18);
        const d = cx.getImageData(0, 0, 32, 18).data;
        let s = 0; for (let i = 0; i < d.length; i += 4) s += 0.2126 * d[i] + 0.7152 * d[i+1] + 0.0722 * d[i+2];
        sampleLuma = Number((s / (32 * 18)).toFixed(2));
      }
    }
    checks.sampleLuma = sampleLuma;
    checks.largeAv1PlaySeekOk = (checks.videoWidth === 1920 && checks.videoHeight === 1080 && checks.duration >= 38 && sampleLuma > 20 && codecBanner.style.display !== 'flex');

    // 4. Slow-Mo Real-Time AudioWorklet + Natural Cinema Slow-Mo + Optional SFX Focus DSP Check
    checks.isSecureContext = Boolean(window.isSecureContext);
    isMuted = false;
    pitchMode = 'auto';
    sfxFocus = false;
    setSpeed(0.25);
    const badgeDefault25 = audioModeBadge.textContent;
    sfxFocus = true;
    setSpeed(0.25);
    const badge25 = audioModeBadge.textContent;
    setSpeed(0.50);
    const badge50 = audioModeBadge.textContent;
    setSpeed(0.75);
    const badge75 = audioModeBadge.textContent;
    setSpeed(0.25);
    const wavLoaded = await Promise.race([ensureWebAudioWindow(0, false), sleep(8000).then(() => false)]);
    checks.audioWorkletActive = Boolean(waWorkletReady && waNode);
    checks.workletErr = waLastErr;
    let dspQa = null;
    if (wavLoaded && waNode) {
      dspQa = await new Promise(resolve => {
        const tm = setTimeout(() => { waQaResolver = null; resolve(null); }, 4000);
        waQaResolver = res => { clearTimeout(tm); resolve(res); };
        waNode.port.postMessage({ type: 'qaMeasure', speed: 0.25 });
      });
    }
    checks.slowMoBadges = [badgeDefault25, badge25, badge50, badge75];
    checks.slowMoWavLoaded = Boolean(wavLoaded && waCache.frames > 48000);
    checks.dspQa = dspQa;
    sfxFocus = false;
    setSpeed(1.0);
    const waOff = (audioModeBadge.textContent === 'Native Audio');
    const badgesOk = (badgeDefault25 === 'Auto: Cinema Slow-Mo' && badge25 === 'Auto: Cinema + SFX' && badge50 === 'Auto: Cinema + SFX' && badge75 === 'Auto: Clean Pitch' && waOff);
    const dspOk = Boolean(dspQa && dspQa.realRms > 0.03 && dspQa.pvRms010 > 0.03 && dspQa.realPeak <= 1.0 && dspQa.realMaxDiff < 0.15 &&
                          dspQa.shotPeakEnv > 0.75 && dspQa.avgAmbEnv < 0.15 && dspQa.onsetCount === 1 && dspQa.sfxIsolationDb > 8.0);
    checks.slowMoOk = Boolean(checks.isSecureContext && checks.audioWorkletActive && badgesOk && checks.slowMoWavLoaded && dspOk);
    isMuted = true; applyPlaybackConfig();
)HTML";

    static constexpr const wchar_t* kScript2f = LR"HTML(
    // 5. Two-click same-spot Delete WHILE PLAYING clipLarge (must NOT trigger PIPELINE_ERROR_READ!)
    const card = Array.from(document.querySelectorAll('.clip-item')).find(n => n.dataset.clipName === clipLarge);
    if (!card) throw new Error('card missing for delete test');
    const delBtn = card.querySelector('.del-btn');
    if (!delBtn) throw new Error('del-btn missing');
    const r1 = delBtn.getBoundingClientRect();
    delBtn.click();
    const r2 = delBtn.getBoundingClientRect();
    const armedOk = (delBtn.textContent === 'Confirm') && delBtn.classList.contains('armed');
    const sameSpotOk = Math.abs(r1.left - r2.left) <= 1 && Math.abs(r1.top - r2.top) <= 1 && Math.abs(r1.width - r2.width) <= 1 && Math.abs(r1.height - r2.height) <= 1;
    delBtn.click();
    const gone = await waitFor(() => !clipItems.some(c => c.name === clipLarge), 4000);
    await sleep(250);
    checks.deleteArmedOk = armedOk;
    checks.deleteSameSpotOk = sameSpotOk;
    checks.deleteGoneOk = Boolean(gone);
    checks.deleteSelectedAfter = selectedClip;
    checks.deleteEmptyStageDisplay = emptyStage.style.display;
    checks.deleteSelectedClearedOk = (selectedClip === '');
    checks.deleteEmptyStageOk = (emptyStage.style.display !== 'none');
    checks.deleteBannerHiddenOk = (codecBanner.style.display !== 'flex');
    checks.deleteTwoClickOk = Boolean(gone && armedOk && sameSpotOk && checks.deleteSelectedClearedOk && checks.deleteBannerHiddenOk && checks.deleteEmptyStageOk);

    // 6. Active clip Rename check
    if (clipRename) {
      const renItem = clipItems.find(c => c.name === clipRename);
      if (!renItem) throw new Error('clipRename not found: ' + clipRename);
      const rp = waitEvt(preview, 'loadeddata', 5000);
      selectClip(renItem, true);
      await rp;
      requestRenameClip(clipRename, 'renamed_qa_clip.mp4');
      const renDone = await waitFor(() => selectedClip === 'renamed_qa_clip.mp4' && preview.videoWidth > 0, 5000);
      await sleep(200);
      checks.renameActiveOk = Boolean(renDone && codecBanner.style.display !== 'flex');
    } else {
      checks.renameActiveOk = true;
    }

    // 7. Capture Target badge & picker check + Replay Storage Mode toggle + Discord upfront guard + all FPS options
    const hasTargetUi = Boolean(telTarget && captureTargetQuick && captureTarget);
    setCaptureTarget('monitor');
    const switchedMon = (savedCaptureTarget === 'monitor' && captureTargetQuick.value === 'monitor');
    setCaptureTarget('auto_game');
    const switchedAuto = (savedCaptureTarget === 'auto_game' && captureTargetQuick.value === 'auto_game');
    const hasBufToggle = Boolean(optBufRam && optBufDisk && diskCapRow && ramCapRow);
    setReplayStorageMode('disk');
    const diskToggleOk = (replayStorageMode.value === 'disk' && diskCapRow.style.display === 'flex' && ramCapRow.style.display === 'none');
    setReplayStorageMode('ram');
    const ramToggleOk = (replayStorageMode.value === 'ram' && ramCapRow.style.display === 'flex' && diskCapRow.style.display === 'none');
    const fpsVals = Array.from(fps.options).map(o => o.value);
    const allFpsOk = ['30', '59.94', '60', '120', '144', '240'].every(v => fpsVals.includes(v));
    const guardBlockOk = !evaluateUiDiscordFeasibility(740, 9.95).canFit && evaluateUiDiscordFeasibility(30, 9.95).canFit;
    const desktopToggleOk = Boolean(btnDesktopCap && recordDesktop && recordDesktop.checked === false);
    const pttVals = pttKey ? Array.from(pttKey.options).map(o => o.value) : [];
    const settingsAuditOk = Boolean(audioMic && audioMic.checked === true && startWithWindows && startWithWindows.checked === true && audioSystemId && pttBadge && ['V', 'CAPS', 'LALT', 'TILDE', 'MOUSE4', 'MOUSE5'].every(v => pttVals.includes(v)));
    await sleep(100);
    checks.desktopToggleOk = desktopToggleOk;
    checks.settingsAuditOk = settingsAuditOk;
    checks.targetUiOk = Boolean(hasTargetUi && switchedMon && switchedAuto && hasBufToggle && diskToggleOk && ramToggleOk && allFpsOk && guardBlockOk && desktopToggleOk && settingsAuditOk);
    checks.allFpsOk = allFpsOk;
    checks.discordGuardOk = guardBlockOk;
  } catch (e) {
    errOut = e && e.message ? e.message : String(e);
  }
  const ok = !errOut && checks.f10LabelOk && checks.preset20mOk && checks.largeAv1PlaySeekOk && checks.slowMoOk && checks.deleteTwoClickOk && checks.renameActiveOk && checks.targetUiOk;
  send({ cmd: 'qaReport', ok, checks, error: errOut });
}
send({ cmd: 'init' });
send({ cmd: 'ping' });
</script>
</body>
</html>
)HTML";

    return std::wstring(kCss1) + kCss2 + kCss3 + kCss4 + kBody1 + kBody2 + kBody2b + kBody3 + kBody4 + kBody5 + kBody5b + kScript1 + kScript1b + kScript2 + kScript2_play + kScript2a + kScript2b + kScript2b2 + kScript2c + kScript2d + kScript2e + kScript2f;
}

} // namespace zerocap
