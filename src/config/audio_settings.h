#pragma once

#include <string>

namespace fb {

struct AudioSettings {
    bool enabled = false;
    bool muted = false;
    float volume = 0.85f;
    std::string inputDeviceId;
    std::string outputDeviceId;
    bool autoLipSync = true;
    float manualDelayMs = 0.0f;
};

}  // namespace fb
