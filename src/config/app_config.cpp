#include "config/app_config.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <string>

namespace fb {

namespace {

std::string Trim(const std::string& s) {
    const size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

bool ParseBool(const std::string& v, bool fallback) {
    if (v == "1" || v == "true" || v == "TRUE") return true;
    if (v == "0" || v == "false" || v == "FALSE") return false;
    return fallback;
}

}  // namespace

bool SaveAppConfig(const std::wstring& path, const AppConfig& cfg) {
    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }

    out << "# FrameBridge configuration\n";
    out << "cadence.mode=" << static_cast<int>(cfg.cadence.mode) << "\n";
    out << "cadence.madThreshold=" << cfg.cadence.madThreshold << "\n";
    out << "cadence.enablePacer=" << (cfg.cadence.enablePacer ? 1 : 0) << "\n";
    out << "cadence.pacerTargetMs=" << cfg.cadence.pacerTargetMs << "\n";

    out << "render.limitedRange=" << (cfg.render.limitedRange ? 1 : 0) << "\n";
    out << "render.enableCas=" << (cfg.render.enableCas ? 1 : 0) << "\n";
    out << "render.casSharpness=" << cfg.render.casSharpness << "\n";
    out << "render.upscaleTo1440p=" << (cfg.render.upscaleTo1440p ? 1 : 0) << "\n";
    out << "render.aspectMode=" << static_cast<int>(cfg.render.aspectMode) << "\n";
    out << "render.edgeAdaptiveUpscale=" << (cfg.render.edgeAdaptiveUpscale ? 1 : 0) << "\n";
    out << "render.upscaleMode=" << static_cast<int>(cfg.render.upscaleMode) << "\n";
    out << "render.tsrStability=" << cfg.render.tsrStability << "\n";
    out << "render.showBaseFpsBadge=" << (cfg.render.showBaseFpsBadge ? 1 : 0) << "\n";
    out << "render.syncMode=" << static_cast<int>(cfg.render.syncMode) << "\n";
    out << "render.frameGenMode=" << static_cast<int>(cfg.render.frameGenMode) << "\n";
    out << "render.fgBackend=" << static_cast<int>(cfg.render.fgBackend) << "\n";
    out << "render.fgSceneCutThreshold=" << cfg.render.fgSceneCutThreshold << "\n";
    out << "render.fgHudMask=" << (cfg.render.fgHudMask ? 1 : 0) << "\n";
    out << "render.fgDisocclusionBias=" << cfg.render.fgDisocclusionBias << "\n";
    out << "render.enablePostFx=" << (cfg.render.enablePostFx ? 1 : 0) << "\n";
    out << "render.enableDeband=" << (cfg.render.enableDeband ? 1 : 0) << "\n";
    out << "render.debandThreshold=" << cfg.render.debandThreshold << "\n";
    out << "render.lift=" << cfg.render.lift << "\n";
    out << "render.gain=" << cfg.render.gain << "\n";
    out << "render.gamma=" << cfg.render.gamma << "\n";
    out << "render.contrast=" << cfg.render.contrast << "\n";
    out << "render.vibrance=" << cfg.render.vibrance << "\n";
    out << "render.saturation=" << cfg.render.saturation << "\n";

    out << "audio.enabled=" << (cfg.audio.enabled ? 1 : 0) << "\n";
    out << "audio.muted=" << (cfg.audio.muted ? 1 : 0) << "\n";
    out << "audio.volume=" << cfg.audio.volume << "\n";
    out << "audio.inputDeviceId=" << cfg.audio.inputDeviceId << "\n";
    out << "audio.outputDeviceId=" << cfg.audio.outputDeviceId << "\n";
    out << "audio.autoLipSync=" << (cfg.audio.autoLipSync ? 1 : 0) << "\n";
    out << "audio.manualDelayMs=" << cfg.audio.manualDelayMs << "\n";
    out << "capture.deviceLink=" << cfg.captureDeviceLink << "\n";

    for (const auto& [name, enabled] : cfg.fxEnabled) {
        out << "fx.enabled." << name << "=" << (enabled ? 1 : 0) << "\n";
    }
    for (const auto& [key, val] : cfg.fxUniforms) {
        out << "fx.uniform." << key << "=" << val << "\n";
    }

    return static_cast<bool>(out);
}

bool LoadAppConfig(const std::wstring& path, AppConfig& cfg) {
    std::ifstream in(path);
    if (!in.is_open()) {
        return false;
    }

    bool sawUpscaleMode = false;
    bool sawLegacyEdgeAdaptive = false;
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') {
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string k = Trim(line.substr(0, eq));
        const std::string v = Trim(line.substr(eq + 1));

        if (k == "cadence.mode") {
            const int m = std::clamp(std::atoi(v.c_str()), 0, 3);
            cfg.cadence.mode = static_cast<CadenceMode>(m);
        } else if (k == "cadence.madThreshold") {
            cfg.cadence.madThreshold = std::clamp(std::atof(v.c_str()), 0.01, 5.0);
        } else if (k == "cadence.enablePacer") {
            cfg.cadence.enablePacer = ParseBool(v, cfg.cadence.enablePacer);
        } else if (k == "cadence.pacerTargetMs") {
            cfg.cadence.pacerTargetMs = std::clamp(std::atof(v.c_str()), 10.0, 50.0);
        } else if (k == "render.limitedRange") {
            cfg.render.limitedRange = ParseBool(v, cfg.render.limitedRange);
        } else if (k == "render.enableCas") {
            cfg.render.enableCas = ParseBool(v, cfg.render.enableCas);
        } else if (k == "render.casSharpness") {
            cfg.render.casSharpness = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.0f, 1.0f);
        } else if (k == "render.upscaleTo1440p") {
            cfg.render.upscaleTo1440p = ParseBool(v, cfg.render.upscaleTo1440p);
        } else if (k == "render.aspectMode") {
            const int am = std::clamp(std::atoi(v.c_str()), 0, 2);
            cfg.render.aspectMode = static_cast<AspectRatioMode>(am);
        } else if (k == "render.edgeAdaptiveUpscale") {
            cfg.render.edgeAdaptiveUpscale = ParseBool(v, cfg.render.edgeAdaptiveUpscale);
            sawLegacyEdgeAdaptive = true;
        } else if (k == "render.upscaleMode") {
            const int um = std::clamp(std::atoi(v.c_str()), 0, 2);
            cfg.render.upscaleMode = static_cast<UpscaleMode>(um);
            cfg.render.edgeAdaptiveUpscale = (cfg.render.upscaleMode != UpscaleMode::Bilinear);
            sawUpscaleMode = true;
        } else if (k == "render.tsrStability") {
            cfg.render.tsrStability = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.50f, 0.95f);
        } else if (k == "render.showBaseFpsBadge") {
            cfg.render.showBaseFpsBadge = ParseBool(v, cfg.render.showBaseFpsBadge);
        } else if (k == "render.syncMode") {
            const int sm = std::clamp(std::atoi(v.c_str()), 0, 2);
            cfg.render.syncMode = static_cast<PresentSyncMode>(sm);
        } else if (k == "render.frameGenMode") {
            const int fgm = std::clamp(std::atoi(v.c_str()), 0, 3);
            cfg.render.frameGenMode = static_cast<FrameGenMode>(fgm);
        } else if (k == "render.fgBackend") {
            const int fgb = std::clamp(std::atoi(v.c_str()), 0, 1);
            cfg.render.fgBackend = static_cast<FrameGenBackend>(fgb);
        } else if (k == "render.fgSceneCutThreshold") {
            cfg.render.fgSceneCutThreshold = std::clamp(static_cast<float>(std::atof(v.c_str())), 8.0f, 60.0f);
        } else if (k == "render.fgHudMask") {
            cfg.render.fgHudMask = ParseBool(v, cfg.render.fgHudMask);
        } else if (k == "render.fgDisocclusionBias") {
            cfg.render.fgDisocclusionBias = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.25f, 2.50f);
        } else if (k == "render.enablePostFx") {
            cfg.render.enablePostFx = ParseBool(v, cfg.render.enablePostFx);
        } else if (k == "render.enableDeband") {
            cfg.render.enableDeband = ParseBool(v, cfg.render.enableDeband);
        } else if (k == "render.debandThreshold") {
            cfg.render.debandThreshold = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.001f, 0.08f);
        } else if (k == "render.lift") {
            cfg.render.lift = std::clamp(static_cast<float>(std::atof(v.c_str())), -0.25f, 0.25f);
        } else if (k == "render.gain") {
            cfg.render.gain = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.5f, 1.5f);
        } else if (k == "render.gamma") {
            cfg.render.gamma = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.5f, 2.0f);
        } else if (k == "render.contrast") {
            cfg.render.contrast = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.5f, 2.0f);
        } else if (k == "render.vibrance") {
            cfg.render.vibrance = std::clamp(static_cast<float>(std::atof(v.c_str())), -1.0f, 1.5f);
        } else if (k == "render.saturation") {
            cfg.render.saturation = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.0f, 2.0f);
        } else if (k == "audio.enabled") {
            cfg.audio.enabled = ParseBool(v, cfg.audio.enabled);
        } else if (k == "audio.muted") {
            cfg.audio.muted = ParseBool(v, cfg.audio.muted);
        } else if (k == "audio.volume") {
            cfg.audio.volume = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.0f, 1.0f);
        } else if (k == "audio.inputDeviceId") {
            cfg.audio.inputDeviceId = v;
        } else if (k == "audio.outputDeviceId") {
            cfg.audio.outputDeviceId = v;
        } else if (k == "audio.autoLipSync") {
            cfg.audio.autoLipSync = ParseBool(v, cfg.audio.autoLipSync);
        } else if (k == "audio.manualDelayMs") {
            cfg.audio.manualDelayMs = std::clamp(static_cast<float>(std::atof(v.c_str())), -50.0f, 200.0f);
        } else if (k == "capture.deviceLink") {
            cfg.captureDeviceLink = v;
        } else if (k.rfind("fx.enabled.", 0) == 0) {
            cfg.fxEnabled[k.substr(11)] = ParseBool(v, false);
        } else if (k.rfind("fx.uniform.", 0) == 0) {
            cfg.fxUniforms[k.substr(11)] = static_cast<float>(std::atof(v.c_str()));
        }
    }
    if (!sawUpscaleMode && sawLegacyEdgeAdaptive) {
        cfg.render.upscaleMode = cfg.render.edgeAdaptiveUpscale
            ? UpscaleMode::EdgeAdaptive
            : UpscaleMode::Bilinear;
    }
    return true;
}

}  // namespace fb
