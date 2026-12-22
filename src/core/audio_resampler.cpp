#include "core/audio_resampler.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace zerocap {

namespace {

constexpr double kPi = 3.14159265358979323846;

// Standard Windows SPEAKER_* bitmasks
constexpr uint32_t kSpkFL  = 0x1;
constexpr uint32_t kSpkFR  = 0x2;
constexpr uint32_t kSpkFC  = 0x4;
constexpr uint32_t kSpkLFE = 0x8;
constexpr uint32_t kSpkBL  = 0x10;
constexpr uint32_t kSpkBR  = 0x20;
constexpr uint32_t kSpkSL  = 0x200;
constexpr uint32_t kSpkSR  = 0x400;

float ReadSampleAsFloat(const void* data, size_t sampleIdx, AudioSampleFormat fmt) {
    switch (fmt) {
        case AudioSampleFormat::Float32: {
            float v = static_cast<const float*>(data)[sampleIdx];
            return std::isfinite(v) ? v : 0.0f;
        }
        case AudioSampleFormat::Int16:
            return static_cast<float>(static_cast<const int16_t*>(data)[sampleIdx]) * (1.0f / 32768.0f);
        case AudioSampleFormat::Int24Packed: {
            const uint8_t* p = static_cast<const uint8_t*>(data) + sampleIdx * 3;
            int32_t v = (static_cast<int32_t>(p[0])) |
                        (static_cast<int32_t>(p[1]) << 8) |
                        (static_cast<int32_t>(p[2]) << 16);
            if (v & 0x800000) v |= 0xFF000000;
            return static_cast<float>(v) * (1.0f / 8388608.0f);
        }
        case AudioSampleFormat::Int32:
            return static_cast<float>(static_cast<double>(static_cast<const int32_t*>(data)[sampleIdx]) / 2147483648.0);
    }
    return 0.0f;
}

StereoFloat DownmixFrame(const void* inputData, size_t frameIdx, uint32_t channels, AudioSampleFormat fmt, uint32_t mask) {
    const size_t base = frameIdx * channels;
    if (channels == 1) {
        const float m = ReadSampleAsFloat(inputData, base, fmt);
        return {m, m};
    }
    if (channels == 2) {
        return {ReadSampleAsFloat(inputData, base, fmt), ReadSampleAsFloat(inputData, base + 1, fmt)};
    }

    // Channel-mask aware ITU-R BS.775 downmix preserving 7.1 SL/SR and 4.0 quad BL/BR!
    float l = 0.0f, r = 0.0f;
    float normL = 0.0f, normR = 0.0f;

    if (mask != 0) {
        uint32_t ch = 0;
        for (uint32_t bit = 0; bit < 32 && ch < channels; ++bit) {
            const uint32_t flag = (1u << bit);
            if ((mask & flag) == 0) continue;
            const float s = ReadSampleAsFloat(inputData, base + ch, fmt);
            ++ch;
            if (flag == kSpkFL) { l += s; normL += 1.0f; }
            else if (flag == kSpkFR) { r += s; normR += 1.0f; }
            else if (flag == kSpkFC) { l += s * 0.7071f; r += s * 0.7071f; normL += 0.7071f; normR += 0.7071f; }
            else if (flag == kSpkBL || flag == kSpkSL) { l += s * 0.5f; normL += 0.5f; }
            else if (flag == kSpkBR || flag == kSpkSR) { r += s * 0.5f; normR += 0.5f; }
            else if (flag == kSpkLFE) { /* drop LFE per ITU-R BS.775 */ }
        }
    } else {
        // Default layout when dwChannelMask is omitted
        if (channels == 4) {
            // Quad: FL, FR, BL, BR
            l = ReadSampleAsFloat(inputData, base + 0, fmt) + 0.5f * ReadSampleAsFloat(inputData, base + 2, fmt);
            r = ReadSampleAsFloat(inputData, base + 1, fmt) + 0.5f * ReadSampleAsFloat(inputData, base + 3, fmt);
            normL = normR = 1.5f;
        } else {
            // 5.1 / 7.1: FL, FR, FC, LFE, BL, BR [, SL, SR]
            const float fl = ReadSampleAsFloat(inputData, base + 0, fmt);
            const float fr = ReadSampleAsFloat(inputData, base + 1, fmt);
            const float fc = (channels > 2) ? ReadSampleAsFloat(inputData, base + 2, fmt) : 0.0f;
            const float bl = (channels > 4) ? ReadSampleAsFloat(inputData, base + 4, fmt) : 0.0f;
            const float br = (channels > 5) ? ReadSampleAsFloat(inputData, base + 5, fmt) : 0.0f;
            const float sl = (channels > 6) ? ReadSampleAsFloat(inputData, base + 6, fmt) : 0.0f;
            const float sr = (channels > 7) ? ReadSampleAsFloat(inputData, base + 7, fmt) : 0.0f;
            l = fl + 0.7071f * fc + 0.5f * bl + 0.5f * sl;
            r = fr + 0.7071f * fc + 0.5f * br + 0.5f * sr;
            normL = normR = 1.0f + 0.7071f + ((channels > 4) ? 0.5f : 0.0f) + ((channels > 6) ? 0.5f : 0.0f);
        }
    }

    // Safe ITU-R BS.775 normalization with C1 soft-knee ceiling (zero +2.85 dBFS hard clipping!).
    const float invNormL = (normL > 1.0f) ? (1.0f / std::max(1.0f, normL)) : 1.0f;
    const float invNormR = (normR > 1.0f) ? (1.0f / std::max(1.0f, normR)) : 1.0f;
    auto softCeil = [](float x) -> float {
        const float a = std::fabs(x);
        if (a <= 0.92f) return x;
        return ((x >= 0.0f) ? 1.0f : -1.0f) * (0.92f + 0.08f * std::tanh((a - 0.92f) / 0.08f));
    };
    return {softCeil(l * invNormL), softCeil(r * invNormR)};
}

} // namespace

FractionalResampler::FractionalResampler(uint32_t targetSampleRate)
    : m_targetSampleRate(targetSampleRate > 0 ? targetSampleRate : 48000) {
    Reset(m_targetSampleRate, m_targetSampleRate);
}

void FractionalResampler::Reset(uint32_t inputSampleRate, uint32_t targetSampleRate) {
    m_inputSampleRate = inputSampleRate > 0 ? inputSampleRate : 48000;
    m_targetSampleRate = targetSampleRate > 0 ? targetSampleRate : 48000;
    m_buf.clear();
    m_buf.push_back({0.0f, 0.0f});
    m_buf.push_back({0.0f, 0.0f});
    m_readPos = 1.0;
    m_lpfX1[0] = m_lpfX1[1] = m_lpfX2[0] = m_lpfX2[1] = 0.0;
    m_lpfY1[0] = m_lpfY1[1] = m_lpfY2[0] = m_lpfY2[1] = 0.0;
    m_lpfRate = 0;
}

float FractionalResampler::SampleCatmullRom(float p0, float p1, float p2, float p3, float t) {
    const float t2 = t * t;
    const float t3 = t2 * t;
    return 0.5f * (
        (2.0f * p1) +
        (-p0 + p2) * t +
        (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * t2 +
        (-p0 + 3.0f * p1 - 3.0f * p2 + p3) * t3);
}

int16_t FractionalResampler::FloatToInt16(float s) {
    if (!std::isfinite(s)) return 0;
    const float clamped = std::clamp(s, -1.0f, 1.0f);
    return static_cast<int16_t>(std::lround(clamped * 32767.0f));
}

void FractionalResampler::ApplyAntiAliasFilter(std::vector<StereoFloat>& samples, size_t startIdx) {
    // Only engage LPF when downsampling (e.g. 96/192 kHz DAC -> 48 kHz) to prevent foldback aliasing.
    if (m_inputSampleRate <= m_targetSampleRate + 100) return;

    if (m_lpfRate != m_inputSampleRate) {
        m_lpfX1[0] = m_lpfX1[1] = m_lpfX2[0] = m_lpfX2[1] = 0.0;
        m_lpfY1[0] = m_lpfY1[1] = m_lpfY2[0] = m_lpfY2[1] = 0.0;
        const double fc = 0.44 * static_cast<double>(m_targetSampleRate);
        const double w0 = 2.0 * kPi * fc / static_cast<double>(m_inputSampleRate);
        const double cosW0 = std::cos(w0);
        const double sinW0 = std::sin(w0);
        const double alpha = sinW0 / std::sqrt(2.0);
        const double a0 = 1.0 + alpha;
        m_lpfB0 = ((1.0 - cosW0) * 0.5) / a0;
        m_lpfB1 = (1.0 - cosW0) / a0;
        m_lpfB2 = ((1.0 - cosW0) * 0.5) / a0;
        m_lpfA1 = (-2.0 * cosW0) / a0;
        m_lpfA2 = (1.0 - alpha) / a0;
        m_lpfRate = m_inputSampleRate;
    }

    for (size_t i = startIdx; i < samples.size(); ++i) {
        double xl = samples[i].l, xr = samples[i].r;
        double yl = m_lpfB0 * xl + m_lpfB1 * m_lpfX1[0] + m_lpfB2 * m_lpfX2[0] - m_lpfA1 * m_lpfY1[0] - m_lpfA2 * m_lpfY2[0];
        double yr = m_lpfB0 * xr + m_lpfB1 * m_lpfX1[1] + m_lpfB2 * m_lpfX2[1] - m_lpfA1 * m_lpfY1[1] - m_lpfA2 * m_lpfY2[1];
        m_lpfX2[0] = m_lpfX1[0]; m_lpfX1[0] = xl; m_lpfY2[0] = m_lpfY1[0]; m_lpfY1[0] = yl;
        m_lpfX2[1] = m_lpfX1[1]; m_lpfX1[1] = xr; m_lpfY2[1] = m_lpfY1[1]; m_lpfY1[1] = yr;
        samples[i].l = static_cast<float>(yl);
        samples[i].r = static_cast<float>(yr);
    }
}

void FractionalResampler::Process(
    const void* inputData,
    size_t inputFrames,
    uint32_t channels,
    AudioSampleFormat format,
    uint32_t inputSampleRate,
    double driftRatioCorrection,
    std::vector<int16_t>& outStereoInterleaved,
    uint32_t channelMask) {
    if (!inputData || inputFrames == 0 || channels == 0) return;
    if (inputSampleRate > 0 && inputSampleRate != m_inputSampleRate) {
        m_inputSampleRate = inputSampleRate;
    }

    const double clampedCorrection = std::clamp(driftRatioCorrection, 0.995, 1.005);
    const size_t prevSize = m_buf.size();
    m_buf.resize(prevSize + inputFrames);

    for (size_t f = 0; f < inputFrames; ++f) {
        m_buf[prevSize + f] = DownmixFrame(inputData, f, channels, format, channelMask);
    }

    ApplyAntiAliasFilter(m_buf, prevSize);

    const double step = (static_cast<double>(m_inputSampleRate) / static_cast<double>(m_targetSampleRate)) / clampedCorrection;

    while (m_readPos + 2.0 < static_cast<double>(m_buf.size())) {
        const size_t i = static_cast<size_t>(m_readPos);
        const float t = static_cast<float>(m_readPos - static_cast<double>(i));
        if (std::fabs(t) < 1e-6f && std::fabs(step - 1.0) < 1e-6) {
            outStereoInterleaved.push_back(FloatToInt16(m_buf[i].l));
            outStereoInterleaved.push_back(FloatToInt16(m_buf[i].r));
        } else {
            const StereoFloat& p0 = m_buf[i - 1];
            const StereoFloat& p1 = m_buf[i];
            const StereoFloat& p2 = m_buf[i + 1];
            const StereoFloat& p3 = m_buf[i + 2];
            outStereoInterleaved.push_back(FloatToInt16(SampleCatmullRom(p0.l, p1.l, p2.l, p3.l, t)));
            outStereoInterleaved.push_back(FloatToInt16(SampleCatmullRom(p0.r, p1.r, p2.r, p3.r, t)));
        }
        m_readPos += step;
    }

    if (m_readPos >= 2.0) {
        const size_t drop = static_cast<size_t>(m_readPos) - 1;
        if (drop > 0 && drop < m_buf.size()) {
            m_buf.erase(m_buf.begin(), m_buf.begin() + static_cast<std::ptrdiff_t>(drop));
            m_readPos -= static_cast<double>(drop);
        }
    }
}

void FractionalResampler::AppendSilence(size_t outputFrames, std::vector<int16_t>& outStereoInterleaved) {
    if (outputFrames == 0) return;
    outStereoInterleaved.resize(outStereoInterleaved.size() + outputFrames * 2, 0);
}

void ClockDriftController::Reset(int64_t sessionStartQpc, int64_t qpcFreq, uint32_t targetSampleRate) {
    m_sessionStartQpc = sessionStartQpc;
    m_qpcFreq = qpcFreq > 0 ? qpcFreq : 10000000;
    m_targetSampleRate = targetSampleRate > 0 ? targetSampleRate : 48000;
    m_totalOutputFrames = 0;
    m_smoothedDriftMs = 0.0;
    m_integralDriftSec = 0.0;
    m_currentRatio = 1.0;
    m_initialized = true;
}

size_t ClockDriftController::ComputeSilencePaddingFrames(int64_t packetStartQpc, size_t maxPadFrames) {
    if (!m_initialized || packetStartQpc <= m_sessionStartQpc) return 0;
    const double elapsedSec = static_cast<double>(packetStartQpc - m_sessionStartQpc) / static_cast<double>(m_qpcFreq);
    const double expectedFrames = elapsedSec * static_cast<double>(m_targetSampleRate);
    const double deficitFrames = expectedFrames - static_cast<double>(m_totalOutputFrames);
    const double gapThresholdFrames = 0.055 * static_cast<double>(m_targetSampleRate); // 55 ms avoids spurious clicks on USB/BT jitter
    if (deficitFrames > gapThresholdFrames) {
        return std::min(maxPadFrames, static_cast<size_t>(std::llround(deficitFrames)));
    }
    return 0;
}

size_t ClockDriftController::ComputeAheadDropFrames(int64_t packetStartQpc, size_t availableFrames) {
    if (!m_initialized || packetStartQpc <= m_sessionStartQpc || availableFrames == 0) return 0;
    const double elapsedSec = static_cast<double>(packetStartQpc - m_sessionStartQpc) / static_cast<double>(m_qpcFreq);
    const double expectedFrames = elapsedSec * static_cast<double>(m_targetSampleRate);
    const double aheadFrames = static_cast<double>(m_totalOutputFrames) - expectedFrames;
    const double threshold = 0.120 * static_cast<double>(m_targetSampleRate); // 120 ms ahead (smaller drifts glide click-free via PI!)
    if (aheadFrames > threshold) {
        return std::min(availableFrames, static_cast<size_t>(std::llround(aheadFrames)));
    }
    return 0;
}

double ClockDriftController::UpdateAndGetCorrection(int64_t packetEndQpc, size_t incomingEstimatedOutputFrames) {
    if (!m_initialized || packetEndQpc <= m_sessionStartQpc) {
        m_currentRatio = 1.0;
        return 1.0;
    }

    const double elapsedSec = static_cast<double>(packetEndQpc - m_sessionStartQpc) / static_cast<double>(m_qpcFreq);
    const double expectedFrames = elapsedSec * static_cast<double>(m_targetSampleRate);
    const double projectedFrames = static_cast<double>(m_totalOutputFrames + incomingEstimatedOutputFrames);
    const double rawDriftMs = ((expectedFrames - projectedFrames) * 1000.0) / static_cast<double>(m_targetSampleRate);

    constexpr double kAlpha = 0.02;
    m_smoothedDriftMs = m_smoothedDriftMs * (1.0 - kAlpha) + rawDriftMs * kAlpha;

    // PI controller eliminates steady-state offset even under +/- 500 ppm USB/BT skew.
    const double driftSec = m_smoothedDriftMs / 1000.0;
    m_integralDriftSec = std::clamp(m_integralDriftSec + driftSec * 0.002, -0.05, 0.05);

    constexpr double kDeadbandMs = 0.5;
    if (std::fabs(m_smoothedDriftMs) < kDeadbandMs && std::fabs(m_integralDriftSec) < 0.0005) {
        m_currentRatio = 1.0;
    } else {
        constexpr double kKp = 0.08;
        constexpr double kKi = 0.025;
        const double maxCorr = (std::fabs(m_smoothedDriftMs) > 30.0) ? 0.0050 : 0.0025;
        m_currentRatio = std::clamp(1.0 + kKp * driftSec + kKi * m_integralDriftSec, 1.0 - maxCorr, 1.0 + maxCorr);
    }
    return m_currentRatio;
}

void ClockDriftController::RecordOutputFrames(size_t outputFrames) {
    m_totalOutputFrames += outputFrames;
}

bool RunClockDriftSelfTest(std::vector<DriftTestResult>& outResults) {
    outResults.clear();
    const double skewCasesPpm[] = {50.0, -100.0, 500.0};
    constexpr uint32_t kRate = 48000;
    constexpr int64_t kQpcFreq = 10000000;
    constexpr double kDurationSec = 7200.0;
    constexpr size_t kChunkFrames = 480;

    bool allPassed = true;
    for (double skewPpm : skewCasesPpm) {
        const double actualHardwareRate = static_cast<double>(kRate) * (1.0 + skewPpm * 1e-6);
        const double packetQpcDelta = (static_cast<double>(kChunkFrames) / actualHardwareRate) * static_cast<double>(kQpcFreq);
        const uint64_t totalPackets = static_cast<uint64_t>(std::llround((kDurationSec * actualHardwareRate) / kChunkFrames));

        FractionalResampler resampler(kRate);
        ClockDriftController ctrl;
        ctrl.Reset(0, kQpcFreq, kRate);

        std::vector<float> sineIn(kChunkFrames * 2, 0.0f);
        std::vector<int16_t> outPcm;
        outPcm.reserve(kChunkFrames * 4);

        double maxCorrPpm = 0.0;
        double finalEndQpc = 0.0;
        double phase = 0.0;
        const double phaseInc = (2.0 * kPi * 1000.0) / actualHardwareRate;
        bool waveformClean = true;

        for (uint64_t p = 1; p <= totalPackets; ++p) {
            // Real 1 kHz stereo sine wave at -6 dBFS
            for (size_t i = 0; i < kChunkFrames; ++i) {
                const float s = static_cast<float>(0.5 * std::sin(phase));
                sineIn[i * 2] = s;
                sineIn[i * 2 + 1] = -s;
                phase += phaseInc;
                if (phase >= 2.0 * kPi) phase -= 2.0 * kPi;
            }

            const double endQpc = static_cast<double>(p) * packetQpcDelta;
            finalEndQpc = endQpc;
            const double ratio = ctrl.UpdateAndGetCorrection(static_cast<int64_t>(std::llround(endQpc)), kChunkFrames);
            const double corrPpm = std::fabs((ratio - 1.0) * 1e6);
            if (corrPpm > maxCorrPpm) maxCorrPpm = corrPpm;

            outPcm.clear();
            resampler.Process(sineIn.data(), kChunkFrames, 2, AudioSampleFormat::Float32, kRate, ratio, outPcm);
            for (int16_t smp : outPcm) {
                if (smp == 32767 || smp == -32768) waveformClean = false;
            }
            ctrl.RecordOutputFrames(outPcm.size() / 2);
        }

        const double expectedSamples = (finalEndQpc / static_cast<double>(kQpcFreq)) * static_cast<double>(kRate);
        const double uncorrectedSamples = static_cast<double>(totalPackets) * kChunkFrames;
        const double uncorrectedDriftMs = ((expectedSamples - uncorrectedSamples) * 1000.0) / static_cast<double>(kRate);
        const double residualDriftMs = ((expectedSamples - static_cast<double>(ctrl.TotalOutputFrames())) * 1000.0) / static_cast<double>(kRate);

        DriftTestResult res;
        res.skewPpm = skewPpm;
        res.uncorrectedDriftMs = uncorrectedDriftMs;
        res.residualDriftMs = residualDriftMs;
        res.maxCorrectionPpm = maxCorrPpm;
        res.waveformClean = waveformClean;
        res.passed = (std::fabs(residualDriftMs) < 5.0) && waveformClean;
        if (!res.passed) allPassed = false;
        outResults.push_back(res);
    }

    return allPassed;
}

} // namespace zerocap
