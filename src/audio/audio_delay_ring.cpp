#include "audio/audio_delay_ring.h"

#include <algorithm>
#include <cmath>

namespace fb {

double ComputeAutoLipSyncDelayMs(const LipSyncEstimateInput& in, double* outAutoPartMs) {
    double autoPart = 0.0;
    if (!in.rawPassthrough && in.autoLipSync) {
        if (in.frameGenMode != FrameGenMode::Off) {
            autoPart = std::clamp(in.smoothedUniqueIntervalMs, 8.0, 50.0) +
                       std::clamp(in.gpuTotalMs, 0.0, 25.0);
        } else {
            autoPart = std::clamp(in.gpuTotalMs, 0.0, 25.0) +
                       (in.smoothPacerEnabled ? std::clamp(in.pacerTargetMs * 0.5, 0.0, 25.0) : 0.0);
        }
    }
    if (outAutoPartMs) {
        *outAutoPartMs = autoPart;
    }
    return std::clamp(autoPart + static_cast<double>(in.manualDelayMs), 0.0, 450.0);
}

AudioDelayRing::AudioDelayRing() {
    Reset(kDefaultSampleRate, 10.0);
}

void AudioDelayRing::Reset(uint32_t sampleRate, double initialDelayMs) {
    sampleRate_ = (sampleRate >= 8000 && sampleRate <= 192000) ? sampleRate : kDefaultSampleRate;
    capacityFrames_ = static_cast<size_t>((static_cast<double>(sampleRate_) * kCapacityMs) / 1000.0);
    if (capacityFrames_ < 1024) {
        capacityFrames_ = 1024;
    }
    ring_.assign(capacityFrames_ * kChannels, 0.0f);

    const double clampedMs = std::clamp(initialDelayMs, 0.0, kCapacityMs - 50.0);
    const uint64_t prefill = static_cast<uint64_t>((clampedMs * 0.001) * static_cast<double>(sampleRate_));
    writeIndex_ = prefill;
    readPos_ = 0.0;
    smoothedFillFrames_ = static_cast<double>(prefill);
    piIntegral_ = 0.0;
    driftRatio_ = 1.0;
    effectiveDelayMs_ = clampedMs;
    currentGain_ = 0.0f;
    peakL_ = 0.0f;
    peakR_ = 0.0f;
    underruns_ = 0;
    overruns_ = 0;
}

float AudioDelayRing::SampleAt(uint64_t frameIdx, uint32_t ch) const {
    const size_t slot = static_cast<size_t>(frameIdx % capacityFrames_);
    return ring_[slot * kChannels + ch];
}

void AudioDelayRing::PushInterleaved(const float* samples, size_t frameCount) {
    if (!samples || frameCount == 0 || ring_.empty()) {
        return;
    }

    if (frameCount >= capacityFrames_ - 2) {
        const size_t skip = frameCount - (capacityFrames_ - 2);
        samples += skip * kChannels;
        frameCount = capacityFrames_ - 2;
        ++overruns_;
    }

    const double maxFill = static_cast<double>(capacityFrames_ - 2);
    const double currentAvail = static_cast<double>(writeIndex_) - readPos_;
    if (currentAvail + static_cast<double>(frameCount) > maxFill) {
        const double newRead = static_cast<double>(writeIndex_ + frameCount) - maxFill;
        if (newRead > readPos_) {
            readPos_ = newRead;
            ++overruns_;
        }
    }

    float maxL = 0.0f;
    float maxR = 0.0f;
    for (size_t i = 0; i < frameCount; ++i) {
        const float l = samples[i * 2 + 0];
        const float r = samples[i * 2 + 1];
        const size_t slot = static_cast<size_t>((writeIndex_ + i) % capacityFrames_);
        ring_[slot * 2 + 0] = l;
        ring_[slot * 2 + 1] = r;
        const float al = std::fabs(l);
        const float ar = std::fabs(r);
        if (al > maxL) maxL = al;
        if (ar > maxR) maxR = ar;
    }

    writeIndex_ += frameCount;
    peakL_ = (std::max)(maxL, peakL_ * 0.85f);
    peakR_ = (std::max)(maxR, peakR_ * 0.85f);
}

void AudioDelayRing::PopResampled(
    float* outSamples,
    size_t frameCount,
    double targetDelayMs,
    float targetVolume,
    bool muted) {
    if (!outSamples || frameCount == 0 || ring_.empty()) {
        return;
    }

    const double sr = static_cast<double>(sampleRate_);
    const double targetFrames = std::clamp(
        targetDelayMs * 0.001 * sr,
        0.0,
        static_cast<double>(capacityFrames_ - frameCount - 16));

    double avail = static_cast<double>(writeIndex_) - readPos_;
    if (avail < 0.0) {
        readPos_ = static_cast<double>(writeIndex_);
        avail = 0.0;
    }

    // Smooth post-pop fill level for PI clock-drift & delay-slew controller
    const double postPopAvail = (std::max)(0.0, avail - static_cast<double>(frameCount));
    smoothedFillFrames_ = smoothedFillFrames_ * 0.96 + postPopAvail * 0.04;
    const double errorFrames = smoothedFillFrames_ - targetFrames;
    const double deadbandFrames = 0.0015 * sr;  // +/- 1.5 ms deadband

    constexpr double kKp = 0.000025;
    constexpr double kKi = 0.000020;
    constexpr double kMaxIntegral = 0.0035 / kKi;

    if (std::fabs(errorFrames) > 0.15 * sr) {
        // Gross step (>150 ms) -> resync cleanly with fade-in
        readPos_ = (std::max)(0.0, static_cast<double>(writeIndex_) - targetFrames);
        if (readPos_ + static_cast<double>(frameCount) > static_cast<double>(writeIndex_)) {
            readPos_ = static_cast<double>(writeIndex_);
        }
        smoothedFillFrames_ = targetFrames;
        piIntegral_ = 0.0;
        driftRatio_ = 1.0;
        currentGain_ = 0.0f;
        avail = static_cast<double>(writeIndex_) - readPos_;
    } else if (std::fabs(errorFrames) > deadbandFrames) {
        const double activeErr = (errorFrames > 0.0)
            ? (errorFrames - deadbandFrames)
            : (errorFrames + deadbandFrames);
        const double pTerm = kKp * activeErr;
        if (std::fabs(pTerm) < 0.0045) {
            const double blockSec = static_cast<double>(frameCount) / sr;
            piIntegral_ = std::clamp(piIntegral_ + activeErr * blockSec, -kMaxIntegral, kMaxIntegral);
        }
        const double delta = std::clamp(pTerm + kKi * piIntegral_, -0.005, 0.005);
        driftRatio_ = 1.0 + delta;
    } else {
        // Gently hold accumulated drift trim inside deadband
        driftRatio_ = 1.0 + std::clamp(kKi * piIntegral_, -0.005, 0.005);
    }

    const float desiredGain = muted ? 0.0f : std::clamp(targetVolume, 0.0f, 1.0f);
    const float rampStep = 1.0f / (std::max)(1.0f, 0.005f * static_cast<float>(sampleRate_));

    bool hadUnderrun = false;
    for (size_t i = 0; i < frameCount; ++i) {
        if (currentGain_ < desiredGain) {
            currentGain_ = (std::min)(desiredGain, currentGain_ + rampStep);
        } else if (currentGain_ > desiredGain) {
            currentGain_ = (std::max)(desiredGain, currentGain_ - rampStep);
        }

        if (readPos_ + 1.0 >= static_cast<double>(writeIndex_)) {
            outSamples[i * 2 + 0] = 0.0f;
            outSamples[i * 2 + 1] = 0.0f;
            currentGain_ = 0.0f;
            hadUnderrun = true;
            continue;
        }

        const uint64_t idx0 = static_cast<uint64_t>(readPos_);
        const uint64_t idx1 = idx0 + 1;
        const float frac = static_cast<float>(readPos_ - static_cast<double>(idx0));

        const float l0 = SampleAt(idx0, 0);
        const float l1 = SampleAt(idx1, 0);
        const float r0 = SampleAt(idx0, 1);
        const float r1 = SampleAt(idx1, 1);

        outSamples[i * 2 + 0] = (l0 + (l1 - l0) * frac) * currentGain_;
        outSamples[i * 2 + 1] = (r0 + (r1 - r0) * frac) * currentGain_;

        readPos_ += driftRatio_;
    }

    if (hadUnderrun) {
        ++underruns_;
    }

    const double remainFrames = (std::max)(0.0, static_cast<double>(writeIndex_) - readPos_);
    effectiveDelayMs_ = (remainFrames * 1000.0) / sr;
    peakL_ *= 0.92f;
    peakR_ *= 0.92f;
}

}  // namespace fb
