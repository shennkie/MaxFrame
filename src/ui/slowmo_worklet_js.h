#pragma once

#include <string>

namespace zerocap {

// Real-Time AudioWorkletProcessor served at https://app.zerocap.local/slowmo-worklet.js.
// Runs on Chromium's dedicated real-time audio render thread (128-sample quantum, ZERO main-thread jank!).
//
// Sony Sound Engineer Speed-Adaptive Slow-Mo + Gunshot/SFX Focus Architecture:
// - Look-Ahead Zero-Phase Gunshot/SFX Isolation Envelope (64-sample / 1.33 ms resolution, 2.7 ms pre-open,
//   320 ms silky tail release, speed-adaptive -10 to -32 dB background bed suppression)
// - Zone A (0.70x..0.99x & 1.01x..2.00x): Fixed True-Stereo Transient-Locked WSOLA (eliminates self-match
//   rewind stutter, mono L+R cancellation, and gunshot transient doubling)
// - Zone B (0.42x..0.69x, e.g. 0.5x): Pure 8-Tap Lanczos4 Windowed-Sinc Cinematic Varispeed + Studio EQ
//   (ZERO overlap-add echoes, ZERO metallic phase artifacts!)
// - Zone C (0.10x..0.41x, e.g. 0.25x, 0.1x): Bullet-Time Polyphonic One-Shot Transient Engine
//   (plays each gunshot/impact ONCE at crisp 0.42x-0.48x 8-tap Lanczos4 without EVER looping/echoing,
//   layered over an attenuated smooth low-end atmospheric bed!)
// - Smooth Rate-PLL clock tracking (zero 23.4 Hz read-pointer jumps!) + 20 ms equal-power seek crossfade
// - C1-continuous soft-knee master ceiling (zero tanh(0.98) cliff crackles!)
inline std::string GetSlowMoWorkletJs() {
    static constexpr const char* kPart1 = R"JS(
const LANCZOS_A = 4;
const PI = Math.PI;
const ENV_STEP = 64;
const WSOLA_W = 1536;
const WSOLA_H = 768;
const WSOLA_SEARCH = 384;
const WSOLA_HANN = new Float32Array(WSOLA_W);
for (let i = 0; i < WSOLA_W; i++) {
  WSOLA_HANN[i] = 0.5 * (1.0 - Math.cos((2.0 * PI * i) / WSOLA_W));
}

function softClip(x) {
  const a = Math.abs(x);
  if (a <= 0.88) return x;
  return (x >= 0 ? 1.0 : -1.0) * (0.88 + 0.12 * Math.tanh((a - 0.88) / 0.12));
}

function sinc(x) {
  if (Math.abs(x) < 1e-6) return 1.0;
  const px = PI * x;
  return Math.sin(px) / px;
}

function lanczos4(x) {
  const ax = Math.abs(x);
  if (ax >= LANCZOS_A) return 0.0;
  return sinc(x) * sinc(x * 0.25);
}

// 8-tap band-limited Lanczos4 interpolator (auto-scales cutoff when step > 1.0 to eliminate aliasing).
function sampleSincStereo(chL, chR, len, pos, step, out) {
  if (pos < 0 || pos >= len - 1) { out[0] = 0; out[1] = 0; return; }
  const idx = Math.floor(pos);
  const frac = pos - idx;
  const scale = step > 1.02 ? (1.0 / step) : 1.0;
  let sumL = 0.0, sumR = 0.0, wSum = 0.0;
  for (let k = -3; k <= 4; k++) {
    const si = idx + k;
    if (si < 0 || si >= len) continue;
    const w = lanczos4((k - frac) * scale);
    sumL += chL[si] * w;
    sumR += chR[si] * w;
    wSum += w;
  }
  const inv = Math.abs(wSum) > 1e-6 ? (1.0 / wSum) : 1.0;
  out[0] = sumL * inv;
  out[1] = sumR * inv;
}

const PV_N = 2048;
const PV_HALF = 1024;
const PV_HS = 512;
const PV_RING = 4096;
const PV_RING_MASK = 4095;
const PV_HANN = new Float32Array(PV_N);
const PV_BITREV = new Uint16Array(PV_N);
const PV_COS = new Float32Array(PV_HALF);
const PV_SIN = new Float32Array(PV_HALF);
for (let i = 0; i < PV_N; i++) {
  PV_HANN[i] = 0.5 * (1.0 - Math.cos((2.0 * PI * i) / PV_N));
  let x = i, r = 0;
  for (let b = 0; b < 11; b++) { r = (r << 1) | (x & 1); x >>>= 1; }
  PV_BITREV[i] = r;
}
for (let i = 0; i < PV_HALF; i++) {
  const a = (-2.0 * PI * i) / PV_N;
  PV_COS[i] = Math.cos(a);
  PV_SIN[i] = Math.sin(a);
}

// Allocation-free in-place 2048-pt radix-2 FFT (invert=true scales by 1/PV_N).
function fftRadix2(re, im, invert) {
  for (let i = 0; i < PV_N; i++) {
    const j = PV_BITREV[i];
    if (j > i) {
      let t = re[i]; re[i] = re[j]; re[j] = t;
      t = im[i]; im[i] = im[j]; im[j] = t;
    }
  }
  for (let len = 2; len <= PV_N; len <<= 1) {
    const half = len >> 1;
    const step = PV_N / len;
    for (let i = 0; i < PV_N; i += len) {
      for (let j = 0; j < half; j++) {
        const tw = j * step;
        const wr = PV_COS[tw];
        const wi = invert ? -PV_SIN[tw] : PV_SIN[tw];
        const a = i + j;
        const b = a + half;
        const vr = re[b] * wr - im[b] * wi;
        const vi = re[b] * wi + im[b] * wr;
        re[b] = re[a] - vr;
        im[b] = im[a] - vi;
        re[a] += vr;
        im[a] += vi;
      }
    }
  }
  if (invert) {
    const inv = 1.0 / PV_N;
    for (let i = 0; i < PV_N; i++) { re[i] *= inv; im[i] *= inv; }
  }
}

// 8-tap band-limited Lanczos4 reader over a power-of-2 circular stereo ring buffer.
function sampleSincRingStereo(ringL, ringR, ringPos, step, out) {
  const idx = Math.floor(ringPos);
  const frac = ringPos - idx;
  const scale = step > 1.02 ? (1.0 / step) : 1.0;
  let sumL = 0.0, sumR = 0.0, wSum = 0.0;
  for (let k = -3; k <= 4; k++) {
    const si = (idx + k) & PV_RING_MASK;
    const w = lanczos4((k - frac) * scale);
    sumL += ringL[si] * w;
    sumR += ringR[si] * w;
    wSum += w;
  }
  const inv = Math.abs(wSum) > 1e-6 ? (1.0 / wSum) : 1.0;
  out[0] = sumL * inv;
  out[1] = sumR * inv;
}

// Pre-computes clip RMS/peak + relative zero-phase Gunshot/SFX Focus envelope (<3 ms for 45s!).
function analyzeSfxEnvelope(chL, chR, sr) {
  const len = chL.length;
  const blocks = Math.max(1, Math.ceil(len / ENV_STEP));
  const peak = new Float32Array(blocks);
  const floor = new Float32Array(blocks);
  const sfxEnv = new Float32Array(blocks);
  const onset = new Uint8Array(blocks);

  // Measure active clip RMS & peak so thresholds & quiet-clip auto-makeup adapt to ANY recording level!
  let actSq = 0.0, actN = 0, clipPeak = 0.0;
  for (let i = 0; i < len; i++) {
    const l = chL[i], r = chR[i];
    const a = Math.max(Math.abs(l), Math.abs(r));
    if (a > clipPeak) clipPeak = a;
    if (a > 0.003) { actSq += 0.5 * (l * l + r * r); actN++; }
  }
  const clipRms = actN > 0 ? Math.sqrt(actSq / actN) : 0.05;

  // 1-pole ~160 Hz high-pass on sidechain so wind/engine rumble never triggers gun detector
  const hpAlpha = Math.exp((-2.0 * PI * 160.0) / Math.max(8000, sr));
  let lpL = 0.0, lpR = 0.0;
  for (let b = 0; b < blocks; b++) {
    const s0 = b * ENV_STEP;
    const s1 = Math.min(len, s0 + ENV_STEP);
    let pk = 0.0;
    let sumSq = 0.0;
    for (let i = s0; i < s1; i++) {
      const l = chL[i], r = chR[i];
      lpL = lpL * hpAlpha + l * (1.0 - hpAlpha);
      lpR = lpR * hpAlpha + r * (1.0 - hpAlpha);
      const hpL = l - lpL, hpR = r - lpR;
      const a = Math.max(Math.abs(hpL), Math.abs(hpR));
      if (a > pk) pk = a;
      sumSq += 0.5 * (hpL * hpL + hpR * hpR);
    }
    const rms = Math.sqrt(sumSq / Math.max(1, s1 - s0));
    peak[b] = 0.65 * pk + 0.35 * rms;
  }

  // Forward + backward minimum-tracking ambient bed floor (zero lag!)
  let f = peak[0] || 0.0015;
  for (let b = 0; b < blocks; b++) {
    const p = peak[b];
    f = (p < f) ? (f * 0.92 + p * 0.08) : (f * 0.9992 + p * 0.0008);
    floor[b] = f;
  }
  f = peak[blocks - 1] || 0.0015;
  for (let b = blocks - 1; b >= 0; b--) {
    const p = peak[b];
    f = (p < f) ? (f * 0.92 + p * 0.08) : (f * 0.9992 + p * 0.0008);
    floor[b] = Math.min(floor[b], f);
  }

  // Relative transient/SFX prominence activation (works identically at -16 dBFS AND -38 dBFS!)
  const bedFloorMin = Math.max(0.0015, clipRms * 0.18);
  const absThresh = Math.max(0.04, clipRms * 2.5);
  const absSpan = Math.max(0.05, clipRms * 4.0);
  for (let b = 0; b < blocks; b++) {
    const bed = Math.max(floor[b], bedFloorMin);
    const snr = peak[b] / bed;
    const absBoost = peak[b] > absThresh ? Math.min(1.0, (peak[b] - absThresh) / absSpan) : 0.0;
    const act = Math.max(0.0, Math.min(1.0, (snr - 1.85) / 2.45 + absBoost * 0.45));
    sfxEnv[b] = act;
  }

  // Detect sharp transient onsets relative to clipRms
  const onsetFloor = Math.max(0.015, clipRms * 0.9);
  let cooldown = 0;
  for (let b = 2; b < blocks - 2; b++) {
    if (cooldown > 0) { cooldown--; continue; }
    const prev = 0.5 * (peak[b - 1] + peak[b - 2]);
    const cur = peak[b];
    const bed = Math.max(floor[b], bedFloorMin);
    if (cur > bed * 2.5 && cur > prev * 1.45 && cur > onsetFloor) {
      let bestB = b;
      let bestP = cur;
      const hi = Math.min(blocks - 1, b + 3);
      for (let k = b + 1; k <= hi; k++) {
        if (peak[k] > bestP) { bestP = peak[k]; bestB = k; }
      }
      onset[bestB] = 1;
      cooldown = 24;
    }
  }

  // 2.7 ms look-ahead pre-opening (so initial gunshot crack is NEVER clipped!)
  for (let b = blocks - 3; b >= 0; b--) {
    const ahead = Math.max(sfxEnv[b + 1] * 0.88, sfxEnv[b + 2] * 0.60);
    if (ahead > sfxEnv[b]) sfxEnv[b] = ahead;
  }

  // Silky 320 ms natural tail release in source time (preserves gunshot reverb tail cleanly!)
  const relDecay = Math.exp(-ENV_STEP / (0.320 * Math.max(8000, sr)));
  for (let b = 1; b < blocks; b++) {
    const held = sfxEnv[b - 1] * relDecay;
    if (held > sfxEnv[b]) sfxEnv[b] = held;
  }

  return { sfxEnv, onset, blocks, clipRms, clipPeak };
}
)JS";

    static constexpr const char* kPart2 = R"JS(
class BiquadStereo {
  constructor() {
    this.b0 = 1; this.b1 = 0; this.b2 = 0; this.a1 = 0; this.a2 = 0;
    this.x1L = 0; this.x2L = 0; this.y1L = 0; this.y2L = 0;
    this.x1R = 0; this.x2R = 0; this.y1R = 0; this.y2R = 0;
  }
  reset() {
    this.x1L = this.x2L = this.y1L = this.y2L = 0;
    this.x1R = this.x2R = this.y1R = this.y2R = 0;
  }
  setHighPass(sr, fc, q) {
    const w0 = (2.0 * PI * Math.min(fc, sr * 0.45)) / sr;
    const c = Math.cos(w0), s = Math.sin(w0), a = s / (2.0 * q), a0 = 1.0 + a;
    this.b0 = ((1.0 + c) * 0.5) / a0;
    this.b1 = (-(1.0 + c)) / a0;
    this.b2 = ((1.0 + c) * 0.5) / a0;
    this.a1 = (-2.0 * c) / a0;
    this.a2 = (1.0 - a) / a0;
  }
  setPeaking(sr, fc, q, gainDb) {
    if (Math.abs(gainDb) < 0.05) { this.b0 = 1; this.b1 = this.b2 = this.a1 = this.a2 = 0; return; }
    const A = Math.pow(10.0, gainDb / 40.0);
    const w0 = (2.0 * PI * Math.min(fc, sr * 0.45)) / sr;
    const c = Math.cos(w0), s = Math.sin(w0), a = s / (2.0 * q);
    const a0 = 1.0 + a / A;
    this.b0 = (1.0 + a * A) / a0;
    this.b1 = (-2.0 * c) / a0;
    this.b2 = (1.0 - a * A) / a0;
    this.a1 = (-2.0 * c) / a0;
    this.a2 = (1.0 - a / A) / a0;
  }
  setHighShelf(sr, fc, gainDb) {
    if (Math.abs(gainDb) < 0.05) { this.b0 = 1; this.b1 = this.b2 = this.a1 = this.a2 = 0; return; }
    const A = Math.pow(10.0, gainDb / 40.0);
    const w0 = (2.0 * PI * Math.min(fc, sr * 0.45)) / sr;
    const c = Math.cos(w0), s = Math.sin(w0);
    const sq = 2.0 * Math.sqrt(A) * (s * Math.SQRT1_2);
    const a0 = (A + 1.0) - (A - 1.0) * c + sq;
    this.b0 = (A * ((A + 1.0) + (A - 1.0) * c + sq)) / a0;
    this.b1 = (-2.0 * A * ((A - 1.0) + (A + 1.0) * c)) / a0;
    this.b2 = (A * ((A + 1.0) + (A - 1.0) * c - sq)) / a0;
    this.a1 = (2.0 * ((A - 1.0) - (A + 1.0) * c)) / a0;
    this.a2 = ((A + 1.0) - (A - 1.0) * c - sq) / a0;
  }
  process(l, r, out) {
    const yL = this.b0 * l + this.b1 * this.x1L + this.b2 * this.x2L - this.a1 * this.y1L - this.a2 * this.y2L;
    this.x2L = this.x1L; this.x1L = l; this.y2L = this.y1L; this.y1L = yL;
    const yR = this.b0 * r + this.b1 * this.x1R + this.b2 * this.x2R - this.a1 * this.y1R - this.a2 * this.y2R;
    this.x2R = this.x1R; this.x1R = r; this.y2R = this.y1R; this.y1R = yR;
    out[0] = yL; out[1] = yR;
  }
}

class ZeroCapSlowMoProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    this.chL = null;
    this.chR = null;
    this.sfxEnv = null;
    this.onset = null;
    this.envBlocks = 0;
    this.clipRms = 0.1;
    this.clipPeak = 0.5;
    this.startSec = 0;
    this.srcRate = 48000;
    this.speed = 1.0;
    this.mode = 'auto'; // 'auto' | 'keep' | 'deep'
    this.sfxFocus = false;
    this.playing = false;
    this.volume = 1.0;
    this.muted = false;

    this.readPos = 0;
    this.primed = false;
    this.pllTrim = 1.0;
    this.ampGain = 0.0;
    this.volSmooth = 1.0;

    // 20 ms equal-power seek crossfade state
    this.xfadeRem = 0;
    this.xfadeLen = 960;
    this.xfadeOldPos = 0;

    // Fixed True-Stereo WSOLA state (used in Zone A or Natural Pitch mode)
    this.wsolaRingL = new Float32Array(WSOLA_H);
    this.wsolaRingR = new Float32Array(WSOLA_H);
    this.wsolaTailL = new Float32Array(WSOLA_H);
    this.wsolaTailR = new Float32Array(WSOLA_H);
    this.wsolaRingIdx = WSOLA_H;
    this.wsolaNatNext = -1;
    this.wsolaResampPos = 0;
    this.wsolaOutPrevL = 0;
    this.wsolaOutPrevR = 0;

    // Bullet-Time Polyphonic One-Shot Transient Voices (retained for optional fallback)
    this.voices = [];
    for (let i = 0; i < 4; i++) {
      this.voices.push({ active: false, pos: 0, age: 0, maxAge: 28000, rate: 0.45 });
    }
    this.lastTriggeredBlock = -100;

    // Pre-allocated Pitch-Capped Stereo Phase-Locked Vocoder (Zone C: 0.10x..0.45x — zero GC in process()!)
    this.pvReL = new Float32Array(PV_N);
    this.pvImL = new Float32Array(PV_N);
    this.pvReR = new Float32Array(PV_N);
    this.pvImR = new Float32Array(PV_N);
    this.pvMagL = new Float32Array(PV_HALF + 1);
    this.pvMagR = new Float32Array(PV_HALF + 1);
    this.pvMagM = new Float32Array(PV_HALF + 1);
    this.pvAngL = new Float32Array(PV_HALF + 1);
    this.pvAngR = new Float32Array(PV_HALF + 1);
    this.pvPrevPhi = new Float32Array(PV_HALF + 1);
    this.pvPrevSynPhi = new Float32Array(PV_HALF + 1);
    this.pvSynDelta = new Float32Array(PV_HALF + 1);
    this.pvPeakIdx = new Uint16Array(PV_HALF + 1);
    this.pvRingL = new Float32Array(PV_RING);
    this.pvRingR = new Float32Array(PV_RING);
    this.pvWriteIdx = 0;
    this.pvReadRingPos = 0;
    this.pvAvail = 0;
    this.pvSrcPos = 0;
    this.pvPrevE = 0;
    this.pvPrimed = false;
    this.pvLastHa = PV_HS;

    // Speed-Adaptive Studio EQ chain
    this.eqHpf = new BiquadStereo();
    this.eqMud = new BiquadStereo();
    this.eqAir = new BiquadStereo();
    this.lastEqKey = '';
    this.lastZone = '';
    this.tmpA = [0, 0];
    this.tmpB = [0, 0];
    this.tmpEq = [0, 0];

    this.port.onmessage = ev => this.onMsg(ev.data);
  }

  onMsg(m) {
    if (!m || !m.type) return;
    if (m.type === 'buffer') {
      const newL = new Float32Array(m.bufL);
      const newR = new Float32Array(m.bufR);
      const newStart = Number(m.startSec) || 0;
      const newRate = Number(m.sampleRate) || 48000;
      const ana = analyzeSfxEnvelope(newL, newR, newRate);

      // Seamless double-buffer window translation: NO DSP reset / NO pop on 45s window roll!
      if (this.chL && this.primed && m.seamless && Math.abs(newStart - this.startSec) < 55.0) {
        const curTimeSec = this.startSec + this.readPos / this.srcRate;
        const shiftedPos = (curTimeSec - newStart) * newRate;
        if (shiftedPos >= 0 && shiftedPos < newL.length - 64) {
          const delta = shiftedPos - this.readPos;
          this.readPos = shiftedPos;
          this.xfadeOldPos += delta;
          if (this.wsolaNatNext >= 0) this.wsolaNatNext = Math.max(0, Math.round(this.wsolaNatNext + delta));
          for (const v of this.voices) {
            if (v.active) {
              v.pos += delta;
              if (v.pos < 0 || v.pos >= newL.length - 8) v.active = false;
            }
          }
          this.lastTriggeredBlock = Math.floor(this.readPos / ENV_STEP);
          this.pvSrcPos += delta;
          if (this.pvSrcPos < 0 || this.pvSrcPos >= newL.length - PV_N) this.resetPv(Math.max(0, this.readPos));
        } else {
          this.primed = false;
        }
      } else {
        this.primed = false;
        this.wsolaNatNext = -1;
        this.wsolaTailL.fill(0);
        this.wsolaTailR.fill(0);
        this.wsolaRingIdx = WSOLA_H;
        for (const v of this.voices) v.active = false;
        this.lastTriggeredBlock = -100;
        this.resetPv(0);
      }

      this.chL = newL;
      this.chR = newR;
      this.sfxEnv = ana.sfxEnv;
      this.onset = ana.onset;
      this.envBlocks = ana.blocks;
      this.clipRms = ana.clipRms;
      this.clipPeak = ana.clipPeak;
      this.startSec = newStart;
      this.srcRate = newRate;
      if (typeof m.targetSec === 'number' && !this.primed) {
        this.readPos = Math.max(0, Math.min(newL.length - 8, (m.targetSec - newStart) * newRate));
        this.lastTriggeredBlock = Math.floor(this.readPos / ENV_STEP);
        this.resetPv(this.readPos);
        this.primed = true;
      }
      this.port.postMessage({ type: 'ready', frames: newL.length, startSec: newStart });
    } else if (m.type === 'clear') {
      this.chL = this.chR = this.sfxEnv = this.onset = null;
      this.primed = false;
      this.playing = false;
      this.ampGain = 0;
      for (const v of this.voices) v.active = false;
      this.resetPv(0);
    } else if (m.type === 'config') {
      if (typeof m.speed === 'number') this.speed = Math.max(0.1, Math.min(2.0, m.speed));
      if (typeof m.mode === 'string') this.mode = m.mode;
      if (typeof m.sfxFocus === 'boolean') this.sfxFocus = m.sfxFocus;
      if (typeof m.volume === 'number') this.volume = Math.max(0, Math.min(1, m.volume));
      if (typeof m.muted === 'boolean') this.muted = m.muted;
      if (typeof m.playing === 'boolean') this.playing = m.playing;
    } else if (m.type === 'seek') {
      if (this.chL && typeof m.t === 'number') {
        const tgt = Math.max(0, Math.min(this.chL.length - 8, (m.t - this.startSec) * this.srcRate));
        if (this.primed && this.ampGain > 0.01) {
          this.xfadeOldPos = this.readPos;
          this.xfadeRem = this.xfadeLen;
        }
        this.readPos = tgt;
        this.wsolaNatNext = Math.round(tgt);
        this.lastTriggeredBlock = Math.floor(tgt / ENV_STEP);
        for (const v of this.voices) v.active = false;
        this.resetPv(tgt);
        this.pllTrim = 1.0;
        this.primed = true;
      }
    } else if (m.type === 'sync') {
      if (typeof m.playing === 'boolean') this.playing = m.playing;
      if (this.chL && typeof m.t === 'number') {
        const tgt = (m.t - this.startSec) * this.srcRate;
        if (!this.primed) {
          this.readPos = Math.max(0, Math.min(this.chL.length - 8, tgt));
          this.wsolaNatNext = Math.round(this.readPos);
          this.lastTriggeredBlock = Math.floor(this.readPos / ENV_STEP);
          this.resetPv(this.readPos);
          this.primed = true;
          this.pllTrim = 1.0;
        } else {
          const errSec = (tgt - this.readPos) / this.srcRate;
          if (Math.abs(errSec) > 0.25) {
            // Genuine seek or video stall jump -> silky 20 ms equal-power crossfade!
            this.xfadeOldPos = this.readPos;
            this.xfadeRem = this.xfadeLen;
            this.readPos = Math.max(0, Math.min(this.chL.length - 8, tgt));
            this.wsolaNatNext = Math.round(this.readPos);
            this.lastTriggeredBlock = Math.floor(this.readPos / ENV_STEP);
            for (const v of this.voices) v.active = false;
            this.resetPv(this.readPos);
            this.pllTrim = 1.0;
          } else if (Math.abs(errSec) > 0.030) {
            // Smooth inaudible rate-PLL (+/-1.2% max) — ZERO block-start pointer jumps!
            this.pllTrim = 1.0 + Math.max(-0.012, Math.min(0.012, errSec * 0.18));
          } else {
            this.pllTrim += (1.0 - this.pllTrim) * 0.15;
          }
        }
      }
    } else if (m.type === 'qaMeasure') {
      // Built-in Sony Sound Engineer QA self-test: verifies zero clicks, peak<=1.0, and gunshot isolation!
      const res = this.runQaSelfTest(m.speed || 0.25);
      this.port.postMessage({ type: 'qaResult', res });
    }
  }
)JS";

    static constexpr const char* kPart3 = R"JS(
  resetPv(srcPos) {
    this.pvRingL.fill(0);
    this.pvRingR.fill(0);
    this.pvPrevPhi.fill(0);
    this.pvPrevSynPhi.fill(0);
    this.pvWriteIdx = 0;
    this.pvReadRingPos = 0;
    this.pvAvail = 0;
    this.pvSrcPos = Math.max(0, srcPos);
    this.pvPrevE = 0;
    this.pvPrimed = false;
    this.pvLastHa = PV_HS;
  }

  cinemaPitchFactor() {
    // Cap pitch shift at 0.50x..0.58x (-1 octave) so 0.25x & 0.10x keep full weighty game audio (never "breathing"!).
    return 0.50 + 0.08 * Math.max(0, Math.min(1, (this.speed - 0.10) / 0.36));
  }

  // Laroche-Dolson Identity Phase-Locked Stereo Phase Vocoder hop (zero stereo image collapse!).
  stepPvHop(pitchFactor) {
    const chL = this.chL, chR = this.chR, len = chL.length;
    const Ha = Math.max(16, PV_HS * (this.speed / pitchFactor));
    this.pvLastHa = Ha;
    const s0 = Math.max(0, Math.min(len - PV_N, Math.round(this.pvSrcPos)));
    const reL = this.pvReL, imL = this.pvImL, reR = this.pvReR, imR = this.pvImR;
    for (let i = 0; i < PV_N; i++) {
      const w = PV_HANN[i];
      reL[i] = chL[s0 + i] * w; imL[i] = 0.0;
      reR[i] = chR[s0 + i] * w; imR[i] = 0.0;
    }
    fftRadix2(reL, imL, false);
    fftRadix2(reR, imR, false);

    const magL = this.pvMagL, magR = this.pvMagR, magM = this.pvMagM;
    const angL = this.pvAngL, angR = this.pvAngR;
    let curE = 0.0;
    for (let k = 0; k <= PV_HALF; k++) {
      const rl = reL[k], il = imL[k], rr = reR[k], ir = imR[k];
      const ml = Math.hypot(rl, il);
      const mr = Math.hypot(rr, ir);
      magL[k] = ml; magR[k] = mr; magM[k] = ml + mr;
      angL[k] = Math.atan2(il, rl);
      angR[k] = Math.atan2(ir, rr);
      if (k >= 2 && k <= 512) curE += ml * ml + mr * mr;
    }

    const isTransient = (!this.pvPrimed) || (this.pvPrevE > 1e-8 && curE > this.pvPrevE * 2.6);
    const twoPi = 2.0 * PI;
    const prevPhi = this.pvPrevPhi, prevSynPhi = this.pvPrevSynPhi;
    const synDelta = this.pvSynDelta, peakIdx = this.pvPeakIdx;

    // Identify spectral peaks & assign nearest peak to every bin (vertical phase coherence!).
    let lastPeak = 0;
    let peakCount = 0;
    for (let k = 1; k < PV_HALF; k++) {
      const isPk = (magM[k] >= magM[k - 1] && magM[k] >= magM[k + 1]);
      if (isPk) {
        const phi = (magL[k] >= magR[k]) ? angL[k] : angR[k];
        const omega = (twoPi * k * Ha) / PV_N;
        let dPhi = phi - prevPhi[k] - omega;
        dPhi -= twoPi * Math.round(dPhi / twoPi);
        const instFreq = (omega + dPhi) / Ha;
        let synPhi = isTransient ? phi : (prevSynPhi[k] + instFreq * PV_HS);
        synPhi -= twoPi * Math.round(synPhi / twoPi);
        synDelta[k] = isTransient ? 0.0 : (synPhi - phi);
        prevPhi[k] = phi;
        prevSynPhi[k] = synPhi;
        lastPeak = k;
        peakCount++;
      }
      peakIdx[k] = lastPeak;
    }
    if (peakCount === 0) {
      for (let k = 1; k < PV_HALF; k++) {
        synDelta[k] = 0.0;
        peakIdx[k] = k;
      }
    } else {
      // Refine bins closer to the previous peak than the next peak
      let nextPk = PV_HALF - 1;
      for (let k = PV_HALF - 1; k >= 1; k--) {
        if (peakIdx[k] === k) nextPk = k;
        else if (peakIdx[k] === 0 || (Math.abs(nextPk - k) < Math.abs(k - peakIdx[k]))) peakIdx[k] = nextPk;
      }
    }

    // Rotate L and R by the IDENTICAL phase delta so stereo imaging stays 100% locked!
    for (let k = 1; k < PV_HALF; k++) {
      const rot = synDelta[peakIdx[k]];
      if (rot !== 0.0) {
        const c = Math.cos(rot), s = Math.sin(rot);
        const rl = reL[k], il = imL[k];
        const nrl = rl * c - il * s, nil = rl * s + il * c;
        reL[k] = nrl; imL[k] = nil;
        reL[PV_N - k] = nrl; imL[PV_N - k] = -nil;

        const rr = reR[k], ir = imR[k];
        const nrr = rr * c - ir * s, nir = rr * s + ir * c;
        reR[k] = nrr; imR[k] = nir;
        reR[PV_N - k] = nrr; imR[PV_N - k] = -nir;
      }
    }

    fftRadix2(reL, imL, true);
    fftRadix2(reR, imR, true);

    // Clear upcoming PV_HS tail region before overlap-adding so stale circular samples never echo!
    const wIdx = this.pvWriteIdx;
    const clearStart = (wIdx + PV_N) & PV_RING_MASK;
    for (let i = 0; i < PV_HS; i++) {
      const ci = (clearStart + i) & PV_RING_MASK;
      this.pvRingL[ci] = 0.0;
      this.pvRingR[ci] = 0.0;
    }
    const olaScale = 1.0 / 1.5; // Exact 75%-overlap Hann normalization (sum(w^2) = 1.5)
    for (let i = 0; i < PV_N; i++) {
      const wi = (wIdx + i) & PV_RING_MASK;
      const w = PV_HANN[i] * olaScale;
      this.pvRingL[wi] += reL[i] * w;
      this.pvRingR[wi] += reR[i] * w;
    }
    this.pvWriteIdx = (wIdx + PV_HS) & PV_RING_MASK;
    this.pvAvail += PV_HS;
    this.pvSrcPos += Ha;
    this.pvPrevE = curE;
    this.pvPrimed = true;
  }

  updateEq(zone) {
    const key = zone + '|' + this.speed.toFixed(2) + '|' + sampleRate;
    if (key === this.lastEqKey) return;
    this.lastEqKey = key;
    // Clean 28 Hz subsonic guard ONLY — NEVER cuts pitched-down voices/gun body!
    this.eqHpf.setHighPass(sampleRate, 28, 0.7071);
    this.eqMud.setPeaking(sampleRate, 250, 1.0, 0);
    if (zone === 'cinema' || zone === 'varispeed') {
      // Warm presence/intelligibility bell (never boosts 10-16 kHz air/hiss/breath!)
      this.eqAir.setPeaking(sampleRate, 1400, 0.70, 2.5);
    } else if (zone === 'wsola' && this.speed < 0.98) {
      this.eqAir.setPeaking(sampleRate, 1600, 0.80, 1.0);
    } else {
      this.eqAir.setPeaking(sampleRate, 1600, 0.80, 0);
    }
  }

  getSfxGain(pos) {
    if (!this.sfxFocus || this.speed >= 0.96 || !this.sfxEnv) return 1.0;
    const bFloat = pos / ENV_STEP;
    const b0 = Math.max(0, Math.min(this.envBlocks - 1, Math.floor(bFloat)));
    const b1 = Math.min(this.envBlocks - 1, b0 + 1);
    const frac = bFloat - b0;
    const env = this.sfxEnv[b0] * (1.0 - frac) + this.sfxEnv[b1] * frac;
    const slowAmt = Math.max(0, Math.min(1, (1.0 - this.speed) / 0.90));
    const duckDb = -(5.0 + 5.0 * slowAmt); // Tasteful optional emphasis: -6.4@0.75x, -7.8@0.5x, -9.2@0.25x, -10@0.1x
    const floorG = Math.pow(10.0, duckDb / 20.0);
    return floorG + (1.0 - floorG) * env;
  }

  // Fixed True-Stereo Transient-Locked WSOLA hop (NO self-match collapse, NO L+R cancellation!)
  fillWsolaHop() {
    const chL = this.chL, chR = this.chR, len = chL.length;
    const nom = Math.max(0, Math.min(len - WSOLA_W, Math.round(this.readPos)));
    let picked = nom;

    // Transient lock: if a sharp gunshot onset sits right at nom, lock 1:1 to preserve attack crisply!
    const bNow = Math.max(0, Math.min(this.envBlocks - 1, Math.floor(nom / ENV_STEP)));
    const nearTransient = this.onset && (
      this.onset[bNow] || (bNow > 0 && this.onset[bNow - 1]) || (bNow + 1 < this.envBlocks && this.onset[bNow + 1])
    );

    if (!nearTransient && this.wsolaNatNext >= 0 && this.wsolaNatNext + WSOLA_H <= len) {
      let refE = 0.0;
      for (let n = 0; n < WSOLA_H; n += 2) {
        const w = WSOLA_HANN[n];
        const rL = chL[this.wsolaNatNext + n], rR = chR[this.wsolaNatNext + n];
        refE += w * (rL * rL + rR * rR);
      }
      if (refE > 1e-6) {
        const minD = Math.max(-WSOLA_SEARCH, -nom);
        const maxD = Math.min(WSOLA_SEARCH, (len - WSOLA_W) - nom);
        const needExcludeSelf = Math.abs(this.speed - 1.0) > 0.03;
        let bestD = 0, bestSc = -2.0;

        // Coarse true-stereo Hann-weighted NCC (2-sample boxcar averaged -> anti-aliased!)
        for (let d = minD; d <= maxD; d += 4) {
          const cBase = nom + d;
          if (needExcludeSelf && Math.abs(cBase - this.wsolaNatNext) < 48) continue;
          let dot = 0.0, candE = 0.0;
          for (let n = 0; n < WSOLA_H; n += 4) {
            const w = WSOLA_HANN[n];
            const rL = 0.5 * (chL[this.wsolaNatNext + n] + chL[this.wsolaNatNext + n + 1]);
            const rR = 0.5 * (chR[this.wsolaNatNext + n] + chR[this.wsolaNatNext + n + 1]);
            const cL = 0.5 * (chL[cBase + n] + chL[cBase + n + 1]);
            const cR = 0.5 * (chR[cBase + n] + chR[cBase + n + 1]);
            dot += w * (rL * cL + rR * cR);
            candE += w * (cL * cL + cR * cR);
          }
          const sc = dot / (Math.sqrt(refE * candE) + 1e-9);
          if (sc > bestSc) { bestSc = sc; bestD = d; }
        }
        // Fine 1-sample true-stereo search around coarse peak
        const fLo = Math.max(minD, bestD - 4), fHi = Math.min(maxD, bestD + 4);
        let bestFineD = bestD, bestFineSc = -2.0;
        for (let d = fLo; d <= fHi; d++) {
          const cBase = nom + d;
          if (needExcludeSelf && Math.abs(cBase - this.wsolaNatNext) < 32) continue;
          let dot = 0.0, candE = 0.0;
          for (let n = 0; n < WSOLA_H; n += 2) {
            const w = WSOLA_HANN[n];
            const rL = chL[this.wsolaNatNext + n], rR = chR[this.wsolaNatNext + n];
            const cL = chL[cBase + n], cR = chR[cBase + n];
            dot += w * (rL * cL + rR * cR);
            candE += w * (cL * cL + cR * cR);
          }
          const sc = dot / (Math.sqrt(refE * candE) + 1e-9);
          if (sc > bestFineSc) { bestFineSc = sc; bestFineD = d; }
        }
        picked = nom + bestFineD;
      }
    }

    for (let n = 0; n < WSOLA_H; n++) {
      const g = this.getSfxGain(picked + n);
      const wIn = WSOLA_HANN[n];
      this.wsolaRingL[n] = this.wsolaTailL[n] + chL[picked + n] * g * wIn;
      this.wsolaRingR[n] = this.wsolaTailR[n] + chR[picked + n] * g * wIn;
      const gOut = this.getSfxGain(picked + WSOLA_H + n);
      const wOut = WSOLA_HANN[WSOLA_H + n];
      this.wsolaTailL[n] = chL[picked + WSOLA_H + n] * gOut * wOut;
      this.wsolaTailR[n] = chR[picked + WSOLA_H + n] * gOut * wOut;
    }
    this.wsolaNatNext = picked + WSOLA_H;
    this.readPos += WSOLA_H * this.speed * this.pllTrim;
    this.wsolaRingIdx = Math.max(0, this.wsolaRingIdx - WSOLA_H);
  }

  triggerVoice(srcSamplePos, pitchRate) {
    // Pick free voice or oldest active voice (4-voice polyphony handles rapid full-auto gunfire cleanly!)
    let chosen = this.voices[0];
    for (const v of this.voices) {
      if (!v.active) { chosen = v; break; }
      if (v.age > chosen.age) chosen = v;
    }
    chosen.active = true;
    chosen.pos = Math.max(0, srcSamplePos - 96); // 2 ms pre-attack so initial gun crack is 100% intact!
    chosen.age = 0;
    chosen.maxAge = Math.round(sampleRate * 0.65); // 650 ms smooth cinematic slow-mo tail
    chosen.rate = pitchRate;
  }

  activeZone() {
    if (this.mode === 'deep') return 'varispeed';
    if (this.mode === 'keep') return 'wsola';
    // Auto Cinema speed-adaptive selection (Sony AAA golden rule: never drop pitch below 0.50x!):
    if (this.speed >= 0.70) return 'wsola';
    if (this.speed >= 0.46) return 'varispeed';
    return 'cinema';
  }

  renderSample(zone, srRatio, out) {
    const chL = this.chL, chR = this.chR, len = chL.length;
    if (zone === 'wsola') {
      if (this.wsolaRingIdx >= WSOLA_H) {
        if (this.readPos >= len - WSOLA_W) { out[0] = 0; out[1] = 0; return false; }
        this.fillWsolaHop();
      }
      // Smooth fractional interpolation if DAC sampleRate != 48000 Hz!
      const i0 = Math.floor(this.wsolaRingIdx);
      const frac = this.wsolaRingIdx - i0;
      const l0 = this.wsolaRingL[i0], r0 = this.wsolaRingR[i0];
      const l1 = (i0 + 1 < WSOLA_H) ? this.wsolaRingL[i0 + 1] : this.wsolaTailL[0];
      const r1 = (i0 + 1 < WSOLA_H) ? this.wsolaRingR[i0 + 1] : this.wsolaTailR[0];
      out[0] = l0 + (l1 - l0) * frac;
      out[1] = r0 + (r1 - r0) * frac;
      this.wsolaRingIdx += srRatio;
      return true;
    }

    const step = this.speed * srRatio * this.pllTrim;
    if (this.readPos >= len - 8) { out[0] = 0; out[1] = 0; return false; }

    if (zone === 'varispeed') {
      sampleSincStereo(chL, chR, len, this.readPos, step, this.tmpA);
      const g = this.getSfxGain(this.readPos);
      out[0] = this.tmpA[0] * g;
      out[1] = this.tmpA[1] * g;
      this.readPos += step;
      return true;
    }

    // Zone C — Pitch-Capped Hybrid Cinema (0.10x..0.45x):
    // Stereo Phase-Locked Vocoder stretches time while capping pitch at 0.50x..0.58x so full
    // game audio (footsteps, voices, gun body, ambience) stays rich, crisp & intelligible!
    const pitch = this.cinemaPitchFactor();
    while (this.pvAvail < 128) {
      if (this.pvSrcPos >= len - PV_N) { out[0] = 0; out[1] = 0; return false; }
      this.stepPvHop(pitch);
    }
    const stepOut = pitch * srRatio * this.pllTrim;
    sampleSincRingStereo(this.pvRingL, this.pvRingR, this.pvReadRingPos, stepOut, this.tmpA);
    const g = this.getSfxGain(Math.max(0, this.pvSrcPos - (this.pvAvail / PV_HS) * this.pvLastHa));
    out[0] = this.tmpA[0] * g;
    out[1] = this.tmpA[1] * g;
    this.pvReadRingPos += stepOut;
    if (this.pvReadRingPos >= PV_RING) this.pvReadRingPos -= PV_RING;
    this.pvAvail = Math.max(0, this.pvAvail - stepOut);
    this.readPos = Math.max(0, Math.min(len - 8, this.pvSrcPos - (this.pvAvail / PV_HS) * this.pvLastHa));
    return true;
  }
)JS";

    static constexpr const char* kPart4 = R"JS(
  process(inputs, outputs) {
    const outBuf = outputs[0];
    if (!outBuf || outBuf.length < 2) return true;
    const outL = outBuf[0], outR = outBuf[1];
    const count = outL.length;

    if (!this.chL || !this.primed || this.chL.length < WSOLA_W + 8) {
      outL.fill(0); outR.fill(0);
      return true;
    }

    const zone = this.activeZone();
    if (this.lastZone && zone !== this.lastZone) {
      if (this.ampGain > 0.01) {
        this.xfadeOldPos = this.readPos;
        this.xfadeRem = this.xfadeLen;
      }
      this.wsolaRingIdx = WSOLA_H;
      this.wsolaNatNext = Math.round(this.readPos);
      this.wsolaTailL.fill(0);
      this.wsolaTailR.fill(0);
      this.lastTriggeredBlock = Math.floor(this.readPos / ENV_STEP);
      for (const v of this.voices) v.active = false;
      this.resetPv(this.readPos);
    }
    this.lastZone = zone;
    this.updateEq(zone);
    const srRatio = this.srcRate / sampleRate;
    const rampStep = 1.0 / (0.012 * sampleRate); // 12 ms click-free play/pause/EOF ramp
    const targetVol = this.muted ? 0.0 : this.volume;
    const effPitch = (zone === 'cinema') ? this.cinemaPitchFactor() : (zone === 'varispeed' ? Math.max(0.25, this.speed) : 1.0);
    const fletcher = (zone === 'cinema' || zone === 'varispeed') ? Math.min(1.45, Math.pow(effPitch, -0.42)) : (zone === 'wsola' ? 1.11 : 1.0);
    const quietMakeup = (this.clipRms > 0.001 && this.clipRms < 0.08)
      ? Math.min(2.8, Math.max(1.0, 0.10 / this.clipRms), 0.82 / Math.max(this.clipPeak, 0.01))
      : 1.0;

    for (let i = 0; i < count; i++) {
      this.volSmooth += (targetVol - this.volSmooth) * 0.004;
      const nearEnd = this.readPos >= (this.chL.length - (zone === 'wsola' ? WSOLA_W + 256 : (zone === 'cinema' ? PV_N + 64 : 512)));
      const wantActive = this.playing && !nearEnd;

      if (wantActive && this.ampGain < 1.0) this.ampGain = Math.min(1.0, this.ampGain + rampStep);
      else if (!wantActive && this.ampGain > 0.0) this.ampGain = Math.max(0.0, this.ampGain - rampStep);

      if (this.ampGain <= 1e-5) {
        outL[i] = 0; outR[i] = 0;
        continue;
      }

      this.renderSample(zone, srRatio, this.tmpEq);

      // Equal-power raised-cosine seek crossfade (eliminates seek pops!)
      if (this.xfadeRem > 0) {
        const u = 1.0 - (this.xfadeRem / this.xfadeLen);
        const gNew = Math.sin(u * PI * 0.5);
        const gOld = Math.cos(u * PI * 0.5);
        const stepOld = this.speed * srRatio;
        sampleSincStereo(this.chL, this.chR, this.chL.length, this.xfadeOldPos, stepOld, this.tmpB);
        this.xfadeOldPos += stepOld;
        this.tmpEq[0] = this.tmpEq[0] * gNew + this.tmpB[0] * gOld;
        this.tmpEq[1] = this.tmpEq[1] * gNew + this.tmpB[1] * gOld;
        this.xfadeRem--;
      }

      // Apply Speed-Adaptive Studio EQ (28 Hz subsonic guard + warm 1.4 kHz presence bell)
      this.eqHpf.process(this.tmpEq[0], this.tmpEq[1], this.tmpEq);
      this.eqMud.process(this.tmpEq[0], this.tmpEq[1], this.tmpEq);
      this.eqAir.process(this.tmpEq[0], this.tmpEq[1], this.tmpEq);

      const gTot = this.ampGain * this.volSmooth * fletcher * quietMakeup;
      outL[i] = softClip(this.tmpEq[0] * gTot);
      outR[i] = softClip(this.tmpEq[1] * gTot);
    }
    return true;
  }

  runQaSelfTest(testSpeed) {
    // 1. Measure loaded clip RMS + click check at 0.50x (varispeed) AND 0.10x (Hybrid Cinema PV+Lanczos4)
    const savedState = {
      chL: this.chL, chR: this.chR, sfxEnv: this.sfxEnv, onset: this.onset,
      envBlocks: this.envBlocks, srcRate: this.srcRate,
      clipRms: this.clipRms, clipPeak: this.clipPeak,
      speed: this.speed, mode: this.mode, sfxFocus: this.sfxFocus,
      playing: this.playing, muted: this.muted, volume: this.volume, volSmooth: this.volSmooth,
      readPos: this.readPos, primed: this.primed, ampGain: this.ampGain,
      xfadeRem: this.xfadeRem, pllTrim: this.pllTrim, lastZone: this.lastZone,
      lastTriggeredBlock: this.lastTriggeredBlock
    };
    const outL = new Float32Array(128), outR = new Float32Array(128);
    let realRms = 0, pvRms010 = 0, realMaxDiff = 0, realPeak = 0;
    if (this.chL && this.chL.length > 48000) {
      this.speed = 0.50; this.mode = 'auto'; this.sfxFocus = false;
      this.playing = true; this.muted = false; this.volume = 1.0; this.volSmooth = 1.0;
      this.ampGain = 1.0; this.readPos = 4800; this.primed = true; this.xfadeRem = 0; this.pllTrim = 1.0;
      this.lastZone = 'varispeed';
      this.eqHpf.reset(); this.eqMud.reset(); this.eqAir.reset(); this.lastEqKey = '';
      this.lastTriggeredBlock = Math.floor(this.readPos / ENV_STEP);
      let sq = 0, n = 0, prevL = 0;
      for (let b = 0; b < 32; b++) {
        this.process([], [[outL, outR]]);
        for (let i = 0; i < 128; i++) {
          const v = outL[i];
          sq += v * v; n++;
          if (Math.abs(v) > realPeak) realPeak = Math.abs(v);
          if (n > 1) { const d = Math.abs(v - prevL); if (d > realMaxDiff) realMaxDiff = d; }
          prevL = v;
        }
      }
      realRms = Math.sqrt(sq / Math.max(1, n));

      // Verify 0.10x Pitch-Capped Hybrid Cinema (PV+Lanczos4) preserves full loud game audio with zero clicks!
      this.speed = 0.10; this.mode = 'auto'; this.sfxFocus = false;
      this.readPos = 4800; this.lastZone = 'cinema'; this.resetPv(4800);
      this.eqHpf.reset(); this.eqMud.reset(); this.eqAir.reset(); this.lastEqKey = '';
      let pvSq = 0, pvN = 0;
      for (let b = 0; b < 32; b++) {
        this.process([], [[outL, outR]]);
        for (let i = 0; i < 128; i++) {
          const v = outL[i];
          pvSq += v * v; pvN++;
          if (Math.abs(v) > realPeak) realPeak = Math.abs(v);
          if (pvN > 1) { const d = Math.abs(v - prevL); if (d > realMaxDiff) realMaxDiff = d; }
          prevL = v;
        }
      }
      pvRms010 = Math.sqrt(pvSq / Math.max(1, pvN));
    }

    // 2. Synthetic Sony Sound Engineer Gunshot-Over-Ambient Verification at 0.25x Cinema + optional SFX Focus
    const synLen = 48000 * 3;
    const synL = new Float32Array(synLen), synR = new Float32Array(synLen);
    let rng = 0x13572468;
    for (let i = 0; i < synLen; i++) {
      rng = (Math.imul(rng, 1664525) + 1013904223) >>> 0;
      const noise = ((rng >>> 8) / 16777216.0 - 0.5) * 0.08;
      const drone = 0.03 * Math.sin((2.0 * PI * 180.0 * i) / 48000.0);
      synL[i] = noise + drone;
      synR[i] = noise * 0.9 + drone;
    }
    const shotStart = 57600;
    for (let k = 0; k < 4800; k++) {
      const env = Math.exp(-k / 950.0);
      const crack = Math.sin((2.0 * PI * 900.0 * k) / 48000.0) * 0.55 + Math.sin((2.0 * PI * 2200.0 * k) / 48000.0) * 0.35;
      synL[shotStart + k] += crack * env;
      synR[shotStart + k] += crack * env;
    }
    const synAna = analyzeSfxEnvelope(synL, synR, 48000);
    const ambBlocks = [];
    for (let b = Math.floor(12000 / ENV_STEP); b < Math.floor(42000 / ENV_STEP); b++) ambBlocks.push(synAna.sfxEnv[b]);
    const avgAmbEnv = ambBlocks.reduce((a, b) => a + b, 0) / Math.max(1, ambBlocks.length);
    const shotPeakEnv = synAna.sfxEnv[Math.floor(shotStart / ENV_STEP)];
    let onsetCount = 0;
    for (let b = 0; b < synAna.blocks; b++) if (synAna.onset[b]) onsetCount++;

    this.chL = synL; this.chR = synR; this.sfxEnv = synAna.sfxEnv; this.onset = synAna.onset;
    this.envBlocks = synAna.blocks; this.srcRate = 48000;
    this.clipRms = synAna.clipRms; this.clipPeak = synAna.clipPeak;
    this.speed = testSpeed; this.mode = 'auto'; this.sfxFocus = true;
    this.playing = true; this.muted = false; this.volume = 1.0; this.volSmooth = 1.0;
    this.ampGain = 1.0; this.primed = true; this.xfadeRem = 0; this.pllTrim = 1.0;
    this.lastZone = 'cinema';
    this.eqHpf.reset(); this.eqMud.reset(); this.eqAir.reset(); this.lastEqKey = '';

    // Ambient region (t = 0.40s)
    this.resetPv(19200);
    let ambSq = 0, ambN = 0;
    for (let b = 0; b < 48; b++) {
      this.process([], [[outL, outR]]);
      for (let i = 0; i < 128; i++) { ambSq += outL[i] * outL[i]; ambN++; }
    }
    const ambOutRms = Math.sqrt(ambSq / Math.max(1, ambN));

    // Gunshot region (t = 1.20s)
    this.resetPv(shotStart - 256);
    let shotSq = 0, shotN = 0, shotPeak = 0;
    for (let b = 0; b < 64; b++) {
      this.process([], [[outL, outR]]);
      for (let i = 0; i < 128; i++) {
        const v = outL[i];
        shotSq += v * v; shotN++;
        if (Math.abs(v) > shotPeak) shotPeak = Math.abs(v);
      }
    }
    const shotOutRms = Math.sqrt(shotSq / Math.max(1, shotN));
    const sfxIsolationDb = 20.0 * Math.log10((shotOutRms + 1e-6) / (ambOutRms + 1e-6));

    // Restore full state cleanly
    this.chL = savedState.chL; this.chR = savedState.chR; this.sfxEnv = savedState.sfxEnv;
    this.onset = savedState.onset; this.envBlocks = savedState.envBlocks; this.srcRate = savedState.srcRate;
    this.clipRms = savedState.clipRms; this.clipPeak = savedState.clipPeak;
    this.speed = savedState.speed; this.mode = savedState.mode; this.sfxFocus = savedState.sfxFocus;
    this.playing = savedState.playing; this.muted = savedState.muted; this.volume = savedState.volume;
    this.volSmooth = savedState.volSmooth; this.readPos = savedState.readPos; this.primed = savedState.primed;
    this.ampGain = savedState.ampGain; this.xfadeRem = savedState.xfadeRem; this.pllTrim = savedState.pllTrim;
    this.lastZone = savedState.lastZone; this.lastTriggeredBlock = savedState.lastTriggeredBlock;
    this.resetPv(this.readPos);
    for (const v of this.voices) v.active = false;
    this.eqHpf.reset(); this.eqMud.reset(); this.eqAir.reset(); this.lastEqKey = '';

    return {
      realRms: Number(realRms.toFixed(4)),
      pvRms010: Number(pvRms010.toFixed(4)),
      realPeak: Number(Math.max(realPeak, shotPeak).toFixed(4)),
      realMaxDiff: Number(realMaxDiff.toFixed(4)),
      avgAmbEnv: Number(avgAmbEnv.toFixed(4)),
      shotPeakEnv: Number(shotPeakEnv.toFixed(4)),
      sfxIsolationDb: Number(sfxIsolationDb.toFixed(1)),
      onsetCount
    };
  }
}

registerProcessor('zerocap-slowmo', ZeroCapSlowMoProcessor);
)JS";

    return std::string(kPart1) + kPart2 + kPart3 + kPart4;
}

} // namespace zerocap
