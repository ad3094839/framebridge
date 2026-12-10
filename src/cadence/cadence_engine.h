#pragma once

#include <array>
#include <cstdint>

namespace fb {

enum class CadenceMode : uint8_t {
    Fps60 = 0,       // 1:1 bypasses duplicate gate
    Fps30Locked = 1, // 2:1 locked with phase-lock watchdog
    AdaptiveOdd = 2, // 40 / 45 FPS & uncapped adaptive MAD gate
    AutoDetect = 3   // Sliding 30-frame window switching between 30 / Adaptive / 60
};

struct CadenceConfig {
    CadenceMode mode = CadenceMode::AutoDetect;
    double madThreshold = 0.08;   // 0..255 luma MAD threshold (~2.5x measured R2 noise floor)
    bool enablePacer = false;     // Optional target-interval pacer for 40/45 FPS
    double pacerTargetMs = 25.0;  // 25.0 ms (40 FPS) or 22.22 ms (45 FPS)
};

struct CadenceDecision {
    bool acceptFrame = true;
    double lastMad = 0.0;
    double estimatedUniqueFps = 60.0;
    bool phaseShifted = false;
    CadenceMode effectiveMode = CadenceMode::Fps60;
};

class CadenceEngine {
public:
    void Reset();
    void SetConfig(const CadenceConfig& cfg);
    const CadenceConfig& Config() const { return config_; }

    /// Evaluates an incoming capture frame given its luma MAD against the previous kept/capture frame.
    /// Note: For 30 FPS phase-lock watchdog, pass `madAgainstLastAccepted` (or pass `madAgainstPrevCapture`
    /// and let CadenceEngine handle first-frame initialization).
    /// Specifically:
    /// - `madVsLastCapture`: MAD between current incoming frame and immediately preceding incoming frame.
    /// - `madVsLastAccepted`: MAD between current incoming frame and the last ACCEPTED unique frame.
    CadenceDecision Evaluate(double madVsLastCapture, double madVsLastAccepted);

    uint64_t TotalFrames() const { return totalFrames_; }
    uint64_t AcceptedFrames() const { return acceptedFrames_; }
    uint64_t DroppedFrames() const { return totalFrames_ - acceptedFrames_; }
    uint64_t PhaseShifts() const { return phaseShifts_; }

private:
    CadenceConfig config_{};
    uint64_t totalFrames_ = 0;
    uint64_t acceptedFrames_ = 0;
    uint64_t phaseShifts_ = 0;

    // 30 FPS locked phase (0 or 1): accepts frames where (totalFrames_ % 2) == phase_
    uint8_t phase_ = 0;
    bool hasAcceptedOnce_ = false;

    // Auto-detect sliding 30-frame window tracking unique frames (madVsLastCapture >= threshold)
    static constexpr size_t kWindowSize = 30;
    std::array<uint8_t, kWindowSize> uniqueWindow_{};
    size_t windowPos_ = 0;
    size_t windowCount_ = 0;
    CadenceMode autoEffectiveMode_ = CadenceMode::Fps60;
};

}  // namespace fb
