#include "cadence/cadence_engine.h"

#include <numeric>

namespace fb {

void CadenceEngine::Reset() {
    totalFrames_ = 0;
    acceptedFrames_ = 0;
    phaseShifts_ = 0;
    phase_ = 0;
    hasAcceptedOnce_ = false;
    uniqueWindow_.fill(0);
    windowPos_ = 0;
    windowCount_ = 0;
    autoEffectiveMode_ = CadenceMode::Fps60;
}

void CadenceEngine::SetConfig(const CadenceConfig& cfg) {
    config_ = cfg;
}

CadenceDecision CadenceEngine::Evaluate(double madVsLastCapture, double madVsLastAccepted) {
    CadenceDecision decision{};
    decision.lastMad = madVsLastAccepted;

    // First frame is always accepted to seed reference buffers.
    if (!hasAcceptedOnce_) {
        hasAcceptedOnce_ = true;
        phase_ = static_cast<uint8_t>(totalFrames_ & 1ULL);
        ++totalFrames_;
        ++acceptedFrames_;
        uniqueWindow_[windowPos_] = 1;
        windowPos_ = (windowPos_ + 1) % kWindowSize;
        windowCount_ = 1;
        decision.acceptFrame = true;
        decision.estimatedUniqueFps = 60.0;
        decision.effectiveMode = (config_.mode == CadenceMode::AutoDetect) ? autoEffectiveMode_ : config_.mode;
        return decision;
    }

    // Update sliding 30-frame uniqueness estimate (assuming 60 Hz wire cadence)
    const uint8_t isUniqueCapture = (madVsLastCapture >= config_.madThreshold) ? 1 : 0;
    uniqueWindow_[windowPos_] = isUniqueCapture;
    windowPos_ = (windowPos_ + 1) % kWindowSize;
    if (windowCount_ < kWindowSize) {
        ++windowCount_;
    }

    size_t uniqueSum = 0;
    for (size_t i = 0; i < windowCount_; ++i) {
        uniqueSum += uniqueWindow_[i];
    }
    const double estimatedUniqueFps = (windowCount_ > 0)
        ? (60.0 * static_cast<double>(uniqueSum) / static_cast<double>(windowCount_))
        : 60.0;
    decision.estimatedUniqueFps = estimatedUniqueFps;

    CadenceMode activeMode = config_.mode;
    if (config_.mode == CadenceMode::AutoDetect) {
        if (windowCount_ >= 10) {
            if (estimatedUniqueFps >= 54.0) {
                autoEffectiveMode_ = CadenceMode::Fps60;
            } else if (estimatedUniqueFps <= 34.0) {
                autoEffectiveMode_ = CadenceMode::Fps30Locked;
            } else {
                autoEffectiveMode_ = CadenceMode::AdaptiveOdd;
            }
        }
        activeMode = autoEffectiveMode_;
    }
    decision.effectiveMode = activeMode;

    const uint64_t frameIdx = totalFrames_;
    ++totalFrames_;

    switch (activeMode) {
        case CadenceMode::Fps60: {
            decision.acceptFrame = true;
            ++acceptedFrames_;
            break;
        }
        case CadenceMode::Fps30Locked: {
            const bool isKeepSlot = ((frameIdx & 1ULL) == phase_);
            if (isKeepSlot) {
                // Always keep a steady 30.00 Hz cadence for external Frame Gen / VRR even on static screens.
                // Phase-lock watchdog: if the kept slot is a duplicate of the immediately preceding
                // capture frame (madVsLastCapture < threshold) while differing from the last accepted
                // frame (madVsLastAccepted >= threshold), we are locked on the 2nd (late) copy of [A,A,B,B].
                // Flip phase by 1 so the next cycle snaps onto the 1st (lowest-latency) copy.
                if (madVsLastCapture < config_.madThreshold && madVsLastAccepted >= config_.madThreshold) {
                    phase_ ^= 1U;
                    ++phaseShifts_;
                    decision.phaseShifted = true;
                }
                decision.acceptFrame = true;
                ++acceptedFrames_;
            } else {
                decision.acceptFrame = false;
            }
            break;
        }
        case CadenceMode::AdaptiveOdd:
        default: {
            if (madVsLastAccepted >= config_.madThreshold) {
                decision.acceptFrame = true;
                ++acceptedFrames_;
            } else {
                decision.acceptFrame = false;
            }
            break;
        }
    }

    return decision;
}

}  // namespace fb
