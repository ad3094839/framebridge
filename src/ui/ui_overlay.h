#pragma once

#include "audio/wasapi_passthrough.h"
#include "cadence/cadence_engine.h"
#include "capture/mf_capture.h"
#include "config/audio_settings.h"
#include "postfx/custom_fx.h"
#include "render/d3d12_context.h"
#include "ui/icon_atlas.h"

#include <string>
#include <vector>

struct ImFont;

namespace fb {

struct OverlayActions {
    bool refreshDevices = false;
    bool restartCapture = false;
    bool cadenceChanged = false;
    bool settingsChanged = false;
    bool rawPassthroughToggled = false;
    bool audioChanged = false;
    bool audioRestart = false;
    bool reloadCustomFx = false;
    bool saveProfile = false;
    bool loadProfile = false;
    bool deleteProfile = false;
    std::string profileTargetName;
    bool requestExit = false;
};

class UIOverlay {
public:
    UIOverlay() = default;

    /// Loads crisp static Windows 11 Fluent fonts (Segoe UI, Segoe UI Semibold, Cascadia Mono).
    void LoadFonts();

    void ToggleOverlay() { overlayOpen_ = !overlayOpen_; if (overlayOpen_) NotifyMouseActivity(); }
    void SetOverlayOpen(bool open) { overlayOpen_ = open; if (open) NotifyMouseActivity(); }
    bool IsOverlayOpen() const { return overlayOpen_; }
    void NotifyMouseActivity() { mouseIdleSec_ = 0.0f; }

    /// Returns true if any UI element (command dock, open/pinned widget, or raw badge) is visible this frame.
    bool HasVisibleElements(bool rawPassthrough = false) const;

    OverlayActions Draw(
        float dtSec,
        uint32_t dispW,
        uint32_t dispH,
        uint64_t acrylicBlurTexId,
        uint64_t iconAtlasTexId,
        const std::vector<CaptureDeviceInfo>& devices,
        int& selectedDeviceIdx,
        int& selectedModeIdx,
        const std::vector<AudioEndpointInfo>& audioInputs,
        const std::vector<AudioEndpointInfo>& audioOutputs,
        CadenceConfig& cadenceCfg,
        RenderSettings& renderSettings,
        AudioSettings& audioSettings,
        std::vector<FxEffectDesc>& reshadeEffects,
        const std::vector<std::string>& savedProfiles,
        int& selectedProfileIdx,
        const CaptureTelemetry& capTel,
        const RenderTelemetry& renTel,
        const AudioTelemetry& audioTel,
        const std::string& statusBanner);

private:
    enum class OverlayTab : uint8_t {
        Capture = 0,
        Cadence = 1,
        Picture = 2,
        Stats = 3,
        About = 4
    };

    void ApplyFluentTheme();

    void DrawCommandDock(
        uint32_t dispW, uint32_t dispH,
        uint64_t acrylicBlurTexId,
        uint64_t iconAtlasTexId,
        RenderSettings& renderSettings,
        AudioSettings& audioSettings,
        const CaptureTelemetry& capTel,
        const RenderTelemetry& renTel,
        OverlayActions& actions);

    void DrawCaptureWidget(
        float posX, float posY, float width, float height,
        uint32_t dispW, uint32_t dispH,
        uint64_t acrylicBlurTexId, uint64_t iconAtlasTexId,
        const std::vector<CaptureDeviceInfo>& devices,
        int& selectedDeviceIdx, int& selectedModeIdx,
        const std::vector<AudioEndpointInfo>& audioInputs,
        const std::vector<AudioEndpointInfo>& audioOutputs,
        RenderSettings& renderSettings,
        AudioSettings& audioSettings,
        const std::vector<std::string>& savedProfiles,
        int& selectedProfileIdx,
        const CaptureTelemetry& capTel,
        const AudioTelemetry& audioTel,
        const std::string& statusBanner,
        OverlayActions& actions);

    void DrawCadenceWidget(
        float posX, float posY, float width, float height,
        uint32_t dispW, uint32_t dispH,
        uint64_t acrylicBlurTexId, uint64_t iconAtlasTexId,
        CadenceConfig& cadenceCfg,
        RenderSettings& renderSettings,
        const CaptureTelemetry& capTel,
        const RenderTelemetry& renTel,
        OverlayActions& actions);

    void DrawPictureWidget(
        float posX, float posY, float width, float height,
        uint32_t dispW, uint32_t dispH,
        uint64_t acrylicBlurTexId, uint64_t iconAtlasTexId,
        RenderSettings& renderSettings,
        std::vector<FxEffectDesc>& reshadeEffects,
        const RenderTelemetry& renTel,
        OverlayActions& actions);

    void DrawTelemetryWidget(
        float posX, float posY, float width, float height,
        uint32_t dispW, uint32_t dispH,
        uint64_t acrylicBlurTexId, uint64_t iconAtlasTexId,
        const CaptureTelemetry& capTel,
        const RenderTelemetry& renTel,
        const AudioTelemetry& audioTel);

    void DrawAboutWidget(
        float posX, float posY, float width, float height,
        uint32_t dispW, uint32_t dispH,
        uint64_t acrylicBlurTexId, uint64_t iconAtlasTexId,
        const RenderTelemetry& renTel,
        const AudioTelemetry& audioTel);

    OverlayTab activeTab_ = OverlayTab::Capture;
    bool overlayOpen_ = true;
    float mouseIdleSec_ = 0.0f;
    float commandBarAlpha_ = 1.0f;
    bool themeApplied_ = false;

    ImFont* fontBody_ = nullptr;
    ImFont* fontTitle_ = nullptr;
    ImFont* fontSmall_ = nullptr;
    ImFont* fontMono_ = nullptr;
    ImFont* fontHeroMono_ = nullptr;
    char profileNameBuf_[64]{};
};

}  // namespace fb
