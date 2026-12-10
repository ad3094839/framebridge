#pragma once

#include <cstdint>

namespace fb {

enum class PresentSyncMode : uint8_t {
    TearFreeVrr = 0,   // Present(0, 0) - clean FreeSync / VRR without tearing
    AllowTearing = 1,  // Present(0, DXGI_PRESENT_ALLOW_TEARING) - lowest latency
    VSync = 2          // Present(1, 0) - strict VSync
};

enum class AspectRatioMode : uint8_t {
    Fit16x9 = 0,       // Centered 2560x1440 (16:9) with black pillarboxes on 3440x1440
    Fill21x9 = 1,      // Full 3440x1440 fill (cropped top/bottom)
    Native1x1 = 2      // Unscaled 1920x1080 centered
};

enum class FrameGenMode : uint8_t {
    Off = 0,
    InApp2x = 1,       // 30 -> 60 FPS or 60 -> 120 FPS
    InApp3x = 2,       // 30 -> 90 FPS
    InApp4x = 3        // 30 -> 120 FPS
};

enum class FrameGenBackend : uint8_t {
    HlslFlowV2 = 0,    // Native 5-level 960x540 PatchMatch + bilateral optical flow
    DirectMlNeural = 1 // DirectML 1.15 FP16 RIFE neural FG (auto-falls back to HLSL Flow v2)
};

enum class UpscaleMode : uint8_t {
    Bilinear = 0,
    EdgeAdaptive = 1,  // 12-tap directional edge-adaptive reconstruction
    TemporalSR = 2     // Shared-Flow 2D Temporal Super-Resolution (1080p -> 1440p)
};

enum class MotionDebugView : uint8_t {
    Off = 0,
    FlowVectors = 1,
    DisocclusionMask = 2,
    HudMask = 3
};

struct RenderSettings {
    bool rawPassthrough = false;    // Master bypass switch (F2): skips PostFX, ReShade, TSR, CAS, and FG
    bool limitedRange = true;       // BT.709 Limited (16-235) vs Full (0-255)
    bool testPattern = false;       // Synthetic panning pattern (works without HDMI input)
    bool enableCas = true;          // Contrast Adaptive Sharpening
    float casSharpness = 0.65f;     // 0.0 .. 1.0
    bool upscaleTo1440p = true;     // Kept in sync with aspectMode
    AspectRatioMode aspectMode = AspectRatioMode::Fit16x9;
    bool edgeAdaptiveUpscale = true;// Legacy flag kept in sync with upscaleMode
    UpscaleMode upscaleMode = UpscaleMode::TemporalSR;
    float tsrStability = 0.85f;     // 0.50 .. 0.95 temporal history blend weight
    bool showBaseFpsBadge = true;   // Compact Base FPS pill (or Telemetry widget)

    PresentSyncMode syncMode = PresentSyncMode::TearFreeVrr;

    // In-App 2D Frame Generation + Shared Optical Flow
    FrameGenMode frameGenMode = FrameGenMode::Off;
    FrameGenBackend fgBackend = FrameGenBackend::HlslFlowV2;
    float fgSceneCutThreshold = 28.0f;  // 8.0 .. 60.0 luma MAD scene-cut gate
    bool fgHudMask = true;              // Auto Static-HUD preservation
    float fgDisocclusionBias = 1.0f;    // 0.25 .. 2.50 disocclusion tolerance
    MotionDebugView motionDebugView = MotionDebugView::Off;  // Runtime-only debug view

    // 1080p Post-Processing (Deband + Black-Level Lift/Gain + Color Grading)
    bool enablePostFx = true;
    bool enableDeband = true;
    float debandThreshold = 0.012f;
    float lift = 0.0f;
    float gain = 1.0f;
    float gamma = 1.0f;
    float contrast = 1.0f;
    float vibrance = 0.0f;
    float saturation = 1.0f;
};

}  // namespace fb
