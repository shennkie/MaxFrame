#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace zerocap {

enum class HighlightSensitivity {
    Off = 0,
    Low = 1,
    Balanced = 2,
    High = 3
};

struct AutoHighlightEvent {
    bool triggered = false;
    int64_t pts100ns = 0;
    std::string reason;
    float score = 0.0f;
};

// 100% Local, Zero-Telemetry, Zero-Injection Smart Auto-Highlight Detector:
// Combines two zero-overhead signals already computed in ZeroCap's pipeline:
//   1. NVENC non-keyframe compressed bitrate/complexity surge (firefights, explosions, flicks)
//   2. Real-time WASAPI Audio Peak surge (mic hype/reaction + game explosion/kill-chime peaks)
// Emits chapter bookmarks cleanly with warm-up gating and anti-spam cooldown.
class SmartHighlightDetector {
public:
    void Configure(HighlightSensitivity sens, double cooldownSeconds = 15.0) {
        m_sens = sens;
        m_cooldown100ns = static_cast<int64_t>(std::max(3.0, cooldownSeconds) * 10000000.0);
        Reset();
    }

    void Reset() {
        m_videoSamples = 0;
        m_emaBytes = 0.0;
        m_emaVar = 0.0;
        m_emaSysDb = -48.0;
        m_emaMicDb = -60.0;
        m_lastSysPeakDb = -96.0f;
        m_lastMicPeakDb = -96.0f;
        m_lastTriggerPts100ns = INT64_MIN;
        m_audioBurstScore = 0.0f;
        m_totalAutoHighlights = 0;
    }

    void ObserveAudioPeaks(float sysPeakDb, float micPeakDb) {
        if (m_sens == HighlightSensitivity::Off) return;
        m_lastSysPeakDb = sysPeakDb;
        m_lastMicPeakDb = micPeakDb;
        if (sysPeakDb > -85.0f) {
            m_emaSysDb = m_emaSysDb * 0.96 + static_cast<double>(sysPeakDb) * 0.04;
        }
        if (micPeakDb > -85.0f) {
            m_emaMicDb = m_emaMicDb * 0.96 + static_cast<double>(micPeakDb) * 0.04;
        }
        const float sysDelta = (sysPeakDb > -14.0f) ? std::max(0.0f, sysPeakDb - static_cast<float>(m_emaSysDb)) : 0.0f;
        const float micDelta = (micPeakDb > -16.0f) ? std::max(0.0f, micPeakDb - static_cast<float>(m_emaMicDb)) : 0.0f;
        const float burst = std::max(sysDelta * 0.14f, micDelta * 0.18f);
        m_audioBurstScore = std::max(burst, m_audioBurstScore * 0.88f);
    }

    AutoHighlightEvent ObserveVideoPacket(int64_t pts100ns, size_t bytes, bool isKeyFrame) {
        AutoHighlightEvent ev{};
        if (m_sens == HighlightSensitivity::Off || isKeyFrame || bytes == 0) {
            return ev;
        }

        const double val = static_cast<double>(bytes);
        ++m_videoSamples;
        if (m_videoSamples == 1) {
            m_emaBytes = val;
            m_emaVar = val * val * 0.04;
            return ev;
        }

        const double diff = val - m_emaBytes;
        const double stdDev = std::sqrt(std::max(m_emaVar, m_emaBytes * m_emaBytes * 0.01));
        const float videoZ = (stdDev > 1.0) ? static_cast<float>(diff / stdDev) : 0.0f;

        // Update exponential baseline slowly so genuine action bursts stand out
        constexpr double alpha = 0.015;
        m_emaBytes += alpha * diff;
        m_emaVar = (1.0 - alpha) * m_emaVar + alpha * (diff * diff);

        // Require at least ~3s warm-up (180 non-IDR frames) unless strong audio hype occurs after 1s
        if (m_videoSamples < 90) return ev;

        if (m_lastTriggerPts100ns != INT64_MIN && (pts100ns - m_lastTriggerPts100ns) < m_cooldown100ns) {
            return ev;
        }

        const float thresh = (m_sens == HighlightSensitivity::High)     ? 2.4f :
                             (m_sens == HighlightSensitivity::Balanced) ? 3.2f : 4.2f;
        const float combined = std::max(0.0f, videoZ) * 0.85f + m_audioBurstScore;

        if (combined >= thresh && (videoZ >= 2.0f || m_audioBurstScore >= 2.0f)) {
            m_lastTriggerPts100ns = pts100ns;
            ++m_totalAutoHighlights;
            ev.triggered = true;
            ev.pts100ns = pts100ns;
            ev.score = combined;
            if (m_audioBurstScore >= 2.0f && videoZ >= 2.0f) {
                ev.reason = "Auto-Highlight (Clutch)";
            } else if (m_audioBurstScore >= 2.0f) {
                ev.reason = (m_lastMicPeakDb > -14.0f) ? "Auto-Highlight (Mic Hype)" : "Auto-Highlight (Audio Spike)";
            } else {
                ev.reason = "Auto-Highlight (Action)";
            }
            m_audioBurstScore = 0.0f;
        }
        return ev;
    }

    uint32_t TotalTriggered() const { return m_totalAutoHighlights; }

private:
    HighlightSensitivity m_sens = HighlightSensitivity::Off;
    int64_t m_cooldown100ns = 150000000LL;
    uint64_t m_videoSamples = 0;
    double m_emaBytes = 0.0;
    double m_emaVar = 0.0;
    double m_emaSysDb = -48.0;
    double m_emaMicDb = -60.0;
    float m_lastSysPeakDb = -96.0f;
    float m_lastMicPeakDb = -96.0f;
    int64_t m_lastTriggerPts100ns = INT64_MIN;
    float m_audioBurstScore = 0.0f;
    uint32_t m_totalAutoHighlights = 0;
};

} // namespace zerocap
