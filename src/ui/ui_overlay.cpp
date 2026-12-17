#include "ui/ui_overlay.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>

namespace fb {

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

const char* ModeShortLabel(CadenceMode m) {
    switch (m) {
        case CadenceMode::Fps60: return "60 FPS";
        case CadenceMode::Fps30Locked: return "30 Locked";
        case CadenceMode::AdaptiveOdd: return "40/45";
        case CadenceMode::AutoDetect: return "Auto";
    }
    return "Auto";
}

void DrawSvgIcon(uint64_t atlasTexId, IconId id, float size, ImU32 tint = IM_COL32(243, 243, 243, 255)) {
    if (atlasTexId == 0) {
        ImGui::Dummy(ImVec2(size, size));
        return;
    }
    float u0, v0, u1, v1;
    GetIconAtlasUv(id, u0, v0, u1, v1);
    ImGui::Image(static_cast<ImTextureID>(atlasTexId), ImVec2(size, size), ImVec2(u0, v0), ImVec2(u1, v1),
                 ImGui::ColorConvertU32ToFloat4(tint));
}

void DrawSvgIconAt(ImDrawList* dl, uint64_t atlasTexId, IconId id, ImVec2 pos, float size, ImU32 tint) {
    if (atlasTexId == 0) return;
    float u0, v0, u1, v1;
    GetIconAtlasUv(id, u0, v0, u1, v1);
    dl->AddImage(static_cast<ImTextureID>(atlasTexId), pos, ImVec2(pos.x + size, pos.y + size),
                 ImVec2(u0, v0), ImVec2(u1, v1), tint);
}

void DrawAcrylicBackdrop(
    ImDrawList* bg,
    ImVec2 pos,
    ImVec2 size,
    float rounding,
    uint64_t blurTexId,
    uint32_t dispW,
    uint32_t dispH,
    float headerHeight,
    float alphaScale,
    bool focused) {
    const float a = std::clamp(alphaScale, 0.0f, 1.0f);
    if (a <= 0.01f) return;

    // 4-layer Windows 11 soft elevation drop shadow
    struct ShadowLayer { float expand; float offsetY; int alpha; };
    const ShadowLayer shadows[4] = {
        {2.0f,  2.0f,  60},
        {6.0f,  5.0f,  40},
        {12.0f, 9.0f,  22},
        {18.0f, 13.0f, 10},
    };
    for (const auto& s : shadows) {
        const ImVec2 p0(pos.x - s.expand, pos.y - s.expand * 0.5f + s.offsetY);
        const ImVec2 p1(pos.x + size.x + s.expand, pos.y + size.y + s.expand * 0.5f + s.offsetY);
        bg->AddRectFilled(p0, p1, IM_COL32(0, 0, 0, static_cast<int>(s.alpha * a)), rounding + s.expand * 0.5f);
    }

    const ImVec2 p1(pos.x + size.x, pos.y + size.y);

    // Real 1/4-res blurred backdrop texture
    if (blurTexId != 0 && dispW > 0 && dispH > 0) {
        const ImVec2 uv0(std::clamp(pos.x / static_cast<float>(dispW), 0.0f, 1.0f),
                         std::clamp(pos.y / static_cast<float>(dispH), 0.0f, 1.0f));
        const ImVec2 uv1(std::clamp(p1.x / static_cast<float>(dispW), 0.0f, 1.0f),
                         std::clamp(p1.y / static_cast<float>(dispH), 0.0f, 1.0f));
        bg->AddImageRounded(static_cast<ImTextureID>(blurTexId), pos, p1, uv0, uv1,
                            IM_COL32(255, 255, 255, static_cast<int>(225 * a)), rounding);
    }

    // Deep charcoal Fluent Acrylic tint
    bg->AddRectFilled(pos, p1, IM_COL32(20, 22, 27, static_cast<int>(214 * a)), rounding);

    // Optional elevated header band
    if (headerHeight > 0.0f) {
        bg->AddRectFilled(pos, ImVec2(p1.x, pos.y + headerHeight),
                          IM_COL32(31, 34, 41, static_cast<int>(224 * a)),
                          rounding, ImDrawFlags_RoundCornersTop);
        bg->AddLine(ImVec2(pos.x + 1.0f, pos.y + headerHeight),
                    ImVec2(p1.x - 1.0f, pos.y + headerHeight),
                    IM_COL32(255, 255, 255, static_cast<int>(20 * a)), 1.0f);
    }

    // 1px Fluent inner-glow border
    const int borderAlpha = static_cast<int>((focused ? 44 : 24) * a);
    bg->AddRect(pos, p1, IM_COL32(255, 255, 255, borderAlpha), rounding, 0, 1.0f);
}

bool FluentPillToggle(const char* label, bool* v, ImFont* smallFont = nullptr, const char* subtitle = nullptr) {
    ImGui::PushID(label);
    ImGui::BeginGroup();

    const float avail = ImGui::GetContentRegionAvail().x;
    const float switchW = 44.0f;
    const float switchH = 22.0f;
    const float rowH = subtitle ? 38.0f : 28.0f;

    ImVec2 p = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton("##pill_row", ImVec2(avail, rowH));
    const bool hovered = ImGui::IsItemHovered();
    if (clicked) {
        *v = !*v;
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (hovered) {
        dl->AddRectFilled(ImVec2(p.x - 4.0f, p.y - 1.0f),
                          ImVec2(p.x + avail + 4.0f, p.y + rowH + 1.0f),
                          IM_COL32(255, 255, 255, 12), 6.0f);
    }

    const float textY = subtitle ? (p.y + 1.0f) : (p.y + (rowH - ImGui::GetFontSize()) * 0.5f);
    dl->AddText(ImVec2(p.x, textY), IM_COL32(242, 244, 247, 255), label);
    if (subtitle) {
        if (smallFont) ImGui::PushFont(smallFont);
        dl->AddText(ImVec2(p.x, p.y + 19.0f), IM_COL32(150, 155, 166, 255), subtitle);
        if (smallFont) ImGui::PopFont();
    }

    const ImVec2 sw0(p.x + avail - switchW, p.y + (rowH - switchH) * 0.5f);
    const ImVec2 sw1(sw0.x + switchW, sw0.y + switchH);

    const ImU32 trackCol = *v
        ? (hovered ? IM_COL32(26, 174, 72, 255) : IM_COL32(16, 134, 42, 255))
        : (hovered ? IM_COL32(72, 77, 88, 255) : IM_COL32(52, 56, 65, 255));
    dl->AddRectFilled(sw0, sw1, trackCol, switchH * 0.5f);
    dl->AddRect(sw0, sw1, *v ? IM_COL32(120, 255, 150, 70) : IM_COL32(255, 255, 255, 34), switchH * 0.5f, 0, 1.0f);

    const float knobX = *v ? (sw1.x - switchH * 0.5f) : (sw0.x + switchH * 0.5f);
    dl->AddCircleFilled(ImVec2(knobX, sw0.y + switchH * 0.5f), switchH * 0.35f, IM_COL32(248, 250, 252, 255));

    ImGui::EndGroup();
    ImGui::PopID();
    return clicked;
}

bool FluentButton(const char* label, float width, float height, bool primary = false, bool danger = false) {
    ImGui::PushID(label);
    const float w = (width <= 0.0f) ? ImGui::GetContentRegionAvail().x : width;
    ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##fbtn", ImVec2(w, height));
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImU32 bg = IM_COL32(42, 46, 54, 215);
    ImU32 border = IM_COL32(255, 255, 255, 28);
    if (primary) {
        bg = held ? IM_COL32(13, 108, 34, 255) : (hovered ? IM_COL32(24, 162, 66, 255) : IM_COL32(16, 134, 42, 245));
        border = IM_COL32(130, 255, 160, 80);
    } else if (danger) {
        bg = held ? IM_COL32(125, 34, 34, 255) : (hovered ? IM_COL32(170, 48, 48, 240) : IM_COL32(82, 34, 38, 200));
        border = IM_COL32(255, 120, 120, 60);
    } else {
        bg = held ? IM_COL32(34, 37, 44, 255) : (hovered ? IM_COL32(58, 63, 74, 240) : IM_COL32(42, 46, 54, 215));
        border = hovered ? IM_COL32(255, 255, 255, 50) : IM_COL32(255, 255, 255, 26);
    }

    const ImVec2 p1(p.x + w, p.y + height);
    dl->AddRectFilled(p, p1, bg, 6.0f);
    dl->AddRect(p, p1, border, 6.0f, 0, 1.0f);

    const ImVec2 tsz = ImGui::CalcTextSize(label);
    dl->AddText(ImVec2(p.x + (w - tsz.x) * 0.5f, p.y + (height - tsz.y) * 0.5f),
                IM_COL32(246, 248, 250, 255), label);

    ImGui::PopID();
    return clicked;
}

bool FluentSegmentedControl(const char* id, const char* const* labels, int count, int& selectedIdx) {
    bool changed = false;
    ImGui::PushID(id);
    const float totalW = ImGui::GetContentRegionAvail().x;
    const float h = 32.0f;
    const float pad = 3.0f;
    const float segW = (totalW - pad * 2.0f) / static_cast<float>(count);

    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + totalW, p.y + h), IM_COL32(15, 17, 21, 230), 7.0f);
    dl->AddRect(p, ImVec2(p.x + totalW, p.y + h), IM_COL32(255, 255, 255, 22), 7.0f);

    for (int i = 0; i < count; ++i) {
        const ImVec2 b0(p.x + pad + segW * static_cast<float>(i), p.y + pad);
        const ImVec2 b1(b0.x + segW, p.y + h - pad);
        ImGui::SetCursorScreenPos(b0);
        ImGui::PushID(i);
        const bool clicked = ImGui::InvisibleButton("##seg", ImVec2(segW, h - pad * 2.0f));
        const bool hovered = ImGui::IsItemHovered();
        if (clicked && selectedIdx != i) {
            selectedIdx = i;
            changed = true;
        }
        const bool active = (selectedIdx == i);
        if (active) {
            dl->AddRectFilled(b0, b1, IM_COL32(16, 134, 42, 255), 5.0f);
            dl->AddRect(b0, b1, IM_COL32(125, 255, 155, 80), 5.0f);
        } else if (hovered) {
            dl->AddRectFilled(b0, b1, IM_COL32(255, 255, 255, 20), 5.0f);
        }

        const ImVec2 tsz = ImGui::CalcTextSize(labels[i]);
        const ImVec2 tp(b0.x + (segW - tsz.x) * 0.5f, b0.y + ((h - pad * 2.0f) - tsz.y) * 0.5f);
        dl->AddText(tp, active ? IM_COL32(255, 255, 255, 255) : IM_COL32(188, 193, 204, 255), labels[i]);
        ImGui::PopID();
    }
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h + 4.0f));
    ImGui::Dummy(ImVec2(totalW, 0.0f));
    ImGui::PopID();
    return changed;
}

bool FluentSliderResetIconBtn(
    const char* id,
    uint64_t atlasTexId,
    ImVec2 pos,
    bool modified) {
    constexpr float kBtnSz = 18.0f;
    ImGui::SetCursorScreenPos(pos);
    ImGui::PushID(id);
    const bool clicked = ImGui::InvisibleButton("##rst", ImVec2(kBtnSz, kBtnSz));
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (hovered) {
        dl->AddRectFilled(pos, ImVec2(pos.x + kBtnSz, pos.y + kBtnSz), IM_COL32(60, 68, 80, 235), 4.0f);
        ImGui::SetTooltip("Reset to default");
    } else if (modified) {
        dl->AddRectFilled(pos, ImVec2(pos.x + kBtnSz, pos.y + kBtnSz), IM_COL32(28, 36, 44, 190), 4.0f);
    }
    const ImU32 tint = hovered
        ? IM_COL32(255, 255, 255, 255)
        : (modified ? IM_COL32(42, 224, 94, 240) : IM_COL32(140, 148, 162, 130));
    DrawSvgIconAt(dl, atlasTexId, IconId::Refresh, ImVec2(pos.x + 2.5f, pos.y + 2.5f), 13.0f, tint);
    ImGui::PopID();
    return clicked;
}

bool FluentModernSlider(
    const char* label,
    float* v,
    float defaultV,
    float minV,
    float maxV,
    const char* fmt,
    ImFont* monoFont,
    uint64_t iconAtlasTexId) {
    ImGui::PushID(label);
    const float avail = ImGui::GetContentRegionAvail().x;
    const float h = 42.0f;
    constexpr float kResetAreaW = 24.0f;

    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    dl->AddText(ImVec2(p.x, p.y), IM_COL32(236, 238, 242, 255), label);

    char valBuf[32]{};
    std::snprintf(valBuf, sizeof(valBuf), fmt, *v);
    if (monoFont) ImGui::PushFont(monoFont);
    const ImVec2 vsz = ImGui::CalcTextSize(valBuf);
    dl->AddText(ImVec2(p.x + avail - kResetAreaW - vsz.x, p.y), IM_COL32(42, 218, 92, 255), valBuf);
    if (monoFont) ImGui::PopFont();

    bool changed = false;
    const bool isModified = (std::abs(*v - defaultV) > 1e-4f);
    if (FluentSliderResetIconBtn("##rst_btn", iconAtlasTexId, ImVec2(p.x + avail - 18.0f, p.y - 1.0f), isModified)) {
        if (std::abs(*v - defaultV) > 1e-6f) {
            *v = defaultV;
            changed = true;
        }
    }

    const float trackY = p.y + 27.0f;
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + 18.0f));
    ImGui::InvisibleButton("##slider_hit", ImVec2(avail, 22.0f));
    const bool active = ImGui::IsItemActive();
    const bool hovered = ImGui::IsItemHovered();

    if (active && ImGui::IsMouseDown(0)) {
        const float mx = ImGui::GetIO().MousePos.x;
        const float t = std::clamp((mx - p.x) / (std::max)(avail, 1.0f), 0.0f, 1.0f);
        const float newV = minV + t * (maxV - minV);
        if (std::abs(newV - *v) > 1e-6f) {
            *v = newV;
            changed = true;
        }
    }

    const float frac = std::clamp((*v - minV) / (std::max)(maxV - minV, 1e-6f), 0.0f, 1.0f);
    const float fillX = p.x + frac * avail;

    dl->AddRectFilled(ImVec2(p.x, trackY - 2.5f), ImVec2(p.x + avail, trackY + 2.5f),
                      IM_COL32(54, 58, 66, 255), 2.5f);
    dl->AddRectFilled(ImVec2(p.x, trackY - 2.5f), ImVec2(fillX, trackY + 2.5f),
                      IM_COL32(22, 163, 74, 255), 2.5f);

    const float thumbR = (active || hovered) ? 8.5f : 7.0f;
    if (active || hovered) {
        dl->AddCircleFilled(ImVec2(fillX, trackY), thumbR + 3.5f, IM_COL32(22, 163, 74, 65));
    }
    dl->AddCircleFilled(ImVec2(fillX, trackY), thumbR, IM_COL32(246, 248, 250, 255));
    dl->AddCircleFilled(ImVec2(fillX, trackY), thumbR * 0.45f, IM_COL32(22, 163, 74, 255));

    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h));
    ImGui::Dummy(ImVec2(avail, 0.0f));
    ImGui::PopID();
    return changed;
}

bool FluentIconBtn(
    const char* id,
    uint64_t atlasTexId,
    IconId icon,
    const char* label,
    float fixedWidth,
    float height,
    bool active,
    bool danger = false) {
    ImGui::PushID(id);
    const float iconSz = 15.0f;
    const float padX = 10.0f;
    const float gap = label ? 6.0f : 0.0f;
    const ImVec2 tsz = label ? ImGui::CalcTextSize(label) : ImVec2(0, 0);
    const float w = (fixedWidth > 0.0f) ? fixedWidth : (padX * 2.0f + iconSz + gap + tsz.x);

    ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##btn", ImVec2(w, height));
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImU32 bg = IM_COL32(40, 44, 52, 210);
    ImU32 border = IM_COL32(255, 255, 255, 24);
    if (active) {
        bg = held ? IM_COL32(13, 110, 34, 255) : (hovered ? IM_COL32(24, 164, 66, 255) : IM_COL32(16, 134, 42, 245));
        border = IM_COL32(130, 255, 160, 85);
    } else if (danger) {
        bg = held ? IM_COL32(125, 34, 34, 255) : (hovered ? IM_COL32(175, 50, 50, 245) : IM_COL32(78, 34, 38, 210));
        border = IM_COL32(255, 120, 120, 60);
    } else if (hovered) {
        bg = IM_COL32(60, 65, 76, 235);
        border = IM_COL32(255, 255, 255, 48);
    }

    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + height), bg, 6.0f);
    dl->AddRect(p, ImVec2(p.x + w, p.y + height), border, 6.0f);

    const float contentW = iconSz + gap + tsz.x;
    const float startX = (fixedWidth > 0.0f) ? (p.x + (w - contentW) * 0.5f) : (p.x + padX);
    const float iy = p.y + (height - iconSz) * 0.5f;
    DrawSvgIconAt(dl, atlasTexId, icon, ImVec2(startX, iy), iconSz,
                  active ? IM_COL32(255, 255, 255, 255) : IM_COL32(226, 230, 238, 255));
    if (label) {
        dl->AddText(ImVec2(startX + iconSz + gap, p.y + (height - tsz.y) * 0.5f),
                    IM_COL32(246, 248, 250, 255), label);
    }
    ImGui::PopID();
    return clicked;
}

bool BeginLockedWidgetWindow(
    const char* winId,
    const char* title,
    IconId icon,
    ImVec2 pos,
    ImVec2 size,
    uint32_t dispW,
    uint32_t dispH,
    uint64_t acrylicBlurTexId,
    uint64_t iconAtlasTexId,
    ImFont* titleFont) {
    ImGui::SetNextWindowPos(pos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);

    const ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoSavedSettings;

    if (!ImGui::Begin(winId, nullptr, flags)) {
        ImGui::End();
        return false;
    }

    DrawAcrylicBackdrop(ImGui::GetBackgroundDrawList(), pos, size, 10.0f,
                        acrylicBlurTexId, dispW, dispH, 42.0f, 1.0f,
                        ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows));

    // Header row (locked height = 42 px)
    ImDrawList* dl = ImGui::GetWindowDrawList();
    DrawSvgIconAt(dl, iconAtlasTexId, icon, ImVec2(pos.x + 14.0f, pos.y + 12.0f), 18.0f, IM_COL32(38, 215, 88, 255));

    if (titleFont) ImGui::PushFont(titleFont);
    const ImVec2 tsz = ImGui::CalcTextSize(title);
    dl->AddText(ImVec2(pos.x + 40.0f, pos.y + (42.0f - tsz.y) * 0.5f), IM_COL32(246, 248, 250, 255), title);
    if (titleFont) ImGui::PopFont();

    ImGui::SetCursorPosY(50.0f);
    return true;
}

}  // namespace

void UIOverlay::LoadFonts() {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();

    ImFontConfig cfg{};
    cfg.OversampleH = 2;
    cfg.OversampleV = 2;
    cfg.PixelSnapH = true;

    auto tryFont = [&](const char* path, float px) -> ImFont* {
        if (std::filesystem::exists(path)) {
            return io.Fonts->AddFontFromFileTTF(path, px, &cfg);
        }
        return nullptr;
    };

    // Static Windows 11 Segoe UI fonts render crisp and readable (unlike variable-weight SegUIVar.ttf)
    fontBody_ = tryFont("C:\\Windows\\Fonts\\segoeui.ttf", 17.5f);
    if (!fontBody_) fontBody_ = io.Fonts->AddFontDefault();

    fontTitle_ = tryFont("C:\\Windows\\Fonts\\seguisb.ttf", 19.0f);
    if (!fontTitle_) fontTitle_ = tryFont("C:\\Windows\\Fonts\\segoeuib.ttf", 19.0f);
    if (!fontTitle_) fontTitle_ = fontBody_;

    fontSmall_ = tryFont("C:\\Windows\\Fonts\\segoeui.ttf", 14.5f);
    if (!fontSmall_) fontSmall_ = fontBody_;

    fontMono_ = tryFont("C:\\Windows\\Fonts\\CascadiaMono.ttf", 16.0f);
    if (!fontMono_) fontMono_ = tryFont("C:\\Windows\\Fonts\\consola.ttf", 16.0f);
    if (!fontMono_) fontMono_ = fontBody_;

    fontHeroMono_ = tryFont("C:\\Windows\\Fonts\\CascadiaMono.ttf", 23.0f);
    if (!fontHeroMono_) fontHeroMono_ = fontMono_;
}

void UIOverlay::ApplyFluentTheme() {
    if (themeApplied_) return;
    themeApplied_ = true;

    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 10.0f;
    s.ChildRounding = 8.0f;
    s.FrameRounding = 6.0f;
    s.PopupRounding = 8.0f;
    s.GrabRounding = 6.0f;
    s.ScrollbarRounding = 6.0f;
    s.ScrollbarSize = 9.0f;
    s.WindowBorderSize = 0.0f;
    s.ChildBorderSize = 1.0f;
    s.FrameBorderSize = 1.0f;
    s.WindowPadding = ImVec2(14.0f, 12.0f);
    s.FramePadding = ImVec2(10.0f, 6.0f);
    s.ItemSpacing = ImVec2(8.0f, 8.0f);

    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_ChildBg] = ImVec4(0.13f, 0.14f, 0.17f, 0.68f);
    c[ImGuiCol_PopupBg] = ImVec4(0.11f, 0.12f, 0.15f, 0.98f);
    c[ImGuiCol_Border] = ImVec4(1.0f, 1.0f, 1.0f, 0.09f);
    c[ImGuiCol_Text] = ImVec4(0.95f, 0.96f, 0.97f, 1.00f);
    c[ImGuiCol_TextDisabled] = ImVec4(0.62f, 0.64f, 0.69f, 1.00f);
    c[ImGuiCol_FrameBg] = ImVec4(0.16f, 0.18f, 0.22f, 0.95f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.22f, 0.24f, 0.29f, 0.98f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.06f, 0.52f, 0.16f, 0.95f);
    c[ImGuiCol_Button] = ImVec4(0.17f, 0.19f, 0.23f, 0.95f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.09f, 0.56f, 0.16f, 0.95f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.06f, 0.49f, 0.12f, 1.00f);
    c[ImGuiCol_Header] = ImVec4(0.06f, 0.52f, 0.16f, 0.85f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.10f, 0.62f, 0.22f, 0.92f);
    c[ImGuiCol_HeaderActive] = ImVec4(0.06f, 0.49f, 0.14f, 1.00f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0.06f, 0.07f, 0.09f, 0.40f);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.30f, 0.33f, 0.39f, 0.80f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.10f, 0.65f, 0.22f, 0.90f);
    c[ImGuiCol_PlotLines] = ImVec4(0.18f, 0.86f, 0.38f, 1.00f);
}

bool UIOverlay::HasVisibleElements(bool rawPassthrough) const {
    return overlayOpen_ || rawPassthrough || commandBarAlpha_ > 0.02f;
}

OverlayActions UIOverlay::Draw(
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
    const std::string& statusBanner) {
    ApplyFluentTheme();
    OverlayActions actions{};

    mouseIdleSec_ += dtSec;
    const bool wantBar = overlayOpen_ || (mouseIdleSec_ < 3.0f);
    const float barTarget = wantBar ? 1.0f : 0.0f;
    commandBarAlpha_ += (barTarget - commandBarAlpha_) * (std::min)(1.0f, dtSec * 12.0f);

    if (commandBarAlpha_ > 0.02f) {
        DrawCommandDock(dispW, dispH, acrylicBlurTexId, iconAtlasTexId, renderSettings, audioSettings, capTel, renTel, actions);
    }

    // Subtle status badge when overlay is hidden and Raw Passthrough is active
    if (!overlayOpen_ && renderSettings.rawPassthrough && commandBarAlpha_ < 0.1f) {
        ImGui::SetNextWindowPos(ImVec2(18.0f, 16.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(220.0f, 34.0f), ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 7.0f));
        ImGui::Begin("##RawBadge", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoInputs);
        DrawAcrylicBackdrop(ImGui::GetBackgroundDrawList(), ImGui::GetWindowPos(), ImGui::GetWindowSize(),
                            8.0f, acrylicBlurTexId, dispW, dispH, 0.0f, 0.90f, true);
        ImGui::PushFont(fontSmall_);
        ImGui::TextColored(ImVec4(0.98f, 0.72f, 0.22f, 1.0f), "RAW PASSTHROUGH (F2)");
        ImGui::PopFont();
        ImGui::End();
        ImGui::PopStyleVar();
    }

    // Subtle locked pull tab on left edge when overlay is dismissed
    if (!overlayOpen_) {
        const float tabY = static_cast<float>(dispH) * 0.5f - 44.0f;
        ImGui::SetNextWindowPos(ImVec2(8.0f, tabY), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(32.0f, 88.0f), ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::Begin("##PullTab", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
        DrawAcrylicBackdrop(ImGui::GetBackgroundDrawList(), ImGui::GetWindowPos(), ImGui::GetWindowSize(),
                            8.0f, acrylicBlurTexId, dispW, dispH, 0.0f, 0.85f, ImGui::IsWindowHovered());
        if (ImGui::InvisibleButton("##open_overlay", ImVec2(32.0f, 88.0f))) {
            SetOverlayOpen(true);
        }
        DrawSvgIconAt(ImGui::GetWindowDrawList(), iconAtlasTexId, IconId::ChevronRight,
                      ImVec2(8.0f + 7.0f, tabY + 35.0f), 18.0f,
                      ImGui::IsItemHovered() ? IM_COL32(42, 224, 94, 255) : IM_COL32(225, 230, 238, 210));
        ImGui::End();
        ImGui::PopStyleVar();
    }

    constexpr float kColW = 524.0f;
    constexpr float kMarginX = 18.0f;
    constexpr float kGap = 12.0f;

    // Single left-side tabbed panel under top-left command dock
    if (overlayOpen_) {
        const float leftY = (commandBarAlpha_ > 0.05f) ? (16.0f + 92.0f + kGap) : 16.0f;
        const float panelH = (std::max)(320.0f, static_cast<float>(dispH) - leftY - 16.0f);
        switch (activeTab_) {
            case OverlayTab::Capture:
                DrawCaptureWidget(kMarginX, leftY, kColW, panelH, dispW, dispH, acrylicBlurTexId, iconAtlasTexId,
                                  devices, selectedDeviceIdx, selectedModeIdx, audioInputs, audioOutputs,
                                  renderSettings, audioSettings, savedProfiles, selectedProfileIdx,
                                  capTel, audioTel, statusBanner, actions);
                break;
            case OverlayTab::Cadence:
                DrawCadenceWidget(kMarginX, leftY, kColW, panelH, dispW, dispH, acrylicBlurTexId, iconAtlasTexId,
                                  cadenceCfg, renderSettings, capTel, renTel, actions);
                break;
            case OverlayTab::Picture:
                DrawPictureWidget(kMarginX, leftY, kColW, panelH, dispW, dispH, acrylicBlurTexId, iconAtlasTexId,
                                  renderSettings, reshadeEffects, renTel, actions);
                break;
            case OverlayTab::Stats:
                DrawTelemetryWidget(kMarginX, leftY, kColW, panelH, dispW, dispH, acrylicBlurTexId, iconAtlasTexId,
                                    capTel, renTel, audioTel);
                break;
            case OverlayTab::About:
                DrawAboutWidget(kMarginX, leftY, kColW, panelH, dispW, dispH, acrylicBlurTexId, iconAtlasTexId,
                                renTel, audioTel);
                break;
        }
    }

    return actions;
}

void UIOverlay::DrawCommandDock(
    uint32_t dispW, uint32_t dispH,
    uint64_t acrylicBlurTexId,
    uint64_t iconAtlasTexId,
    RenderSettings& renderSettings,
    AudioSettings& audioSettings,
    const CaptureTelemetry& capTel,
    const RenderTelemetry& renTel,
    OverlayActions& actions) {
    constexpr float dockW = 524.0f;
    constexpr float dockH = 92.0f;
    const float dockX = -dockW * (1.0f - commandBarAlpha_) + 18.0f * commandBarAlpha_;
    constexpr float dockY = 16.0f;

    ImGui::SetNextWindowPos(ImVec2(dockX, dockY), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(dockW, dockH), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    ImGui::Begin("##CommandDock", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);

    DrawAcrylicBackdrop(ImGui::GetBackgroundDrawList(), ImGui::GetWindowPos(), ImGui::GetWindowSize(),
                        10.0f, acrylicBlurTexId, dispW, dispH, 0.0f, commandBarAlpha_, true);

    // Row 1: Live FPS status + Mute (F3) + Raw (F2) + Hide (F1) + Exit
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 dotCenter(dockX + 18.0f, dockY + 24.0f);
    const ImU32 dotCol = renderSettings.rawPassthrough
        ? IM_COL32(245, 175, 45, 255)
        : (capTel.hasSignal ? IM_COL32(38, 218, 90, 255) : IM_COL32(160, 165, 175, 220));
    dl->AddCircleFilled(dotCenter, 4.5f, dotCol);

    ImGui::SetCursorPosX(28.0f);
    ImGui::PushFont(fontMono_);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(
        renderSettings.rawPassthrough ? ImVec4(0.98f, 0.72f, 0.22f, 1.0f) : ImVec4(0.20f, 0.88f, 0.38f, 1.0f),
        "%.1f FPS",
        capTel.hasSignal ? renTel.presentFps : capTel.estimatedUniqueFps);
    ImGui::PopFont();
    ImGui::SameLine(0.0f, 6.0f);
    ImGui::PushFont(fontSmall_);
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", renderSettings.rawPassthrough ? "RAW" : ModeShortLabel(capTel.effectiveMode));
    ImGui::PopFont();

    // Right-aligned Mute (F3) + Hide (F1) + Raw (F2) + Exit buttons
    ImGui::SameLine(dockW - 12.0f - 46.0f - 5.0f - 72.0f - 5.0f - 76.0f - 5.0f - 28.0f);
    const bool audioActiveUnmuted = audioSettings.enabled && !audioSettings.muted;
    if (FluentIconBtn("cb_mute", iconAtlasTexId, IconId::Audio, nullptr, 28.0f, 28.0f,
                      audioActiveUnmuted, audioSettings.enabled && audioSettings.muted)) {
        audioSettings.muted = !audioSettings.muted;
        actions.audioChanged = true;
        actions.settingsChanged = true;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Mute / Unmute HDMI Audio (F3)");
    }
    ImGui::SameLine(0.0f, 5.0f);
    if (FluentButton(overlayOpen_ ? "Hide (F1)" : "Open (F1)", 76.0f, 28.0f)) {
        ToggleOverlay();
    }
    ImGui::SameLine(0.0f, 5.0f);
    if (FluentButton("Raw (F2)", 72.0f, 28.0f, renderSettings.rawPassthrough)) {
        renderSettings.rawPassthrough = !renderSettings.rawPassthrough;
        actions.rawPassthroughToggled = true;
    }
    ImGui::SameLine(0.0f, 5.0f);
    if (FluentButton("Exit", 46.0f, 28.0f, false, true)) {
        actions.requestExit = true;
    }

    // Row 2: 5 equal Fluent tab buttons below FPS counter (96.0 * 5 + 5 * 4 = 500 px)
    ImGui::SetCursorPosY(48.0f);
    constexpr float pillW = 96.0f;
    constexpr float pillH = 34.0f;
    if (FluentIconBtn("cb_cap", iconAtlasTexId, IconId::Capture, "Capture", pillW, pillH,
                      overlayOpen_ && activeTab_ == OverlayTab::Capture)) {
        activeTab_ = OverlayTab::Capture;
        if (!overlayOpen_) SetOverlayOpen(true);
    }
    ImGui::SameLine(0.0f, 5.0f);
    if (FluentIconBtn("cb_cad", iconAtlasTexId, IconId::Cadence, "Cadence", pillW, pillH,
                      overlayOpen_ && activeTab_ == OverlayTab::Cadence)) {
        activeTab_ = OverlayTab::Cadence;
        if (!overlayOpen_) SetOverlayOpen(true);
    }
    ImGui::SameLine(0.0f, 5.0f);
    if (FluentIconBtn("cb_pic", iconAtlasTexId, IconId::Picture, "Picture", pillW, pillH,
                      overlayOpen_ && activeTab_ == OverlayTab::Picture)) {
        activeTab_ = OverlayTab::Picture;
        if (!overlayOpen_) SetOverlayOpen(true);
    }
    ImGui::SameLine(0.0f, 5.0f);
    if (FluentIconBtn("cb_tel", iconAtlasTexId, IconId::Telemetry, "Stats", pillW, pillH,
                      overlayOpen_ && activeTab_ == OverlayTab::Stats)) {
        activeTab_ = OverlayTab::Stats;
        if (!overlayOpen_) SetOverlayOpen(true);
    }
    ImGui::SameLine(0.0f, 5.0f);
    if (FluentIconBtn("cb_abt", iconAtlasTexId, IconId::AppLogo, "About", pillW, pillH,
                      overlayOpen_ && activeTab_ == OverlayTab::About)) {
        activeTab_ = OverlayTab::About;
        if (!overlayOpen_) SetOverlayOpen(true);
    }

    ImGui::End();
    ImGui::PopStyleVar();
}

void UIOverlay::DrawCaptureWidget(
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
    OverlayActions& actions) {
    if (!BeginLockedWidgetWindow("##WCapture", "Capture & Display", IconId::Capture,
                                 ImVec2(posX, posY), ImVec2(width, height),
                                 dispW, dispH, acrylicBlurTexId, iconAtlasTexId, fontTitle_)) {
        return;
    }

    if (!statusBanner.empty()) {
        ImGui::BeginChild("##cap_status", ImVec2(0, 36.0f), ImGuiChildFlags_Borders);
        ImGui::PushFont(fontSmall_);
        ImGui::TextWrapped("%s", statusBanner.c_str());
        ImGui::PopFont();
        ImGui::EndChild();
    }

    ImGui::BeginChild("##cap_body", ImVec2(0, 0), ImGuiChildFlags_None);
    ImGui::BeginChild("##cap_dev", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    if (devices.empty()) {
        ImGui::TextWrapped("No UVC capture card detected. Connect USB 3.0 card or enable Test Pattern.");
    } else {
        ImGui::PushFont(fontSmall_);
        ImGui::TextDisabled("CAPTURE DEVICE");
        ImGui::PopFont();
        const std::string curDev = (selectedDeviceIdx >= 0 && static_cast<size_t>(selectedDeviceIdx) < devices.size())
            ? WideToUtf8(devices[static_cast<size_t>(selectedDeviceIdx)].friendlyName)
            : "None";
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::BeginCombo("##DeviceCombo", curDev.c_str())) {
            for (size_t i = 0; i < devices.size(); ++i) {
                const bool sel = (static_cast<int>(i) == selectedDeviceIdx);
                if (ImGui::Selectable(WideToUtf8(devices[i].friendlyName).c_str(), sel)) {
                    selectedDeviceIdx = static_cast<int>(i);
                    selectedModeIdx = SelectPreferredModeIndex(devices[i].modes, true);
                    actions.restartCapture = true;
                }
            }
            ImGui::EndCombo();
        }

        if (selectedDeviceIdx >= 0 && static_cast<size_t>(selectedDeviceIdx) < devices.size()) {
            ImGui::PushFont(fontSmall_);
            ImGui::TextDisabled("VIDEO SIGNAL");
            ImGui::PopFont();
            const auto& modes = devices[static_cast<size_t>(selectedDeviceIdx)].modes;
            auto modeLabel = [&](int idx) -> std::string {
                if (idx < 0 || static_cast<size_t>(idx) >= modes.size()) return "None";
                const auto& m = modes[static_cast<size_t>(idx)];
                char buf[64]{};
                std::snprintf(buf, sizeof(buf), "%s  %ux%u @ %.0f Hz", m.fourcc.c_str(), m.width, m.height, m.Fps());
                return std::string(buf);
            };
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::BeginCombo("##SignalCombo", modeLabel(selectedModeIdx).c_str())) {
                for (size_t m = 0; m < modes.size(); ++m) {
                    if (modes[m].format != PixelFormat::YUY2 && modes[m].format != PixelFormat::NV12) continue;
                    const bool sel = (static_cast<int>(m) == selectedModeIdx);
                    if (ImGui::Selectable(modeLabel(static_cast<int>(m)).c_str(), sel)) {
                        selectedModeIdx = static_cast<int>(m);
                        actions.restartCapture = true;
                    }
                }
                ImGui::EndCombo();
            }
        }
    }

    ImGui::Spacing();
    const float halfW = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f;
    if (FluentIconBtn("btn_ref", iconAtlasTexId, IconId::Refresh, "Refresh", halfW, 30.0f, false)) {
        actions.refreshDevices = true;
    }
    ImGui::SameLine(0.0f, 8.0f);
    if (FluentIconBtn("btn_rec", iconAtlasTexId, IconId::Capture, "Reconnect", halfW, 30.0f, capTel.hasSignal)) {
        actions.restartCapture = true;
    }
    ImGui::EndChild();

    ImGui::Spacing();
    ImGui::BeginChild("##cap_profiles", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::PushFont(fontSmall_);
    ImGui::TextColored(ImVec4(0.22f, 0.88f, 0.40f, 1.0f), "SAVED PROFILES (.ini)");
    ImGui::PopFont();
    ImGui::Spacing();

    const bool hasProfiles = !savedProfiles.empty();
    if (selectedProfileIdx >= static_cast<int>(savedProfiles.size())) {
        selectedProfileIdx = hasProfiles ? 0 : -1;
    }
    const char* curProfLabel = (hasProfiles && selectedProfileIdx >= 0)
        ? savedProfiles[static_cast<size_t>(selectedProfileIdx)].c_str()
        : "(No saved profiles)";
    const float loadDelW = 62.0f;
    const float comboW = (std::max)(110.0f, ImGui::GetContentRegionAvail().x - (loadDelW * 2.0f + 12.0f));
    ImGui::SetNextItemWidth(comboW);
    if (ImGui::BeginCombo("##ProfileCombo", curProfLabel)) {
        for (size_t i = 0; i < savedProfiles.size(); ++i) {
            const bool sel = (static_cast<int>(i) == selectedProfileIdx);
            if (ImGui::Selectable(savedProfiles[i].c_str(), sel)) {
                selectedProfileIdx = static_cast<int>(i);
                std::snprintf(profileNameBuf_, sizeof(profileNameBuf_), "%s", savedProfiles[i].c_str());
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine(0.0f, 6.0f);
    if (FluentButton("Load", loadDelW, 28.0f, false) && hasProfiles && selectedProfileIdx >= 0) {
        actions.loadProfile = true;
        actions.profileTargetName = savedProfiles[static_cast<size_t>(selectedProfileIdx)];
    }
    ImGui::SameLine(0.0f, 6.0f);
    if (FluentButton("Delete", loadDelW, 28.0f, false) && hasProfiles && selectedProfileIdx >= 0) {
        actions.deleteProfile = true;
        actions.profileTargetName = savedProfiles[static_cast<size_t>(selectedProfileIdx)];
    }

    const float saveBtnW = 72.0f;
    const float inputW = (std::max)(110.0f, ImGui::GetContentRegionAvail().x - saveBtnW - 6.0f);
    ImGui::SetNextItemWidth(inputW);
    ImGui::InputTextWithHint("##prof_name", "New profile name...", profileNameBuf_, sizeof(profileNameBuf_));
    ImGui::SameLine(0.0f, 6.0f);
    if (FluentButton("Save", saveBtnW, 28.0f, profileNameBuf_[0] != '\0')) {
        if (profileNameBuf_[0] != '\0') {
            actions.saveProfile = true;
            actions.profileTargetName = profileNameBuf_;
        }
    }
    ImGui::EndChild();

    ImGui::Spacing();
    ImGui::BeginChild("##cap_disp", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::PushFont(fontSmall_);
    ImGui::TextDisabled("ASPECT RATIO");
    ImGui::PopFont();
    const char* aspectLabels[3] = {"16:9 Fit", "21:9 Fill", "1:1 Native"};
    int aspectIdx = static_cast<int>(renderSettings.aspectMode);
    if (FluentSegmentedControl("aspect_seg", aspectLabels, 3, aspectIdx)) {
        renderSettings.aspectMode = static_cast<AspectRatioMode>(aspectIdx);
        renderSettings.upscaleTo1440p = (renderSettings.aspectMode != AspectRatioMode::Native1x1);
        actions.settingsChanged = true;
    }

    ImGui::PushFont(fontSmall_);
    ImGui::TextDisabled("DISPLAY SYNC");
    ImGui::PopFont();
    const char* syncLabels[3] = {"Tear-Free VRR", "Allow Tearing", "VSync"};
    int syncIdx = static_cast<int>(renderSettings.syncMode);
    if (FluentSegmentedControl("sync_seg", syncLabels, 3, syncIdx)) {
        renderSettings.syncMode = static_cast<PresentSyncMode>(syncIdx);
        actions.settingsChanged = true;
    }

    if (FluentPillToggle("Raw Passthrough (F2)", &renderSettings.rawPassthrough, fontSmall_,
                       "Master bypass: disables PostFX, ReShade, TSR, CAS, and Frame Gen")) {
        actions.rawPassthroughToggled = true;
    }
    if (FluentPillToggle("Limited RGB (16-235)", &renderSettings.limitedRange, fontSmall_, "Console Standard HDMI Range (16-235)")) {
        actions.settingsChanged = true;
    }
    FluentPillToggle("Synthetic Test Pattern", &renderSettings.testPattern, fontSmall_, "Panning test signal without HDMI input");
    ImGui::EndChild();

    ImGui::Spacing();
    ImGui::BeginChild("##cap_audio", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::PushFont(fontSmall_);
    ImGui::TextColored(ImVec4(0.22f, 0.88f, 0.40f, 1.0f), "AUDIO & LIP-SYNC (WASAPI)");
    ImGui::PopFont();
    ImGui::Spacing();

    if (FluentPillToggle("HDMI Audio Passthrough", &audioSettings.enabled, fontSmall_,
                         "Low-latency shared WASAPI loopback with auto A/V sync")) {
        actions.audioChanged = true;
        actions.audioRestart = true;
        actions.settingsChanged = true;
    }

    // Audio Input Endpoint Combo
    ImGui::PushFont(fontSmall_);
    ImGui::TextDisabled("AUDIO INPUT");
    ImGui::PopFont();
    std::string curInLabel = "Auto (Match Capture Card)";
    if (!audioSettings.inputDeviceId.empty()) {
        curInLabel = "(Disconnected device)";
        for (const auto& ep : audioInputs) {
            if (WideToUtf8(ep.id) == audioSettings.inputDeviceId) {
                curInLabel = WideToUtf8(ep.friendlyName);
                break;
            }
        }
    }
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##AudioInCombo", curInLabel.c_str())) {
        if (ImGui::Selectable("Auto (Match Capture Card)", audioSettings.inputDeviceId.empty())) {
            audioSettings.inputDeviceId.clear();
            actions.audioChanged = true;
            actions.audioRestart = true;
            actions.settingsChanged = true;
        }
        for (const auto& ep : audioInputs) {
            const std::string idUtf8 = WideToUtf8(ep.id);
            const std::string nameUtf8 = WideToUtf8(ep.friendlyName);
            const bool sel = (idUtf8 == audioSettings.inputDeviceId);
            if (ImGui::Selectable(nameUtf8.c_str(), sel)) {
                audioSettings.inputDeviceId = idUtf8;
                actions.audioChanged = true;
                actions.audioRestart = true;
                actions.settingsChanged = true;
            }
        }
        ImGui::EndCombo();
    }

    // Audio Output Endpoint Combo
    ImGui::PushFont(fontSmall_);
    ImGui::TextDisabled("AUDIO OUTPUT");
    ImGui::PopFont();
    std::string curOutLabel = "System Default";
    if (!audioSettings.outputDeviceId.empty()) {
        curOutLabel = "(Disconnected output)";
        for (const auto& ep : audioOutputs) {
            if (WideToUtf8(ep.id) == audioSettings.outputDeviceId) {
                curOutLabel = WideToUtf8(ep.friendlyName);
                break;
            }
        }
    }
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##AudioOutCombo", curOutLabel.c_str())) {
        if (ImGui::Selectable("System Default", audioSettings.outputDeviceId.empty())) {
            audioSettings.outputDeviceId.clear();
            actions.audioChanged = true;
            actions.audioRestart = true;
            actions.settingsChanged = true;
        }
        for (const auto& ep : audioOutputs) {
            const std::string idUtf8 = WideToUtf8(ep.id);
            const std::string nameUtf8 = WideToUtf8(ep.friendlyName);
            const bool sel = (idUtf8 == audioSettings.outputDeviceId);
            if (ImGui::Selectable(nameUtf8.c_str(), sel)) {
                audioSettings.outputDeviceId = idUtf8;
                actions.audioChanged = true;
                actions.audioRestart = true;
                actions.settingsChanged = true;
            }
        }
        ImGui::EndCombo();
    }

    float volPct = audioSettings.volume * 100.0f;
    if (FluentModernSlider("Audio Volume", &volPct, 85.0f, 0.0f, 100.0f, "%.0f%%", fontMono_, iconAtlasTexId)) {
        audioSettings.volume = std::clamp(volPct / 100.0f, 0.0f, 1.0f);
        actions.audioChanged = true;
        actions.settingsChanged = true;
    }

    if (FluentPillToggle("Mute Audio (F3)", &audioSettings.muted, fontSmall_, "Quick mute/unmute without stopping stream")) {
        actions.audioChanged = true;
        actions.settingsChanged = true;
    }

    // Compact L/R stereo signal meter
    {
        const float meterW = ImGui::GetContentRegionAvail().x;
        const ImVec2 mp = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float barH = 5.0f;
        const float pL = std::clamp(audioTel.peakL, 0.0f, 1.0f);
        const float pR = std::clamp(audioTel.peakR, 0.0f, 1.0f);
        dl->AddRectFilled(mp, ImVec2(mp.x + meterW, mp.y + barH), IM_COL32(36, 40, 48, 255), 2.5f);
        dl->AddRectFilled(mp, ImVec2(mp.x + meterW * pL, mp.y + barH),
                          (pL > 0.9f) ? IM_COL32(235, 75, 75, 255) : IM_COL32(28, 195, 86, 255), 2.5f);
        const ImVec2 mp2(mp.x, mp.y + barH + 3.0f);
        dl->AddRectFilled(mp2, ImVec2(mp2.x + meterW, mp2.y + barH), IM_COL32(36, 40, 48, 255), 2.5f);
        dl->AddRectFilled(mp2, ImVec2(mp2.x + meterW * pR, mp2.y + barH),
                          (pR > 0.9f) ? IM_COL32(235, 75, 75, 255) : IM_COL32(28, 195, 86, 255), 2.5f);
        ImGui::Dummy(ImVec2(meterW, barH * 2.0f + 5.0f));
    }

    if (FluentPillToggle("Auto Lip-Sync Compensation", &audioSettings.autoLipSync, fontSmall_,
                         "Automatically matches audio delay to Frame Gen & GPU latency")) {
        actions.audioChanged = true;
        actions.settingsChanged = true;
    }

    if (FluentModernSlider("Manual A/V Offset", &audioSettings.manualDelayMs, 0.0f, -50.0f, 200.0f, "%+.1f ms", fontMono_, iconAtlasTexId)) {
        actions.audioChanged = true;
        actions.settingsChanged = true;
    }

    ImGui::PushFont(fontSmall_);
    if (audioTel.running) {
        ImGui::TextColored(
            ImVec4(0.65f, 0.92f, 0.72f, 1.0f),
            "Effective: %.1f ms (Auto %.1f + Manual %+.1f + Buf %.1f)",
            audioTel.effectiveDelayMs, audioTel.autoDelayMs, audioSettings.manualDelayMs, audioTel.bufferMs);
    } else if (audioSettings.enabled && !audioTel.status.empty()) {
        ImGui::TextColored(ImVec4(0.98f, 0.72f, 0.22f, 1.0f), "%s", audioTel.status.c_str());
    } else {
        ImGui::TextDisabled("Audio passthrough off");
    }
    ImGui::PopFont();
    ImGui::EndChild();
    ImGui::EndChild();

    ImGui::End();
}

void UIOverlay::DrawCadenceWidget(
    float posX, float posY, float width, float height,
    uint32_t dispW, uint32_t dispH,
    uint64_t acrylicBlurTexId, uint64_t iconAtlasTexId,
    CadenceConfig& cadenceCfg,
    RenderSettings& renderSettings,
    const CaptureTelemetry& capTel,
    const RenderTelemetry& renTel,
    OverlayActions& actions) {
    if (!BeginLockedWidgetWindow("##WCadence", "Cadence & Frame Gen", IconId::Cadence,
                                 ImVec2(posX, posY), ImVec2(width, height),
                                 dispW, dispH, acrylicBlurTexId, iconAtlasTexId, fontTitle_)) {
        return;
    }

    ImGui::BeginChild("##cad_body", ImVec2(0, 0), ImGuiChildFlags_None);
    ImGui::BeginChild("##cad_card", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);

    ImGui::PushFont(fontSmall_);
    ImGui::TextDisabled("CAPTURE CADENCE MODE");
    ImGui::PopFont();
    const char* modeLabels[4] = {"60 FPS", "30 Locked", "40/45", "Auto"};
    int modeIdx = static_cast<int>(cadenceCfg.mode);
    if (FluentSegmentedControl("cad_mode", modeLabels, 4, modeIdx)) {
        cadenceCfg.mode = static_cast<CadenceMode>(modeIdx);
        if (cadenceCfg.mode == CadenceMode::Fps30Locked) {
            cadenceCfg.pacerTargetMs = 33.333;
        } else if (cadenceCfg.mode == CadenceMode::AdaptiveOdd && cadenceCfg.pacerTargetMs > 30.0) {
            cadenceCfg.pacerTargetMs = 25.0;
        }
        actions.cadenceChanged = true;
    }

    float thr = static_cast<float>(cadenceCfg.madThreshold);
    if (FluentModernSlider("Luma MAD Dedup Threshold", &thr, 0.08f, 0.02f, 2.00f, "%.3f", fontMono_, iconAtlasTexId)) {
        cadenceCfg.madThreshold = thr;
        actions.cadenceChanged = true;
    }

    ImGui::PushFont(fontMono_);
    ImGui::TextDisabled("Live MAD: %.3f   |   Active: %s", capTel.lastMad, ModeShortLabel(capTel.effectiveMode));
    ImGui::PopFont();

    if (renderSettings.frameGenMode == FrameGenMode::Off) {
        ImGui::Separator();
        if (FluentPillToggle("External FG Smooth Pacer", &cadenceCfg.enablePacer, fontSmall_, "Flattens USB arrival jitter for driver-level frame generation")) {
            if (cadenceCfg.enablePacer && capTel.effectiveMode == CadenceMode::Fps30Locked) {
                cadenceCfg.pacerTargetMs = 33.333;
            }
            actions.cadenceChanged = true;
        }

        if (cadenceCfg.enablePacer) {
            const char* pacerLabels[3] = {"30 (33.3ms)", "40 (25.0ms)", "45 (22.2ms)"};
            int pIdx = (cadenceCfg.pacerTargetMs > 29.0) ? 0 : ((cadenceCfg.pacerTargetMs > 23.5) ? 1 : 2);
            if (FluentSegmentedControl("pacer_seg", pacerLabels, 3, pIdx)) {
                cadenceCfg.pacerTargetMs = (pIdx == 0) ? 33.333 : ((pIdx == 1) ? 25.0 : 22.22);
                actions.cadenceChanged = true;
            }
        }
    }
    ImGui::EndChild();

    ImGui::Spacing();
    ImGui::BeginChild("##fg_card", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    DrawSvgIcon(iconAtlasTexId, IconId::Sparkle, 15.0f, IM_COL32(38, 215, 88, 255));
    ImGui::SameLine(0.0f, 6.0f);
    ImGui::PushFont(fontSmall_);
    ImGui::TextColored(ImVec4(0.22f, 0.88f, 0.40f, 1.0f), "IN-APP 2D FRAME GENERATION");
    ImGui::PopFont();
    ImGui::Spacing();

    const char* fgLabels[4] = {"Off", "2x FG", "3x FG", "4x FG"};
    int fgIdx = static_cast<int>(renderSettings.frameGenMode);
    if (FluentSegmentedControl("fg_mode", fgLabels, 4, fgIdx)) {
        renderSettings.frameGenMode = static_cast<FrameGenMode>(fgIdx);
        actions.settingsChanged = true;
    }

    ImGui::PushFont(fontSmall_);
    ImGui::TextDisabled("FG ENGINE");
    ImGui::PopFont();
    const char* engLabels[2] = {"HLSL Flow v2", "DirectML Neural"};
    int engIdx = static_cast<int>(renderSettings.fgBackend);
    if (FluentSegmentedControl("fg_eng", engLabels, 2, engIdx)) {
        renderSettings.fgBackend = static_cast<FrameGenBackend>(engIdx);
        actions.settingsChanged = true;
    }
    if (renderSettings.fgBackend == FrameGenBackend::DirectMlNeural) {
        ImGui::PushFont(fontSmall_);
        ImGui::TextColored(
            renTel.dmlModelReady ? ImVec4(0.24f, 0.90f, 0.45f, 1.0f) : ImVec4(0.95f, 0.72f, 0.28f, 1.0f),
            "%s", renTel.dmlStatus.c_str());
        ImGui::PopFont();
    }

    if (FluentPillToggle("Auto Static-HUD Mask", &renderSettings.fgHudMask, fontSmall_,
                       "Prevents warping/ghosting on static crosshairs & HUD")) {
        actions.settingsChanged = true;
    }
    if (FluentModernSlider("Scene-Cut Sensitivity (MAD)", &renderSettings.fgSceneCutThreshold, 28.0f, 8.0f, 60.0f, "%.1f", fontMono_, iconAtlasTexId)) {
        actions.settingsChanged = true;
    }
    if (FluentModernSlider("Disocclusion Tolerance", &renderSettings.fgDisocclusionBias, 1.0f, 0.25f, 2.50f, "%.2f", fontMono_, iconAtlasTexId)) {
        actions.settingsChanged = true;
    }

    ImGui::PushFont(fontSmall_);
    ImGui::TextDisabled("MOTION ENGINE DEBUG VIEW");
    ImGui::PopFont();
    const char* dbgLabels[4] = {"Off", "Flow", "Disocc", "HUD"};
    int dbgIdx = static_cast<int>(renderSettings.motionDebugView);
    if (FluentSegmentedControl("fg_dbg", dbgLabels, 4, dbgIdx)) {
        renderSettings.motionDebugView = static_cast<MotionDebugView>(dbgIdx);
    }

    ImGui::EndChild();
    ImGui::EndChild();
    ImGui::End();
}

void UIOverlay::DrawPictureWidget(
    float posX, float posY, float width, float height,
    uint32_t dispW, uint32_t dispH,
    uint64_t acrylicBlurTexId, uint64_t iconAtlasTexId,
    RenderSettings& renderSettings,
    std::vector<FxEffectDesc>& reshadeEffects,
    const RenderTelemetry& renTel,
    OverlayActions& actions) {
    if (!BeginLockedWidgetWindow("##WPicture", "Post-Processing & Shaders", IconId::Picture,
                                 ImVec2(posX, posY), ImVec2(width, height),
                                 dispW, dispH, acrylicBlurTexId, iconAtlasTexId, fontTitle_)) {
        return;
    }

    ImGui::BeginChild("##pic_scroll", ImVec2(0, 0), ImGuiChildFlags_None);

    // Card 1: Upscaling & Sharpening
    ImGui::BeginChild("##pic_scale", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    DrawSvgIcon(iconAtlasTexId, IconId::Display, 15.0f, IM_COL32(38, 215, 88, 255));
    ImGui::SameLine(0.0f, 6.0f);
    ImGui::PushFont(fontSmall_);
    ImGui::TextColored(ImVec4(0.22f, 0.88f, 0.40f, 1.0f), "UPSCALING & SHARPENING");
    ImGui::PopFont();
    ImGui::Spacing();
    if (renderSettings.aspectMode != AspectRatioMode::Native1x1) {
        ImGui::PushFont(fontSmall_);
        ImGui::TextDisabled("SUPER-RESOLUTION MODE (1080p -> 1440p)");
        ImGui::PopFont();
        const char* upLabels[3] = {"Bilinear", "Edge 12-Tap", "2D-TSR"};
        int upIdx = static_cast<int>(renderSettings.upscaleMode);
        if (FluentSegmentedControl("upscale_seg", upLabels, 3, upIdx)) {
            renderSettings.upscaleMode = static_cast<UpscaleMode>(upIdx);
            renderSettings.edgeAdaptiveUpscale = (renderSettings.upscaleMode != UpscaleMode::Bilinear);
            actions.settingsChanged = true;
        }
        if (renderSettings.upscaleMode == UpscaleMode::TemporalSR) {
            if (FluentModernSlider("TSR Temporal Stability", &renderSettings.tsrStability, 0.85f, 0.50f, 0.95f, "%.2f", fontMono_, iconAtlasTexId)) {
                actions.settingsChanged = true;
            }
        }
    }
    if (FluentPillToggle("Contrast Adaptive Sharpening", &renderSettings.enableCas, fontSmall_)) actions.settingsChanged = true;
    if (renderSettings.enableCas) {
        if (FluentModernSlider("CAS Sharpness", &renderSettings.casSharpness, 0.65f, 0.0f, 1.0f, "%.2f", fontMono_, iconAtlasTexId)) {
            actions.settingsChanged = true;
        }
    }
    ImGui::PushFont(fontMono_);
    ImGui::TextDisabled("Viewport: %ux%u on %ux%u", renTel.scaledWidth, renTel.scaledHeight, renTel.outputWidth, renTel.outputHeight);
    ImGui::PopFont();
    ImGui::EndChild();

    ImGui::Spacing();

    // Card 2: 1080p Post-Processing (Deband + Lift/Gain + Color)
    ImGui::BeginChild("##pic_pfx", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    DrawSvgIcon(iconAtlasTexId, IconId::Sparkle, 15.0f, IM_COL32(38, 215, 88, 255));
    ImGui::SameLine(0.0f, 6.0f);
    ImGui::PushFont(fontSmall_);
    ImGui::TextColored(ImVec4(0.22f, 0.88f, 0.40f, 1.0f), "1080p POST-PROCESSING");
    ImGui::PopFont();
    ImGui::Spacing();
    if (FluentPillToggle("Enable 1080p PostFX", &renderSettings.enablePostFx, fontSmall_)) actions.settingsChanged = true;
    if (renderSettings.enablePostFx) {
        if (FluentPillToggle("HDMI 8-Bit Debanding", &renderSettings.enableDeband,
                           fontSmall_, "Smooths dark sky/cave gradients with IGN dither")) {
            actions.settingsChanged = true;
        }
        if (renderSettings.enableDeband) {
            if (FluentModernSlider("Deband Threshold", &renderSettings.debandThreshold, 0.012f, 0.002f, 0.040f, "%.3f", fontMono_, iconAtlasTexId)) {
                actions.settingsChanged = true;
            }
        }
        if (FluentModernSlider("Black Floor (Lift)", &renderSettings.lift, 0.0f, -0.15f, 0.15f, "%.3f", fontMono_, iconAtlasTexId)) actions.settingsChanged = true;
        if (FluentModernSlider("White Clip (Gain)", &renderSettings.gain, 1.0f, 0.75f, 1.35f, "%.2f", fontMono_, iconAtlasTexId)) actions.settingsChanged = true;
        if (FluentModernSlider("Vibrance", &renderSettings.vibrance, 0.0f, -0.50f, 1.00f, "%.2f", fontMono_, iconAtlasTexId)) actions.settingsChanged = true;
        if (FluentModernSlider("Saturation", &renderSettings.saturation, 1.0f, 0.50f, 1.50f, "%.2f", fontMono_, iconAtlasTexId)) actions.settingsChanged = true;
        if (FluentModernSlider("Gamma", &renderSettings.gamma, 1.0f, 0.70f, 1.40f, "%.2f", fontMono_, iconAtlasTexId)) actions.settingsChanged = true;
        if (FluentModernSlider("Contrast", &renderSettings.contrast, 1.0f, 0.70f, 1.40f, "%.2f", fontMono_, iconAtlasTexId)) actions.settingsChanged = true;
    }
    if (FluentButton("Reset Picture Defaults", 0.0f, 30.0f)) {
        renderSettings.edgeAdaptiveUpscale = true;
        renderSettings.upscaleMode = UpscaleMode::TemporalSR;
        renderSettings.tsrStability = 0.85f;
        renderSettings.enableDeband = true;
        renderSettings.debandThreshold = 0.012f;
        renderSettings.lift = 0.0f;
        renderSettings.gain = 1.0f;
        renderSettings.vibrance = 0.0f;
        renderSettings.saturation = 1.0f;
        renderSettings.gamma = 1.0f;
        renderSettings.contrast = 1.0f;
        renderSettings.casSharpness = 0.65f;
        actions.settingsChanged = true;
    }
    ImGui::EndChild();

    ImGui::Spacing();

    // Card 3: Built-In CUSTOM .FX SHADERS
    ImGui::BeginChild("##pic_fx", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    DrawSvgIcon(iconAtlasTexId, IconId::Shaders, 15.0f, IM_COL32(38, 215, 88, 255));
    ImGui::SameLine(0.0f, 6.0f);
    ImGui::PushFont(fontSmall_);
    ImGui::TextColored(ImVec4(0.22f, 0.88f, 0.40f, 1.0f), "CUSTOM .FX SHADERS");
    ImGui::PopFont();
    ImGui::Spacing();

    if (reshadeEffects.empty()) {
        ImGui::TextDisabled("No .fx shaders found in shaders/fx/");
    } else {
        for (size_t e = 0; e < reshadeEffects.size(); ++e) {
            auto& fx = reshadeEffects[e];
            ImGui::PushID(static_cast<int>(e));
            if (FluentPillToggle(fx.displayName.c_str(), &fx.enabled, fontSmall_)) {
                if (!fx.compileError.empty()) fx.enabled = false;
                actions.settingsChanged = true;
            }
            if (!fx.compileError.empty()) {
                ImGui::PushFont(fontSmall_);
                ImGui::TextColored(ImVec4(0.95f, 0.35f, 0.35f, 1.0f), "Compile error: %s", fx.compileError.c_str());
                ImGui::PopFont();
            } else if (fx.enabled && !fx.uniforms.empty()) {
                ImGui::Indent(10.0f);
                for (size_t u = 0; u < fx.uniforms.size(); ++u) {
                    auto& uni = fx.uniforms[u];
                    if (uni.hidden) continue;
                    ImGui::PushID(static_cast<int>(u));
                    if (uni.type == FxUniformType::Bool) {
                        bool bv = (uni.currentVal[0] >= 0.5f);
                        if (FluentPillToggle(uni.label.c_str(), &bv, fontSmall_)) {
                            uni.currentVal[0] = bv ? 1.0f : 0.0f;
                            actions.settingsChanged = true;
                        }
                    } else if (uni.type == FxUniformType::Int) {
                        int iv = static_cast<int>(std::lround(uni.currentVal[0]));
                        const ImVec2 rp = ImGui::GetCursorScreenPos();
                        const float rw = ImGui::GetContentRegionAvail().x;
                        ImGui::SetNextItemWidth((std::max)(80.0f, rw * 0.50f));
                        if (ImGui::SliderInt(uni.label.c_str(), &iv,
                                             static_cast<int>(uni.minVal), static_cast<int>(uni.maxVal))) {
                            uni.currentVal[0] = static_cast<float>(iv);
                            actions.settingsChanged = true;
                        }
                        const float nextY = ImGui::GetCursorScreenPos().y;
                        const bool mod = (std::abs(uni.currentVal[0] - uni.defaultVal[0]) > 1e-4f);
                        if (FluentSliderResetIconBtn("##rst_int", iconAtlasTexId, ImVec2(rp.x + rw - 18.0f, rp.y + 3.0f), mod)) {
                            uni.currentVal[0] = uni.defaultVal[0];
                            actions.settingsChanged = true;
                        }
                        ImGui::SetCursorScreenPos(ImVec2(rp.x, nextY));
                    } else if (uni.type == FxUniformType::Float2) {
                        const ImVec2 rp = ImGui::GetCursorScreenPos();
                        const float rw = ImGui::GetContentRegionAvail().x;
                        ImGui::SetNextItemWidth((std::max)(80.0f, rw * 0.50f));
                        if (ImGui::SliderFloat2(uni.label.c_str(), uni.currentVal.data(), uni.minVal, uni.maxVal, "%.2f")) {
                            actions.settingsChanged = true;
                        }
                        const float nextY = ImGui::GetCursorScreenPos().y;
                        const bool mod = (std::abs(uni.currentVal[0] - uni.defaultVal[0]) > 1e-4f ||
                                          std::abs(uni.currentVal[1] - uni.defaultVal[1]) > 1e-4f);
                        if (FluentSliderResetIconBtn("##rst_f2", iconAtlasTexId, ImVec2(rp.x + rw - 18.0f, rp.y + 3.0f), mod)) {
                            uni.currentVal = uni.defaultVal;
                            actions.settingsChanged = true;
                        }
                        ImGui::SetCursorScreenPos(ImVec2(rp.x, nextY));
                    } else if (uni.type == FxUniformType::Float3) {
                        const ImVec2 rp = ImGui::GetCursorScreenPos();
                        const float rw = ImGui::GetContentRegionAvail().x;
                        ImGui::SetNextItemWidth((std::max)(80.0f, rw * 0.50f));
                        if (ImGui::SliderFloat3(uni.label.c_str(), uni.currentVal.data(), uni.minVal, uni.maxVal, "%.2f")) {
                            actions.settingsChanged = true;
                        }
                        const float nextY = ImGui::GetCursorScreenPos().y;
                        const bool mod = (std::abs(uni.currentVal[0] - uni.defaultVal[0]) > 1e-4f ||
                                          std::abs(uni.currentVal[1] - uni.defaultVal[1]) > 1e-4f ||
                                          std::abs(uni.currentVal[2] - uni.defaultVal[2]) > 1e-4f);
                        if (FluentSliderResetIconBtn("##rst_f3", iconAtlasTexId, ImVec2(rp.x + rw - 18.0f, rp.y + 3.0f), mod)) {
                            uni.currentVal = uni.defaultVal;
                            actions.settingsChanged = true;
                        }
                        ImGui::SetCursorScreenPos(ImVec2(rp.x, nextY));
                    } else if (uni.type == FxUniformType::Float4) {
                        const ImVec2 rp = ImGui::GetCursorScreenPos();
                        const float rw = ImGui::GetContentRegionAvail().x;
                        ImGui::SetNextItemWidth((std::max)(80.0f, rw * 0.50f));
                        if (ImGui::SliderFloat4(uni.label.c_str(), uni.currentVal.data(), uni.minVal, uni.maxVal, "%.2f")) {
                            actions.settingsChanged = true;
                        }
                        const float nextY = ImGui::GetCursorScreenPos().y;
                        const bool mod = (std::abs(uni.currentVal[0] - uni.defaultVal[0]) > 1e-4f ||
                                          std::abs(uni.currentVal[1] - uni.defaultVal[1]) > 1e-4f ||
                                          std::abs(uni.currentVal[2] - uni.defaultVal[2]) > 1e-4f ||
                                          std::abs(uni.currentVal[3] - uni.defaultVal[3]) > 1e-4f);
                        if (FluentSliderResetIconBtn("##rst_f4", iconAtlasTexId, ImVec2(rp.x + rw - 18.0f, rp.y + 3.0f), mod)) {
                            uni.currentVal = uni.defaultVal;
                            actions.settingsChanged = true;
                        }
                        ImGui::SetCursorScreenPos(ImVec2(rp.x, nextY));
                    } else {
                        if (FluentModernSlider(uni.label.c_str(), &uni.currentVal[0], uni.defaultVal[0],
                                             uni.minVal, uni.maxVal, "%.2f", fontMono_, iconAtlasTexId)) {
                            actions.settingsChanged = true;
                        }
                    }
                    ImGui::PopID();
                }
                if (FluentButton("Reset Shader", 124.0f, 26.0f)) {
                    for (auto& uni : fx.uniforms) {
                        uni.currentVal = uni.defaultVal;
                    }
                    actions.settingsChanged = true;
                }
                ImGui::Unindent(10.0f);
                ImGui::Spacing();
            }
            ImGui::PopID();
        }
    }

    ImGui::Spacing();
    const float fxBtnW = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f;
    if (FluentIconBtn("btn_reload_fx", iconAtlasTexId, IconId::Refresh, "Reload .fx", fxBtnW, 30.0f, false)) {
        actions.reloadCustomFx = true;
    }
    ImGui::SameLine(0.0f, 8.0f);
    if (FluentButton("Disable All .fx", fxBtnW, 30.0f)) {
        for (auto& fx : reshadeEffects) fx.enabled = false;
        actions.settingsChanged = true;
    }
    ImGui::EndChild();

    ImGui::EndChild();
    ImGui::End();
}

void UIOverlay::DrawTelemetryWidget(
    float posX, float posY, float width, float height,
    uint32_t dispW, uint32_t dispH,
    uint64_t acrylicBlurTexId, uint64_t iconAtlasTexId,
    const CaptureTelemetry& capTel,
    const RenderTelemetry& renTel,
    const AudioTelemetry& audioTel) {
    if (!BeginLockedWidgetWindow("##WTelemetry", "Performance", IconId::Telemetry,
                                 ImVec2(posX, posY), ImVec2(width, height),
                                 dispW, dispH, acrylicBlurTexId, iconAtlasTexId, fontTitle_)) {
        return;
    }

    ImGui::BeginChild("##tel_body", ImVec2(0, 0), ImGuiChildFlags_None);

    // Dual Fluent Hero Stat Tiles
    const float tileW = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f;
    ImGui::BeginChild("##tile_base", ImVec2(tileW, 74.0f), ImGuiChildFlags_Borders);
    ImGui::PushFont(fontSmall_);
    if (renTel.inAppFgMultiplier > 1u) {
        ImGui::TextColored(ImVec4(0.22f, 0.88f, 0.40f, 1.0f), "OUTPUT FPS (%ux FG)", renTel.inAppFgMultiplier);
    } else {
        ImGui::TextDisabled("BASE OUTPUT FPS");
    }
    ImGui::PopFont();
    ImGui::PushFont(fontHeroMono_);
    ImGui::TextColored(ImVec4(0.22f, 0.90f, 0.40f, 1.0f), "%.1f", renTel.presentFps);
    ImGui::PopFont();
    ImGui::EndChild();

    ImGui::SameLine(0.0f, 8.0f);
    ImGui::BeginChild("##tile_uniq", ImVec2(tileW, 74.0f), ImGuiChildFlags_Borders);
    ImGui::PushFont(fontSmall_);
    ImGui::TextDisabled("UNIQUE GAME FPS");
    ImGui::PopFont();
    ImGui::PushFont(fontHeroMono_);
    ImGui::Text("%.1f", capTel.estimatedUniqueFps);
    ImGui::PopFont();
    ImGui::EndChild();

    ImGui::Spacing();
    ImGui::BeginChild("##tel_gpu", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::PushFont(fontSmall_);
    ImGui::TextDisabled("%s   |   %s", renTel.adapterName.c_str(), ModeShortLabel(capTel.effectiveMode));
    ImGui::PopFont();

    ImGui::PushFont(fontMono_);
    ImGui::Text("Wire: %5.2f ms  |  MAD: %.3f", capTel.avgIntervalMs, capTel.lastMad);
    ImGui::Text("GPU: %.2f clr / %.2f pfx / %.2f fx",
                renTel.gpuColorPassMs, renTel.gpuPostFxPassMs, renTel.gpuReShadePassMs);
    ImGui::Text("Motion: %.2f flow / %.2f tsr / %.2f fg",
                renTel.gpuOpticalFlowMs, renTel.gpuTsrPassMs, renTel.gpuFrameGenMs);
    ImGui::Text("USB Late: %llu   |   Spikes: %llu", capTel.usbLateFrames, renTel.presentSpikes);
    if (audioTel.running) {
        ImGui::Text("Audio: %u Hz | %.1f ms | Drift %+.2f%% | XRuns %llu",
                    audioTel.sampleRate, audioTel.effectiveDelayMs, audioTel.driftPct,
                    static_cast<unsigned long long>(audioTel.underruns + audioTel.overruns));
    } else {
        ImGui::Text("Audio: Off");
    }
    ImGui::PopFont();

    ImGui::Spacing();
    if (capTel.historyCount > 1) {
        std::array<float, 120> ordered{};
        const size_t n = capTel.historyCount;
        const size_t start = (capTel.historyHead + 120 - n) % 120;
        for (size_t i = 0; i < n; ++i) {
            ordered[i] = capTel.intervalHistoryMs[(start + i) % 120];
        }
        ImGui::PlotLines("##wire_spark", ordered.data(), static_cast<int>(n), 0, nullptr,
                         12.0f, 24.0f, ImVec2(-1.0f, 58.0f));
    } else {
        ImGui::PushFont(fontSmall_);
        ImGui::TextDisabled("Waiting for capture wire samples...");
        ImGui::PopFont();
    }
    ImGui::EndChild();
    ImGui::EndChild();

    ImGui::End();
}

void UIOverlay::DrawAboutWidget(
    float posX, float posY, float width, float height,
    uint32_t dispW, uint32_t dispH,
    uint64_t acrylicBlurTexId, uint64_t iconAtlasTexId,
    const RenderTelemetry& renTel,
    const AudioTelemetry& audioTel) {
    if (!BeginLockedWidgetWindow("##WAbout", "About FrameBridge", IconId::AppLogo,
                                 ImVec2(posX, posY), ImVec2(width, height),
                                 dispW, dispH, acrylicBlurTexId, iconAtlasTexId, fontTitle_)) {
        return;
    }

    ImGui::BeginChild("##abt_body", ImVec2(0, 0), ImGuiChildFlags_None);

    // Header card
    ImGui::BeginChild("##abt_head", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    DrawSvgIcon(iconAtlasTexId, IconId::AppLogo, 36.0f);
    ImGui::SameLine(0.0f, 12.0f);
    ImGui::BeginGroup();
    if (fontTitle_) ImGui::PushFont(fontTitle_);
    ImGui::Text("FrameBridge v1.1.0");
    if (fontTitle_) ImGui::PopFont();
    ImGui::PushFont(fontSmall_);
    ImGui::TextDisabled("Low-Latency DirectX 12 Console Capture & Enhancement Host");
    ImGui::PopFont();
    ImGui::EndGroup();
    ImGui::EndChild();

    ImGui::Spacing();

    // Runtime & hardware status
    ImGui::BeginChild("##abt_hw", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::PushFont(fontSmall_);
    ImGui::TextColored(ImVec4(0.22f, 0.88f, 0.40f, 1.0f), "RUNTIME & HARDWARE");
    ImGui::PopFont();
    ImGui::Spacing();
    ImGui::PushFont(fontMono_);
    ImGui::Text("GPU: %s", renTel.adapterName.empty() ? "Unknown" : renTel.adapterName.c_str());
    ImGui::Text("Display: %ux%u (Scaled %ux%u)",
                renTel.outputWidth, renTel.outputHeight, renTel.scaledWidth, renTel.scaledHeight);
    ImGui::Text("Motion Engine: %s", renTel.motionEngineReady ? "Ready (HLSL Flow v2 + TSR)" : "Unavailable");
    ImGui::Text("Neural FG: %s", renTel.dmlStatus.empty() ? "Unavailable" : renTel.dmlStatus.c_str());
    ImGui::Text("Audio: %s", audioTel.running ? "Active (48 kHz WASAPI)" : "Off");
    ImGui::PopFont();
    ImGui::EndChild();

    ImGui::Spacing();

    // Keyboard shortcuts
    ImGui::BeginChild("##abt_keys", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::PushFont(fontSmall_);
    ImGui::TextColored(ImVec4(0.22f, 0.88f, 0.40f, 1.0f), "KEYBOARD SHORTCUTS");
    ImGui::PopFont();
    ImGui::Spacing();
    ImGui::PushFont(fontMono_);
    ImGui::Text("F1          Toggle Overlay");
    ImGui::Text("F2          Raw Passthrough (Bypass FX & FG)");
    ImGui::Text("F3          Mute / Unmute HDMI Audio");
    ImGui::Text("Alt+Enter   Borderless Fullscreen / Windowed");
    ImGui::Text("Shift+Esc   Exit FrameBridge");
    ImGui::PopFont();
    ImGui::EndChild();

    ImGui::Spacing();

    // License & open-source credits
    ImGui::BeginChild("##abt_lic", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::PushFont(fontSmall_);
    ImGui::TextColored(ImVec4(0.22f, 0.88f, 0.40f, 1.0f), "LICENSE & OPEN-SOURCE CREDITS");
    ImGui::PopFont();
    ImGui::Spacing();
    ImGui::TextWrapped("Released under the MIT License by FrameBridge Contributors.");
    ImGui::PushFont(fontSmall_);
    ImGui::TextDisabled("Third-party components: Dear ImGui, ONNX Runtime DirectML, Practical-RIFE v4.25, and Microsoft DirectML. See LICENSE and THIRD_PARTY_LICENSES.txt.");
    ImGui::PopFont();
    ImGui::EndChild();

    ImGui::EndChild();
    ImGui::End();
}

}  // namespace fb
