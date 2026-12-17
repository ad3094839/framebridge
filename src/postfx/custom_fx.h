#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace fb {

enum class FxUniformType : uint8_t {
    Float = 0,
    Int = 1,
    Bool = 2,
    Float2 = 3,
    Float3 = 4,
    Float4 = 5,
};

struct FxUniformDesc {
    std::string name;
    std::string label;
    FxUniformType type = FxUniformType::Float;
    float minVal = 0.0f;
    float maxVal = 1.0f;
    float step = 0.01f;
    bool hidden = false;
    std::array<float, 4> defaultVal{0.0f, 0.0f, 0.0f, 0.0f};
    std::array<float, 4> currentVal{0.0f, 0.0f, 0.0f, 0.0f};
    uint32_t offsetFloats = 0;
    uint32_t countFloats = 1;
};

struct FxPassDesc {
    std::string name;
    std::string pixelShaderEntry;
    std::string wrapperEntry;
};

struct FxEffectDesc {
    std::string filename;     // e.g. "Clarity.fx"
    std::string displayName;  // e.g. "Clarity"
    std::wstring sourcePath;
    std::string translatedHlsl;
    std::vector<FxUniformDesc> uniforms;
    std::vector<FxPassDesc> passes;
    uint32_t cbFloatCount = 0;  // padded to multiple of 4 floats
    bool enabled = false;
    std::string compileError;
};

bool ParseCustomFxSource(const std::string& filename, const std::string& source, FxEffectDesc& outEffect, std::string* outError = nullptr);
bool ParseCustomFxFile(const std::wstring& path, FxEffectDesc& outEffect, std::string* outError = nullptr);

std::vector<FxEffectDesc> DiscoverCustomFxEffects(const std::wstring& dir);

bool CompileCustomFxPass(
    const FxEffectDesc& effect,
    size_t passIndex,
    std::vector<uint8_t>& outBytecode,
    std::string* outError = nullptr,
    bool* outIsDxbc = nullptr,
    bool forceFxc = false);

/// Compiles the fullscreen-triangle vertex shader as SM 5.0 DXBC for pairing with FXC pixel shaders.
bool CompileFullscreenQuadVsDxbc(std::vector<uint8_t>& outBytecode, std::string* outError = nullptr);

}  // namespace fb
