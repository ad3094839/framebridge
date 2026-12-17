#pragma once

#include "cadence/cadence_engine.h"
#include "config/audio_settings.h"
#include "config/render_settings.h"

#include <map>
#include <string>

namespace fb {

struct AppConfig {
    CadenceConfig cadence{};
    RenderSettings render{};
    AudioSettings audio{};
    std::string captureDeviceLink;
    std::map<std::string, bool> fxEnabled;
    std::map<std::string, float> fxUniforms;
};

bool SaveAppConfig(const std::wstring& path, const AppConfig& cfg);
bool LoadAppConfig(const std::wstring& path, AppConfig& cfg);

}  // namespace fb
