#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace fb {

enum class IconId : uint32_t {
    AppLogo = 0,
    Capture = 1,
    Cadence = 2,
    Picture = 3,
    Shaders = 4,
    Telemetry = 5,
    Pin = 6,
    PinFilled = 7,
    Close = 8,
    ChevronRight = 9,
    Power = 10,
    Refresh = 11,
    Display = 12,
    Sparkle = 13,
    Audio = 14,
    Count = 15
};

struct IconAtlasPixels {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t iconSize = 64;
    std::vector<uint8_t> rgba;  // width * height * 4 bytes (R8G8B8A8_UNORM)
};

/// Rasterizes all Fluent SVG icons from `iconDir` via Windows Direct2D 1.3 + WIC.
bool BuildIconAtlasFromSvgDir(const std::wstring& iconDir, IconAtlasPixels& outAtlas, std::string* outError = nullptr);

inline void GetIconAtlasUv(IconId id, float& u0, float& v0, float& u1, float& v1) {
    constexpr float count = static_cast<float>(static_cast<uint32_t>(IconId::Count));
    const float idx = static_cast<float>(static_cast<uint32_t>(id));
    // Half-texel inset avoids adjacent icon bleeding
    const float pad = 0.5f / (count * 64.0f);
    u0 = (idx / count) + pad;
    u1 = ((idx + 1.0f) / count) - pad;
    v0 = 0.0f + 0.5f / 64.0f;
    v1 = 1.0f - 0.5f / 64.0f;
}

}  // namespace fb
