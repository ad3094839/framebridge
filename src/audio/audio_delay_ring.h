#pragma once

#include "config/render_settings.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace fb {

struct LipSyncEstimateInput {
    bool rawPassthrough = false;
    FrameGenMode frameGenMode = FrameGenMode::Off;
    bool smoothPacerEnabled = false;
    double smoothedUniqueIntervalMs = 16.667;
    double gpuTotalMs = 0.0;
    double pacerTargetMs = 33.333;
    bool autoLipSync = true;
    float manualDelayMs = 0.0f;
};

/// Computes the target audio delay in milliseconds from active video pipeline latency and manual trim.
double ComputeAutoLipSyncDelayMs(const LipSyncEstimateInput& in, double* outAutoPartMs = nullptr);

/// Thread-safe-per-SPSC-role 500 ms stereo float32 delay ring buffer with PI clock-drift compensation.
/// Note: Caller synchronizes concurrent Reset() vs Push/Pop; PushInterleaved and PopResampled
/// are intended for a single producer and single consumer when protected or called sequentially.
class AudioDelayRing {
public:
    static constexpr uint32_t kDefaultSampleRate = 48000;
    static constexpr uint32_t kChannels = 2;
    static constexpr double kCapacityMs = 500.0;

    AudioDelayRing();

    void Reset(uint32_t sampleRate = kDefaultSampleRate, double initialDelayMs = 10.0);

    void PushInterleaved(const float* samples, size_t frameCount);
    void PopResampled(
        float* outSamples,
        size_t frameCount,
        double targetDelayMs,
        float targetVolume,
        bool muted);

    uint32_t SampleRate() const { return sampleRate_; }
    double EffectiveDelayMs() const { return effectiveDelayMs_; }
    double DriftPct() const { return (driftRatio_ - 1.0) * 100.0; }
    float PeakLeft() const { return peakL_; }
    float PeakRight() const { return peakR_; }
    uint64_t Underruns() const { return underruns_; }
    uint64_t Overruns() const { return overruns_; }

private:
    float SampleAt(uint64_t frameIdx, uint32_t ch) const;

    uint32_t sampleRate_ = kDefaultSampleRate;
    size_t capacityFrames_ = 24000;
    std::vector<float> ring_;

    uint64_t writeIndex_ = 0;
    double readPos_ = 0.0;

    double smoothedFillFrames_ = 0.0;
    double piIntegral_ = 0.0;
    double driftRatio_ = 1.0;
    double effectiveDelayMs_ = 0.0;

    float currentGain_ = 0.85f;
    float peakL_ = 0.0f;
    float peakR_ = 0.0f;
    uint64_t underruns_ = 0;
    uint64_t overruns_ = 0;
};

}  // namespace fb
