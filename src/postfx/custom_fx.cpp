#include "postfx/custom_fx.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3dcompiler.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>

using Microsoft::WRL::ComPtr;

namespace fb {

namespace {

std::string Trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string StripComments(const std::string& src) {
    std::string out;
    out.reserve(src.size());
    bool inBlock = false;
    bool inLine = false;
    bool inStr = false;
    for (size_t i = 0; i < src.size(); ++i) {
        const char c = src[i];
        const char next = (i + 1 < src.size()) ? src[i + 1] : '\0';
        if (inBlock) {
            if (c == '*' && next == '/') {
                inBlock = false;
                ++i;
            } else if (c == '\n') {
                out.push_back('\n');
            }
            continue;
        }
        if (inLine) {
            if (c == '\n') {
                inLine = false;
                out.push_back('\n');
            }
            continue;
        }
        if (inStr) {
            out.push_back(c);
            if (c == '\\' && next != '\0') {
                out.push_back(next);
                ++i;
            } else if (c == '"') {
                inStr = false;
            }
            continue;
        }
        if (c == '"') {
            inStr = true;
            out.push_back(c);
            continue;
        }
        if (c == '/' && next == '*') {
            inBlock = true;
            ++i;
            continue;
        }
        if (c == '/' && next == '/') {
            inLine = true;
            ++i;
            continue;
        }
        out.push_back(c);
    }
    return out;
}

void ParseAnnotations(const std::string& ann, FxUniformDesc& u) {
    std::smatch m;
    if (std::regex_search(ann, m, std::regex(R"(ui_label\s*=\s*\"([^\"]*)\")"))) {
        u.label = m[1].str();
    }
    if (std::regex_search(ann, m, std::regex(R"(ui_min\s*=\s*([-+]?[0-9]*\.?[0-9]+))"))) {
        u.minVal = std::strtof(m[1].str().c_str(), nullptr);
    }
    if (std::regex_search(ann, m, std::regex(R"(ui_max\s*=\s*([-+]?[0-9]*\.?[0-9]+))"))) {
        u.maxVal = std::strtof(m[1].str().c_str(), nullptr);
    }
    if (std::regex_search(ann, m, std::regex(R"(ui_step\s*=\s*([-+]?[0-9]*\.?[0-9]+))"))) {
        u.step = std::strtof(m[1].str().c_str(), nullptr);
    }
    if (std::regex_search(ann, m, std::regex(R"(hidden\s*=\s*true)"))) {
        u.hidden = true;
    }
}

std::array<float, 4> ParseDefaultValue(const std::string& valStr, uint32_t count) {
    std::array<float, 4> res{0.0f, 0.0f, 0.0f, 0.0f};
    const std::string s = Trim(valStr);
    if (s == "true") {
        res[0] = 1.0f;
        return res;
    }
    if (s == "false") {
        res[0] = 0.0f;
        return res;
    }
    std::regex numRe(R"([-+]?[0-9]*\.?[0-9]+)");
    auto begin = std::sregex_iterator(s.begin(), s.end(), numRe);
    auto end = std::sregex_iterator();
    uint32_t idx = 0;
    // Skip leading digit inside float2/float3/float4(...)
    const size_t paren = s.find('(');
    if (paren != std::string::npos) {
        const std::string inner = s.substr(paren + 1);
        auto b2 = std::sregex_iterator(inner.begin(), inner.end(), numRe);
        for (auto it = b2; it != end && idx < count; ++it, ++idx) {
            res[idx] = std::strtof(it->str().c_str(), nullptr);
        }
        if (idx == 1 && count > 1) {
            for (uint32_t k = 1; k < count; ++k) res[k] = res[0];
        }
        return res;
    }
    for (auto it = begin; it != end && idx < count; ++it, ++idx) {
        res[idx] = std::strtof(it->str().c_str(), nullptr);
    }
    return res;
}

std::string FindMatchingBraceBlock(const std::string& s, size_t openBracePos, size_t& outEndPos) {
    int depth = 0;
    for (size_t i = openBracePos; i < s.size(); ++i) {
        if (s[i] == '{') ++depth;
        else if (s[i] == '}') {
            --depth;
            if (depth == 0) {
                outEndPos = i + 1;
                return s.substr(openBracePos + 1, i - openBracePos - 1);
            }
        }
    }
    outEndPos = s.size();
    return {};
}

const char* kCompatPrelude = R"HLSL(
#define BUFFER_WIDTH 1920
#define BUFFER_HEIGHT 1080
#define BUFFER_RCP_WIDTH (1.0 / 1920.0)
#define BUFFER_RCP_HEIGHT (1.0 / 1080.0)
#define BUFFER_PIXEL_SIZE float2(BUFFER_RCP_WIDTH, BUFFER_RCP_HEIGHT)
#define BUFFER_SCREEN_SIZE float2(1920.0, 1080.0)

Texture2D<float4> gCustomFxBackBuffer : register(t0);
SamplerState gCustomFxLinear : register(s0);

static const int __RS_BackBuffer = 0;

float3 __RS_LinearToSrgb(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

float3 __RS_SrgbToLinear(float3 c) {
    c = saturate(c);
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    return lerp(lo, hi, step(0.04045, c));
}

float4 __RS_tex2D(int samplerId, float2 uv) {
    float4 lin = gCustomFxBackBuffer.SampleLevel(gCustomFxLinear, uv, 0.0);
    return float4(__RS_LinearToSrgb(lin.rgb), lin.a);
}

float4 __RS_tex2Dlod(int samplerId, float4 uvLod) {
    float4 lin = gCustomFxBackBuffer.SampleLevel(gCustomFxLinear, uvLod.xy, uvLod.w);
    return float4(__RS_LinearToSrgb(lin.rgb), lin.a);
}

float4 __RS_tex2Doffset(int samplerId, float2 uv, int2 off) {
    float4 lin = gCustomFxBackBuffer.SampleLevel(gCustomFxLinear, uv + float2(off) * BUFFER_PIXEL_SIZE, 0.0);
    return float4(__RS_LinearToSrgb(lin.rgb), lin.a);
}
)HLSL";

HMODULE LoadDxcModule() {
    static HMODULE s_dxc = nullptr;
    static bool s_tried = false;
    if (s_tried) return s_dxc;
    s_tried = true;

    const wchar_t* candidates[] = {
        L"dxcompiler.dll",
        L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.26100.0\\x64\\dxcompiler.dll",
    };
    for (const wchar_t* c : candidates) {
        s_dxc = LoadLibraryExW(c, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (s_dxc) return s_dxc;
    }
    return nullptr;
}

}  // namespace

bool ParseCustomFxSource(const std::string& filename, const std::string& source, FxEffectDesc& outEffect, std::string* outError) {
    outEffect = FxEffectDesc{};
    outEffect.filename = filename;
    const size_t dotPos = filename.find_last_of('.');
    outEffect.displayName = (dotPos != std::string::npos) ? filename.substr(0, dotPos) : filename;

    std::string code = StripComments(source);

    // Strip #include "ReShade.fxh" / <ReShade.fxh> and #pragma once
    code = std::regex_replace(code, std::regex(R"(#\s*include\s+[<"]ReShade\.fxh[>"])"), "");
    code = std::regex_replace(code, std::regex(R"(#\s*pragma\s+once)"), "");

    // Extract & remove uniform declarations:
    // uniform <type> <name> [<annotations>] [= <default>];
    std::string cleaned;
    cleaned.reserve(code.size());

    uint32_t floatOffset = 0;
    size_t cursor = 0;
    const std::regex uniStartRe(R"(\buniform\s+(float4|float3|float2|float|int|bool)\s+([A-Za-z_][A-Za-z0-9_]*))");

    while (cursor < code.size()) {
        std::smatch m;
        const std::string tail = code.substr(cursor);
        if (!std::regex_search(tail, m, uniStartRe)) {
            cleaned.append(tail);
            break;
        }

        const size_t matchStart = cursor + static_cast<size_t>(m.position());
        cleaned.append(code.substr(cursor, matchStart - cursor));

        size_t pos = matchStart + static_cast<size_t>(m.length());
        // Find terminating ';' outside <...>
        int angleDepth = 0;
        size_t semiPos = std::string::npos;
        bool inQuotes = false;
        for (size_t i = pos; i < code.size(); ++i) {
            const char c = code[i];
            if (c == '"') inQuotes = !inQuotes;
            else if (!inQuotes) {
                if (c == '<') ++angleDepth;
                else if (c == '>' && angleDepth > 0) --angleDepth;
                else if (c == ';' && angleDepth == 0) {
                    semiPos = i;
                    break;
                }
            }
        }
        if (semiPos == std::string::npos) {
            if (outError) *outError = "Unterminated uniform declaration in " + filename;
            return false;
        }

        const std::string rest = code.substr(pos, semiPos - pos);
        const std::string typeStr = m[1].str();
        const std::string nameStr = m[2].str();

        FxUniformDesc u{};
        u.name = nameStr;
        u.label = nameStr;
        if (typeStr == "float") { u.type = FxUniformType::Float; u.countFloats = 1; }
        else if (typeStr == "int") { u.type = FxUniformType::Int; u.countFloats = 1; }
        else if (typeStr == "bool") { u.type = FxUniformType::Bool; u.countFloats = 1; }
        else if (typeStr == "float2") { u.type = FxUniformType::Float2; u.countFloats = 2; }
        else if (typeStr == "float3") { u.type = FxUniformType::Float3; u.countFloats = 3; }
        else if (typeStr == "float4") { u.type = FxUniformType::Float4; u.countFloats = 4; }

        // Split annotations <...> and default = ...
        const size_t lt = rest.find('<');
        std::string afterAnn = rest;
        if (lt != std::string::npos) {
            int d = 0;
            bool iq = false;
            size_t gt = std::string::npos;
            for (size_t i = lt; i < rest.size(); ++i) {
                if (rest[i] == '"') iq = !iq;
                else if (!iq) {
                    if (rest[i] == '<') ++d;
                    else if (rest[i] == '>') {
                        --d;
                        if (d == 0) { gt = i; break; }
                    }
                }
            }
            if (gt != std::string::npos) {
                ParseAnnotations(rest.substr(lt + 1, gt - lt - 1), u);
                afterAnn = rest.substr(gt + 1);
            }
        }

        const size_t eq = afterAnn.find('=');
        if (eq != std::string::npos) {
            u.defaultVal = ParseDefaultValue(afterAnn.substr(eq + 1), u.countFloats);
            u.currentVal = u.defaultVal;
        }

        // HLSL cbuffer 16-byte packing rule
        if ((floatOffset % 4u) + u.countFloats > 4u) {
            floatOffset = (floatOffset + 3u) & ~3u;
        }
        u.offsetFloats = floatOffset;
        floatOffset += u.countFloats;

        // Ignore built-in frame/timer uniforms if declared without UI
        if (nameStr != "Timer" && nameStr != "FrameTime" && nameStr != "FrameCount") {
            outEffect.uniforms.push_back(std::move(u));
        }

        cursor = semiPos + 1;
    }

    outEffect.cbFloatCount = (floatOffset + 3u) & ~3u;
    if (outEffect.cbFloatCount == 0) outEffect.cbFloatCount = 4;

    // Extract & remove technique { pass { PixelShader = ...; } } blocks
    std::string hlslBody;
    hlslBody.reserve(cleaned.size());
    cursor = 0;
    const std::regex techRe(R"(\btechnique\s+([A-Za-z_][A-Za-z0-9_]*)[^{]*\{)");

    while (cursor < cleaned.size()) {
        std::smatch tm;
        const std::string tail = cleaned.substr(cursor);
        if (!std::regex_search(tail, tm, techRe)) {
            hlslBody.append(tail);
            break;
        }
        const size_t techStart = cursor + static_cast<size_t>(tm.position());
        hlslBody.append(cleaned.substr(cursor, techStart - cursor));

        const size_t openBrace = techStart + static_cast<size_t>(tm.length()) - 1;
        size_t blockEnd = cleaned.size();
        const std::string techBody = FindMatchingBraceBlock(cleaned, openBrace, blockEnd);

        // Find pass blocks inside techBody
        size_t pCur = 0;
        const std::regex passRe(R"(\bpass\b[^{]*\{)");
        while (pCur < techBody.size()) {
            std::smatch pm;
            const std::string pTail = techBody.substr(pCur);
            if (!std::regex_search(pTail, pm, passRe)) {
                break;
            }
            const size_t pOpen = pCur + static_cast<size_t>(pm.position()) + static_cast<size_t>(pm.length()) - 1;
            size_t pEnd = techBody.size();
            const std::string passBody = FindMatchingBraceBlock(techBody, pOpen, pEnd);
            std::smatch psM;
            if (std::regex_search(passBody, psM, std::regex(R"(\bPixelShader\s*=\s*([A-Za-z_][A-Za-z0-9_]*)\s*;)"))) {
                FxPassDesc pd{};
                pd.name = "Pass" + std::to_string(outEffect.passes.size());
                pd.pixelShaderEntry = psM[1].str();
                pd.wrapperEntry = "__RS_PSMain_" + std::to_string(outEffect.passes.size());
                outEffect.passes.push_back(std::move(pd));
            }
            pCur = pEnd;
        }

        cursor = blockEnd;
    }

    if (outEffect.passes.empty()) {
        if (outError) *outError = "No technique/pass with PixelShader found in " + filename;
        return false;
    }

    // Rewrite DXC-only namespace syntax and built-in tex2D* names for SM 5.0 (FXC) compatibility
    hlslBody = std::regex_replace(hlslBody, std::regex(R"(\b(?:ReShade|FrameBridge)\s*::\s*BackBuffer\b)"), "__RS_BackBuffer");
    hlslBody = std::regex_replace(hlslBody, std::regex(R"(\btex2Doffset\s*\()"), "__RS_tex2Doffset(");
    hlslBody = std::regex_replace(hlslBody, std::regex(R"(\btex2Dlod\s*\()"), "__RS_tex2Dlod(");
    hlslBody = std::regex_replace(hlslBody, std::regex(R"(\btex2D\s*\()"), "__RS_tex2D(");

    // Build translated HLSL
    std::ostringstream oss;
    oss << kCompatPrelude << "\n";
    oss << "cbuffer CustomFxUniforms : register(b0) {\n";
    uint32_t curFloat = 0;
    int padIdx = 0;
    for (const auto& u : outEffect.uniforms) {
        while (curFloat < u.offsetFloats) {
            oss << "    float __pad_" << padIdx++ << ";\n";
            ++curFloat;
        }
        const char* hlslT = "float";
        if (u.type == FxUniformType::Int) hlslT = "int";
        else if (u.type == FxUniformType::Bool) hlslT = "uint";
        else if (u.type == FxUniformType::Float2) hlslT = "float2";
        else if (u.type == FxUniformType::Float3) hlslT = "float3";
        else if (u.type == FxUniformType::Float4) hlslT = "float4";
        oss << "    " << hlslT << " " << u.name << ";\n";
        curFloat += u.countFloats;
    }
    while (curFloat < outEffect.cbFloatCount) {
        oss << "    float __pad_" << padIdx++ << ";\n";
        ++curFloat;
    }
    oss << "};\n\n";
    oss << hlslBody << "\n\n";

    for (const auto& p : outEffect.passes) {
        oss << "float4 " << p.wrapperEntry << "(float4 vpos : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target {\n";
        oss << "    float3 srgb = " << p.pixelShaderEntry << "(vpos, texcoord).rgb;\n";
        oss << "    return float4(__RS_SrgbToLinear(saturate(srgb)), 1.0);\n";
        oss << "}\n\n";
    }

    outEffect.translatedHlsl = oss.str();
    return true;
}

bool ParseCustomFxFile(const std::wstring& path, FxEffectDesc& outEffect, std::string* outError) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        if (outError) *outError = "Failed to open .fx file";
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string filename = std::filesystem::path(path).filename().string();
    if (!ParseCustomFxSource(filename, ss.str(), outEffect, outError)) {
        return false;
    }
    outEffect.sourcePath = path;
    return true;
}

std::vector<FxEffectDesc> DiscoverCustomFxEffects(const std::wstring& dir) {
    std::vector<FxEffectDesc> result;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) {
        return result;
    }

    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_regular_file() && entry.path().extension() == L".fx") {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());

    for (const auto& p : files) {
        FxEffectDesc desc{};
        std::string err;
        if (ParseCustomFxFile(p.wstring(), desc, &err)) {
            result.push_back(std::move(desc));
        } else {
            desc.filename = p.filename().string();
            desc.displayName = p.stem().string();
            desc.sourcePath = p.wstring();
            desc.compileError = err;
            result.push_back(std::move(desc));
        }
    }
    return result;
}

bool CompileCustomFxPass(
    const FxEffectDesc& effect,
    size_t passIndex,
    std::vector<uint8_t>& outBytecode,
    std::string* outError,
    bool* outIsDxbc,
    bool forceFxc) {
    if (outIsDxbc) *outIsDxbc = false;
    if (passIndex >= effect.passes.size()) {
        if (outError) *outError = "Invalid pass index";
        return false;
    }
    const auto& pass = effect.passes[passIndex];

    // Primary: dxcompiler.dll (SM 6.0 DXIL)
    if (!forceFxc) {
        if (HMODULE dxcMod = LoadDxcModule()) {
            using DxcCreateInstanceFn = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
            auto createInst = reinterpret_cast<DxcCreateInstanceFn>(GetProcAddress(dxcMod, "DxcCreateInstance"));
            if (createInst) {
                ComPtr<IDxcUtils> utils;
                ComPtr<IDxcCompiler3> compiler;
                if (SUCCEEDED(createInst(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) &&
                    SUCCEEDED(createInst(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) {
                    DxcBuffer srcBuf{};
                    srcBuf.Ptr = effect.translatedHlsl.data();
                    srcBuf.Size = effect.translatedHlsl.size();
                    srcBuf.Encoding = DXC_CP_UTF8;

                    std::wstring wEntry(pass.wrapperEntry.begin(), pass.wrapperEntry.end());
                    std::wstring wName(effect.filename.begin(), effect.filename.end());
                    const wchar_t* args[] = {
                        wName.c_str(),
                        L"-E", wEntry.c_str(),
                        L"-T", L"ps_6_0",
                        L"-O3",
                    };

                    ComPtr<IDxcResult> res;
                    if (SUCCEEDED(compiler->Compile(&srcBuf, args, _countof(args), nullptr, IID_PPV_ARGS(&res))) && res) {
                        HRESULT status = E_FAIL;
                        res->GetStatus(&status);
                        if (SUCCEEDED(status)) {
                            ComPtr<IDxcBlob> obj;
                            if (SUCCEEDED(res->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&obj), nullptr)) && obj && obj->GetBufferSize() > 0) {
                                const uint8_t* ptr = static_cast<const uint8_t*>(obj->GetBufferPointer());
                                outBytecode.assign(ptr, ptr + obj->GetBufferSize());
                                if (outIsDxbc) *outIsDxbc = false;
                                return true;
                            }
                        } else {
                            ComPtr<IDxcBlobUtf8> errBlob;
                            if (SUCCEEDED(res->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errBlob), nullptr)) && errBlob && errBlob->GetStringLength() > 0) {
                                if (outError) *outError = errBlob->GetStringPointer();
                                return false;
                            }
                        }
                    }
                }
            }
        }
    }

    // Fallback: D3DCompile (d3dcompiler_47.dll SM 5.0 DXBC)
    ComPtr<ID3DBlob> codeBlob;
    ComPtr<ID3DBlob> errBlob;
    HRESULT hr = D3DCompile(
        effect.translatedHlsl.data(),
        effect.translatedHlsl.size(),
        effect.filename.c_str(),
        nullptr,
        nullptr,
        pass.wrapperEntry.c_str(),
        "ps_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &codeBlob,
        &errBlob);

    if (FAILED(hr) || !codeBlob) {
        if (outError) {
            *outError = (errBlob && errBlob->GetBufferSize() > 0)
                ? std::string(static_cast<const char*>(errBlob->GetBufferPointer()), errBlob->GetBufferSize())
                : "D3DCompile failed";
        }
        return false;
    }

    const uint8_t* ptr = static_cast<const uint8_t*>(codeBlob->GetBufferPointer());
    outBytecode.assign(ptr, ptr + codeBlob->GetBufferSize());
    if (outIsDxbc) *outIsDxbc = true;
    return true;
}

bool CompileFullscreenQuadVsDxbc(std::vector<uint8_t>& outBytecode, std::string* outError) {
    static constexpr char kQuadVsHlsl[] = R"HLSL(
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.uv = uv;
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return o;
}
)HLSL";

    ComPtr<ID3DBlob> codeBlob;
    ComPtr<ID3DBlob> errBlob;
    HRESULT hr = D3DCompile(
        kQuadVsHlsl,
        sizeof(kQuadVsHlsl) - 1,
        "custom_fx_quad_vs.hlsl",
        nullptr,
        nullptr,
        "VSMain",
        "vs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &codeBlob,
        &errBlob);

    if (FAILED(hr) || !codeBlob) {
        if (outError) {
            *outError = (errBlob && errBlob->GetBufferSize() > 0)
                ? std::string(static_cast<const char*>(errBlob->GetBufferPointer()), errBlob->GetBufferSize())
                : "D3DCompile VS failed";
        }
        return false;
    }

    const uint8_t* ptr = static_cast<const uint8_t*>(codeBlob->GetBufferPointer());
    outBytecode.assign(ptr, ptr + codeBlob->GetBufferSize());
    return true;
}

}  // namespace fb
