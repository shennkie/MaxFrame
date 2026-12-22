#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace zerocap {

// Probes whether the NVIDIA Broadcast / Maxine Audio Effects SDK runtime is installed on this PC.
bool ProbeNvidiaBroadcastAudioSdk(std::wstring& outPath);

// Per-track real-time audio DSP configuration (zero-dependency C++20).
struct TrackDspConfig {
    float gainDb = 0.0f;                 // -30.0 .. +24.0 dB
    bool muted = false;
    bool monoDownmix = false;            // Sums/averages L+R (or active channel) to both ears (XLR mics!)
    int32_t syncOffsetMs = 0;            // -500 .. +500 ms
    bool highPass80Hz = false;           // 2nd-order Butterworth 80 Hz rumble filter
    bool noiseSuppressEnabled = false;   // Lightweight spectral/RMS noise suppressor
    bool noiseGateEnabled = false;
    float gateThresholdDb = -42.0f;      // -70 .. -10 dBFS
    bool compressorEnabled = false;
    bool pushToTalk = false;
};

// Lightweight zero-dependency per-track DSP processor (48 kHz interleaved stereo int16).
class TrackDspProcessor {
public:
    void Reset(uint32_t sampleRate = 48000);
    void SetConfig(const TrackDspConfig& cfg);
    TrackDspConfig GetConfig() const { return m_cfg; }
    void SetPttActive(bool active) { m_pttActive.store(active, std::memory_order_release); }

    // Processes interleaved stereo 16-bit PCM in-place and updates peak dBFS meter.
    void ProcessStereoInPlace(int16_t* stereo, size_t frames);

    float PeakDb() const { return m_peakDb.load(std::memory_order_acquire); }
    float ConsumePeakDb() { return m_peakHoldDb.exchange(m_peakDb.load(std::memory_order_acquire), std::memory_order_acq_rel); }

private:
    TrackDspConfig m_cfg{};
    uint32_t m_sampleRate = 48000;
    std::atomic<bool> m_pttActive{true};
    std::atomic<float> m_peakDb{-96.0f};
    std::atomic<float> m_peakHoldDb{-96.0f};

    // Smooth gain ramp for click-free mute/PTT & smooth RMS mono XLR auto-solo
    float m_muteGain = 1.0f;
    float m_monoRmsL = 0.0f;
    float m_monoRmsR = 0.0f;
    float m_monoWeightL = 0.5f;
    float m_monoWeightR = 0.5f;

    // 80 Hz 2nd-order Butterworth HPF state (L/R)
    double m_hpfB0 = 1.0, m_hpfB1 = 0.0, m_hpfB2 = 0.0;
    double m_hpfA1 = 0.0, m_hpfA2 = 0.0;
    double m_x1[2]{}, m_x2[2]{}, m_y1[2]{}, m_y2[2]{};

    // Noise gate / 256-pt STFT Spectral Wiener denoiser / compressor envelopes
    float m_gateSidechain = 0.0f;
    float m_gateEnv = 1.0f;
    float m_gateHoldRemaining = 0.0f;
    float m_compSidechain = 0.0f;
    float m_compGain = 1.0f;
    bool m_wasNsEnabled = false;

    static constexpr size_t kFftSize = 256;
    static constexpr size_t kHopSize = 128;
    static constexpr size_t kBins = kFftSize / 2 + 1;

    std::array<float, kFftSize> m_hann{};
    std::array<float, kFftSize> m_inRing[2]{};
    std::array<float, kFftSize> m_olaBuf[2]{};
    std::array<float, kHopSize> m_outQueue[2]{};
    std::array<float, kBins> m_noisePsd[2]{};
    std::array<float, kBins> m_prevGain[2]{};
    std::array<float, kBins> m_prevPostSnr[2]{};
    size_t m_fftFill = 0;
    size_t m_outRead = kHopSize;
    uint32_t m_fftFrames = 0;

    void ProcessSpectralHop(int ch);
};

// Stereo-linked soft-knee brickwall limiter for MasterMix (eliminates digital clipping & stereo skew).
class MasterMixLimiter {
public:
    void Reset() { m_env = 1.0f; }
    int16_t ProcessSample(int32_t summedSample);
    void ProcessStereo(int32_t sumL, int32_t sumR, int16_t& outL, int16_t& outR);

private:
    float m_env = 1.0f;
};

} // namespace zerocap
