#pragma once

#include "cadence/cadence_engine.h"
#include "config/render_settings.h"

#include <array>
#include <cstdint>

namespace fb {

struct PacedSubFrame {
    bool valid = false;
    float alpha = 1.0f;
    bool isNewUniqueFrame = false;
    bool isSceneCut = false;
    uint64_t targetQpc = 0;
};

/// Schedules 1..4 evenly paced sub-frames across each unique Xbox game frame interval.
/// Sub-frame k = 1..M outputs alpha = k / M, with k = 1 flagged as isNewUniqueFrame = true.
class FrameGenPacer {
public:
    static uint32_t MultiplierForMode(FrameGenMode mode);

    void Reset();

    void OnUniqueFrameArrived(
        uint64_t nowQpc,
        double qpcFreqHz,
        FrameGenMode mode,
        CadenceMode effMode,
        bool sceneCut);

    bool HasPendingSubFrame() const { return count_ > 0; }
    uint64_t NextTargetQpc() const { return (count_ > 0) ? queue_[head_].targetQpc : 0; }
    double SmoothedUniqueIntervalMs() const { return uniqueIntervalMs_; }

    /// Pops and returns the next sub-frame if nowQpc is within toleranceMs of targetQpc
    /// (or if isNewUniqueFrame is true, which is always immediately due).
    PacedSubFrame PopDueSubFrame(uint64_t nowQpc, double qpcFreqHz, double toleranceMs = 0.25);

private:
    static constexpr size_t kMaxQueue = 4;
    std::array<PacedSubFrame, kMaxQueue> queue_{};
    size_t head_ = 0;
    size_t count_ = 0;

    bool hasLastArrival_ = false;
    uint64_t lastArrivalQpc_ = 0;
    double uniqueIntervalMs_ = 16.667;
    CadenceMode lastEffMode_ = CadenceMode::AutoDetect;
};

}  // namespace fb
