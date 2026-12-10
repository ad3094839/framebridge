#include "cadence/frame_gen_pacer.h"

#include <algorithm>

namespace fb {

uint32_t FrameGenPacer::MultiplierForMode(FrameGenMode mode) {
    switch (mode) {
        case FrameGenMode::InApp2x: return 2;
        case FrameGenMode::InApp3x: return 3;
        case FrameGenMode::InApp4x: return 4;
        case FrameGenMode::Off:
        default: return 1;
    }
}

void FrameGenPacer::Reset() {
    head_ = 0;
    count_ = 0;
    hasLastArrival_ = false;
    lastArrivalQpc_ = 0;
    uniqueIntervalMs_ = 16.667;
    lastEffMode_ = CadenceMode::AutoDetect;
}

void FrameGenPacer::OnUniqueFrameArrived(
    uint64_t nowQpc,
    double qpcFreqHz,
    FrameGenMode mode,
    CadenceMode effMode,
    bool sceneCut) {
    auto nominalForMode = [](CadenceMode m) -> double {
        switch (m) {
            case CadenceMode::Fps30Locked: return 33.333;
            case CadenceMode::AdaptiveOdd: return 25.000;
            case CadenceMode::Fps60:
            case CadenceMode::AutoDetect:
            default: return 16.667;
        }
    };

    if (effMode != lastEffMode_) {
        uniqueIntervalMs_ = nominalForMode(effMode);
        lastEffMode_ = effMode;
    }

    if (hasLastArrival_ && qpcFreqHz > 0.0 && nowQpc > lastArrivalQpc_) {
        const double measuredMs = (static_cast<double>(nowQpc - lastArrivalQpc_) * 1000.0) / qpcFreqHz;
        if (measuredMs >= 12.0 && measuredMs <= 50.0) {
            uniqueIntervalMs_ = 0.80 * uniqueIntervalMs_ + 0.20 * measuredMs;
        }
    } else if (!hasLastArrival_) {
        uniqueIntervalMs_ = nominalForMode(effMode);
    }

    uniqueIntervalMs_ = std::clamp(uniqueIntervalMs_, 14.0, 40.0);
    lastArrivalQpc_ = nowQpc;
    hasLastArrival_ = true;

    // Replace any unconsumed stale sub-frames so cadence transitions never add latency
    head_ = 0;
    count_ = 0;

    const uint32_t m = MultiplierForMode(mode);
    const double stepMs = uniqueIntervalMs_ / static_cast<double>(m);
    for (uint32_t k = 1; k <= m; ++k) {
        PacedSubFrame sf{};
        sf.valid = true;
        sf.alpha = static_cast<float>(k) / static_cast<float>(m);
        sf.isNewUniqueFrame = (k == 1);
        sf.isSceneCut = sceneCut;
        const double offsetSec = (static_cast<double>(k - 1) * stepMs) / 1000.0;
        sf.targetQpc = nowQpc + static_cast<uint64_t>(offsetSec * qpcFreqHz);
        queue_[k - 1] = sf;
    }
    count_ = m;
}

PacedSubFrame FrameGenPacer::PopDueSubFrame(uint64_t nowQpc, double qpcFreqHz, double toleranceMs) {
    if (count_ == 0) {
        return {};
    }
    const PacedSubFrame& front = queue_[head_];
    const uint64_t tolTicks = (qpcFreqHz > 0.0 && toleranceMs > 0.0)
        ? static_cast<uint64_t>((toleranceMs / 1000.0) * qpcFreqHz)
        : 0ULL;

    if (!front.isNewUniqueFrame && (nowQpc + tolTicks) < front.targetQpc) {
        return {};
    }

    PacedSubFrame result = front;
    head_ = (head_ + 1) % kMaxQueue;
    --count_;
    return result;
}

}  // namespace fb
