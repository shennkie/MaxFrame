#include "core/audio_dsp.h"

#include <windows.h>

#include <algorithm>
#include <cmath>

namespace zerocap {

namespace {

constexpr double kPi = 3.14159265359;

// In-place radix-2 Cooley-Tukey FFT (N = power of 2, inverse = true scales by 1/N).
void FftRadix2(float* re, float* im, size_t n, bool inverse) {
    // Bit-reversal permutation
    for (size_t i = 1, j = 0; i < n; ++i) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        const double ang = (inverse ? 2.0 : -2.0) * kPi / static_cast<double>(len);
        const float wLenRe = static_cast<float>(std::cos(ang));
        const float wLenIm = static_cast<float>(std::sin(ang));
        const size_t half = len >> 1;
        for (size_t i = 0; i < n; i += len) {
            float wRe = 1.0f, wIm = 0.0f;
            for (size_t j = 0; j < half; ++j) {
                const float uRe = re[i + j];
                const float uIm = im[i + j];
                const float vRe = re[i + j + half] * wRe - im[i + j + half] * wIm;
                const float vIm = re[i + j + half] * wIm + im[i + j + half] * wRe;
                re[i + j] = uRe + vRe;
                im[i + j] = uIm + vIm;
                re[i + j + half] = uRe - vRe;
                im[i + j + half] = uIm - vIm;
                const float nextRe = wRe * wLenRe - wIm * wLenIm;
                wIm = wRe * wLenIm + wIm * wLenRe;
                wRe = nextRe;
            }
        }
    }
    if (inverse) {
        const float invN = 1.0f / static_cast<float>(n);
        for (size_t i = 0; i < n; ++i) {
            re[i] *= invN;
            im[i] *= invN;
        }
    }
}

inline float DbToLinear(float db) {
    return std::pow(10.0f, db / 20.0f);
}

inline float LinearToDb(float lin) {
    if (lin <= 1e-5f) return -96.0f;
    return std::max(-96.0f, 20.0f * std::log10(lin));
}

} // namespace

bool ProbeNvidiaBroadcastAudioSdk(std::wstring& outPath) {
    outPath.clear();
    const wchar_t* candidates[] = {
        L"C:\\Program Files\\NVIDIA Corporation\\NVIDIA Audio Effects SDK\\NVAudioEffects.dll",
        L"C:\\Program Files\\NVIDIA Corporation\\NVIDIA Broadcast\\NVAudioEffects.dll",
        L"NVAudioEffects.dll"
    };
    for (const wchar_t* cand : candidates) {
        if (GetFileAttributesW(cand) != INVALID_FILE_ATTRIBUTES) {
            outPath = cand;
            return true;
        }
    }
    return false;
}

void TrackDspProcessor::Reset(uint32_t sampleRate) {
    m_sampleRate = sampleRate > 0 ? sampleRate : 48000;
    m_x1[0] = m_x1[1] = m_x2[0] = m_x2[1] = 0.0;
    m_y1[0] = m_y1[1] = m_y2[0] = m_y2[1] = 0.0;
    m_muteGain = 1.0f;
    m_monoRmsL = 0.0f;
    m_monoRmsR = 0.0f;
    m_monoWeightL = 0.5f;
    m_monoWeightR = 0.5f;
    m_gateSidechain = 0.0f;
    m_gateEnv = 1.0f;
    m_gateHoldRemaining = 0.0f;
    m_compSidechain = 0.0f;
    m_compGain = 1.0f;
    m_wasNsEnabled = false;
    m_peakDb.store(-96.0f, std::memory_order_release);
    m_peakHoldDb.store(-96.0f, std::memory_order_release);

    // Precompute sqrt-Hann analysis/synthesis window (COLA @ 50% overlap!)
    for (size_t i = 0; i < kFftSize; ++i) {
        const double h = 0.5 * (1.0 - std::cos((2.0 * kPi * static_cast<double>(i)) / static_cast<double>(kFftSize)));
        m_hann[i] = static_cast<float>(std::sqrt(std::max(0.0, h)));
    }
    for (int ch = 0; ch < 2; ++ch) {
        m_inRing[ch].fill(0.0f);
        m_olaBuf[ch].fill(0.0f);
        m_outQueue[ch].fill(0.0f);
        m_noisePsd[ch].fill(1e-5f);
        m_prevGain[ch].fill(1.0f);
        m_prevPostSnr[ch].fill(1.0f);
    }
    m_fftFill = 0;
    m_outRead = kHopSize;
    m_fftFrames = 0;

    // 2nd-order Butterworth high-pass at 80 Hz
    const double fc = 80.0;
    const double w0 = 2.0 * kPi * fc / static_cast<double>(m_sampleRate);
    const double cosW0 = std::cos(w0);
    const double sinW0 = std::sin(w0);
    const double alpha = sinW0 / std::sqrt(2.0);
    const double a0 = 1.0 + alpha;
    m_hpfB0 = ((1.0 + cosW0) * 0.5) / a0;
    m_hpfB1 = (-(1.0 + cosW0)) / a0;
    m_hpfB2 = ((1.0 + cosW0) * 0.5) / a0;
    m_hpfA1 = (-2.0 * cosW0) / a0;
    m_hpfA2 = (1.0 - alpha) / a0;
}

void TrackDspProcessor::ProcessSpectralHop(int ch) {
    float re[kFftSize]{};
    float im[kFftSize]{};
    for (size_t i = 0; i < kFftSize; ++i) {
        re[i] = m_inRing[ch][i] * m_hann[i];
    }
    FftRadix2(re, im, kFftSize, false);

    // Per-bin Ephraim-Malah decision-directed Spectral Wiener denoiser (187.5 Hz/bin @ 48 kHz)
    constexpr float kAlphaDd = 0.96f;
    constexpr float kOverSub = 2.4f;  // Classic Berouti spectral over-subtraction for clean noise floor
    constexpr float kMinGain = 0.06f; // ~-24 dB stationary noise floor suppression without musical artifacts
    for (size_t k = 0; k < kBins; ++k) {
        const float mag2 = re[k] * re[k] + im[k] * im[k];
        float& nPsd = m_noisePsd[ch][k];
        if (m_fftFrames < 16) {
            // Fast initial noise profile learning (~42 ms)
            nPsd = (m_fftFrames == 0) ? std::max(mag2, 1e-7f) : (nPsd * 0.80f + mag2 * 0.20f);
        } else {
            const float snrInst = mag2 / std::max(nPsd, 1e-8f);
            // Update noise floor quickly when close to noise floor, ultra-slowly during speech
            // so sustained voice never gets eaten by the adaptive floor!
            if (snrInst < 2.4f) {
                nPsd = nPsd * 0.94f + mag2 * 0.06f;
            } else {
                nPsd = nPsd * 0.99985f + mag2 * 0.00015f;
            }
        }
        nPsd = std::clamp(nPsd, 1e-8f, 1000.0f);

        const float postSnr = std::min(mag2 / std::max(nPsd, 1e-8f), 1000.0f);
        const float prevTerm = m_prevGain[ch][k] * m_prevGain[ch][k] * m_prevPostSnr[ch][k];
        const float priorSnr = kAlphaDd * prevTerm + (1.0f - kAlphaDd) * std::max(postSnr - kOverSub, 0.0f);
        const float gain = std::clamp(priorSnr / (priorSnr + 1.0f), kMinGain, 1.0f);

        m_prevGain[ch][k] = gain;
        m_prevPostSnr[ch][k] = postSnr;

        re[k] *= gain;
        im[k] *= gain;
        if (k > 0 && k < kBins - 1) {
            const size_t sym = kFftSize - k;
            re[sym] *= gain;
            im[sym] *= gain;
        }
    }

    FftRadix2(re, im, kFftSize, true);

    // 50% Overlap-Add with sqrt-Hann synthesis window (exact unity reconstruction when gain == 1.0!)
    for (size_t i = 0; i < kHopSize; ++i) {
        m_outQueue[ch][i] = m_olaBuf[ch][i] + re[i] * m_hann[i];
        m_olaBuf[ch][i] = re[i + kHopSize] * m_hann[i + kHopSize];
    }
}

void TrackDspProcessor::SetConfig(const TrackDspConfig& cfg) {
    m_cfg = cfg;
}

void TrackDspProcessor::ProcessStereoInPlace(int16_t* stereo, size_t frames) {
    if (!stereo || frames == 0) return;

    const bool pttClosed = m_cfg.pushToTalk && !m_pttActive.load(std::memory_order_acquire);
    const bool wantMuted = m_cfg.muted || pttClosed;
    const float targetMuteGain = wantMuted ? 0.0f : 1.0f;

    // Fast path ONLY after smooth 6 ms mute ramp has fully settled at zero (zero click!).
    if (wantMuted && m_muteGain <= 1e-5f) {
        m_muteGain = 0.0f;
        std::fill_n(stereo, frames * 2, static_cast<int16_t>(0));
        m_peakDb.store(-96.0f, std::memory_order_release);
        return;
    }

    // Reset STFT buffers cleanly on toggle to prevent stale-audio bursts.
    if (m_cfg.noiseSuppressEnabled != m_wasNsEnabled) {
        m_wasNsEnabled = m_cfg.noiseSuppressEnabled;
        for (int ch = 0; ch < 2; ++ch) {
            m_inRing[ch].fill(0.0f);
            m_olaBuf[ch].fill(0.0f);
            m_outQueue[ch].fill(0.0f);
            m_prevGain[ch].fill(1.0f);
            m_prevPostSnr[ch].fill(1.0f);
        }
        m_fftFill = 0;
        m_outRead = kHopSize;
        m_fftFrames = 0;
    }

    const float gainLin = DbToLinear(std::clamp(m_cfg.gainDb, -30.0f, 24.0f));
    const float gateThreshLin = DbToLinear(std::clamp(m_cfg.gateThresholdDb, -70.0f, -10.0f));
    const float gateCloseLin = gateThreshLin * 0.65f;
    const float invRate = 1.0f / static_cast<float>(m_sampleRate);
    const float muteStep = invRate / 0.006f; // 6 ms click-free mute/PTT ramp
    const float monoRmsAlpha = 1.0f - std::exp(-invRate / 0.250f);
    const float monoSlewAlpha = 1.0f - std::exp(-invRate / 0.050f);
    const float scAtkAlpha = 1.0f - std::exp(-invRate / 0.002f); // 2 ms detector attack
    const float scRelAlpha = 1.0f - std::exp(-invRate / 0.015f); // 15 ms detector release (stops waveform tracking!)
    const float compAtkAlpha = 1.0f - std::exp(-invRate / 0.005f); // 5 ms attack
    const float compRelAlpha = 1.0f - std::exp(-invRate / 0.150f); // 150 ms musical release
    constexpr float kInv32768 = 1.0f / 32768.0f;

    float blockPeak = 0.0f;

    for (size_t i = 0; i < frames; ++i) {
        float l = static_cast<float>(stereo[i * 2]) * kInv32768;
        float r = static_cast<float>(stereo[i * 2 + 1]) * kInv32768;

        // Smooth RMS-guided Mono XLR downmix (eliminates per-sample zero-crossing +6 dB buzz!).
        if (m_cfg.monoDownmix) {
            m_monoRmsL += (l * l - m_monoRmsL) * monoRmsAlpha;
            m_monoRmsR += (r * r - m_monoRmsR) * monoRmsAlpha;
            const float rmsL = std::sqrt(std::max(0.0f, m_monoRmsL));
            const float rmsR = std::sqrt(std::max(0.0f, m_monoRmsR));
            float tgtWL = 0.5f, tgtWR = 0.5f;
            if (rmsL > 4e-4f && rmsR < 4e-4f && rmsL > rmsR * 18.0f) {
                tgtWL = 1.0f; tgtWR = 0.0f;
            } else if (rmsR > 4e-4f && rmsL < 4e-4f && rmsR > rmsL * 18.0f) {
                tgtWL = 0.0f; tgtWR = 1.0f;
            }
            m_monoWeightL += (tgtWL - m_monoWeightL) * monoSlewAlpha;
            m_monoWeightR += (tgtWR - m_monoWeightR) * monoSlewAlpha;
            const float m = l * m_monoWeightL + r * m_monoWeightR;
            l = r = m;
        }

        // 80 Hz High-Pass Filter
        if (m_cfg.highPass80Hz) {
            double xl = l, xr = r;
            double yl = m_hpfB0 * xl + m_hpfB1 * m_x1[0] + m_hpfB2 * m_x2[0] - m_hpfA1 * m_y1[0] - m_hpfA2 * m_y2[0];
            double yr = m_hpfB0 * xr + m_hpfB1 * m_x1[1] + m_hpfB2 * m_x2[1] - m_hpfA1 * m_y1[1] - m_hpfA2 * m_y2[1];
            m_x2[0] = m_x1[0]; m_x1[0] = xl; m_y2[0] = m_y1[0]; m_y1[0] = yl;
            m_x2[1] = m_x1[1]; m_x1[1] = xr; m_y2[1] = m_y1[1]; m_y1[1] = yr;
            l = static_cast<float>(yl);
            r = static_cast<float>(yr);
        }

        // Real-Time 256-Point STFT Spectral Wiener Denoiser (2.67 ms latency @ 48 kHz!)
        if (m_cfg.noiseSuppressEnabled) {
            m_inRing[0][kHopSize + m_fftFill] = l;
            m_inRing[1][kHopSize + m_fftFill] = r;
            // Output smooth silence during initial 2.67 ms latency prime instead of raw->zero cliff!
            const float outL = (m_outRead < kHopSize) ? m_outQueue[0][m_outRead] : 0.0f;
            const float outR = (m_outRead < kHopSize) ? m_outQueue[1][m_outRead] : 0.0f;
            ++m_fftFill;
            if (m_outRead < kHopSize) ++m_outRead;
            if (m_fftFill >= kHopSize) {
                ProcessSpectralHop(0);
                if (m_cfg.monoDownmix) {
                    m_outQueue[1] = m_outQueue[0];
                } else {
                    ProcessSpectralHop(1);
                }
                std::copy_n(m_inRing[0].data() + kHopSize, kHopSize, m_inRing[0].data());
                std::copy_n(m_inRing[1].data() + kHopSize, kHopSize, m_inRing[1].data());
                m_fftFill = 0;
                m_outRead = 0;
                ++m_fftFrames;
            }
            l = outL;
            r = outR;
        }

        // Noise Gate driven by smoothed sidechain envelope with proper hysteresis + 120ms hold
        if (m_cfg.noiseGateEnabled) {
            const float inst = std::max(std::fabs(l), std::fabs(r));
            const float scA = (inst > m_gateSidechain) ? scAtkAlpha : scRelAlpha;
            m_gateSidechain += (inst - m_gateSidechain) * scA;
            if (m_gateSidechain >= gateThreshLin) {
                m_gateHoldRemaining = 0.120f;
                m_gateEnv = std::min(1.0f, m_gateEnv + invRate * 180.0f);
            } else if (m_gateHoldRemaining > 0.0f) {
                m_gateHoldRemaining -= invRate;
                m_gateEnv = std::min(1.0f, m_gateEnv + invRate * 180.0f);
            } else if (m_gateSidechain < gateCloseLin || m_gateEnv < 0.999f) {
                m_gateEnv = std::max(0.0f, m_gateEnv - invRate * 12.0f);
            }
            l *= m_gateEnv;
            r *= m_gateEnv;
        }

        // Gain
        l *= gainLin;
        r *= gainLin;

        // Soft 3:1 Voice Compressor above -14 dBFS with smoothed sidechain & 150 ms release
        if (m_cfg.compressorEnabled) {
            const float inst = std::max(std::fabs(l), std::fabs(r));
            const float scA = (inst > m_compSidechain) ? scAtkAlpha : scRelAlpha;
            m_compSidechain += (inst - m_compSidechain) * scA;
            constexpr float kCompThresh = 0.20f; // ~ -14 dBFS
            float target = 1.0f;
            if (m_compSidechain > kCompThresh) {
                const float dbOver = 20.0f * std::log10(m_compSidechain / kCompThresh);
                const float gainRedDb = dbOver * (1.0f - 1.0f / 3.0f);
                target = DbToLinear(-gainRedDb);
            }
            const float coeff = (target < m_compGain) ? compAtkAlpha : compRelAlpha;
            m_compGain += (target - m_compGain) * coeff;
            l *= m_compGain * 1.18f;
            r *= m_compGain * 1.18f;
        }

        // Click-free 6 ms Mute / PTT envelope ramp
        if (m_muteGain < targetMuteGain) {
            m_muteGain = std::min(targetMuteGain, m_muteGain + muteStep);
        } else if (m_muteGain > targetMuteGain) {
            m_muteGain = std::max(targetMuteGain, m_muteGain - muteStep);
        }
        l *= m_muteGain;
        r *= m_muteGain;

        // C1-continuous soft saturation limiter at -1.0 dBFS
        auto softLimit = [](float x) -> float {
            const float a = std::fabs(x);
            if (a <= 0.89f) return x;
            const float s = (x >= 0.0f) ? 1.0f : -1.0f;
            return s * (0.89f + 0.10f * std::tanh((a - 0.89f) / 0.10f));
        };
        l = softLimit(l);
        r = softLimit(r);

        const float pk = std::max(std::fabs(l), std::fabs(r));
        if (pk > blockPeak) blockPeak = pk;

        stereo[i * 2] = static_cast<int16_t>(std::lround(std::clamp(l, -1.0f, 1.0f) * 32767.0f));
        stereo[i * 2 + 1] = static_cast<int16_t>(std::lround(std::clamp(r, -1.0f, 1.0f) * 32767.0f));
    }

    const float db = LinearToDb(blockPeak);
    m_peakDb.store(db, std::memory_order_release);
    float prevHold = m_peakHoldDb.load(std::memory_order_relaxed);
    while (db > prevHold && !m_peakHoldDb.compare_exchange_weak(prevHold, db, std::memory_order_release, std::memory_order_relaxed)) {}
}

int16_t MasterMixLimiter::ProcessSample(int32_t summedSample) {
    float x = static_cast<float>(summedSample) / 32768.0f;
    const float absX = std::fabs(x);
    constexpr float kCeiling = 0.944f; // -0.5 dBFS
    float target = (absX > kCeiling) ? (kCeiling / absX) : 1.0f;
    if (target < m_env) {
        m_env = target;
    } else {
        m_env += (1.0f - m_env) * 0.00021f; // ~100 ms release @ 48 kHz
    }
    x *= m_env;
    return static_cast<int16_t>(std::lround(std::clamp(x, -1.0f, 1.0f) * 32767.0f));
}

void MasterMixLimiter::ProcessStereo(int32_t sumL, int32_t sumR, int16_t& outL, int16_t& outR) {
    float l = static_cast<float>(sumL) / 32768.0f;
    float r = static_cast<float>(sumR) / 32768.0f;
    const float pk = std::max(std::fabs(l), std::fabs(r));
    constexpr float kCeiling = 0.944f; // -0.5 dBFS
    const float target = (pk > kCeiling) ? (kCeiling / pk) : 1.0f;
    if (target < m_env) {
        m_env = target; // stereo-linked instant brickwall protection
    } else {
        m_env += (1.0f - m_env) * 0.00021f; // smooth ~100 ms release @ 48 kHz (zero bass IM buzz!)
    }
    l *= m_env;
    r *= m_env;
    outL = static_cast<int16_t>(std::lround(std::clamp(l, -1.0f, 1.0f) * 32767.0f));
    outR = static_cast<int16_t>(std::lround(std::clamp(r, -1.0f, 1.0f) * 32767.0f));
}

} // namespace zerocap
