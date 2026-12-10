#include "cadence/cadence_engine.h"
#include "cadence/frame_gen_pacer.h"
#include "capture/mf_capture.h"
#include "config/app_config.h"
#include "config/profile_manager.h"
#include "postfx/custom_fx.h"
#include "render/d3d12_context.h"
#include "render/fg_benchmark.h"
#include "ui/icon_atlas.h"
#include "ui/ui_overlay.h"
#include "../assets/resource.h"

#include "imgui.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <avrt.h>
#include <mmsystem.h>
#include <shellapi.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

struct AppWindowState {
    fb::UIOverlay* overlay = nullptr;
    bool* rawPassthrough = nullptr;
    bool rawPassthroughToggled = false;
    bool quitRequested = false;
    bool borderlessFullscreen = true;
    WINDOWPLACEMENT savedPlacement{sizeof(WINDOWPLACEMENT)};
    uint32_t winWidth = 0;
    uint32_t winHeight = 0;
    uint32_t pendingResizeWidth = 0;
    uint32_t pendingResizeHeight = 0;
    bool resizePending = false;
};

void ToggleBorderlessFullscreen(HWND hwnd, AppWindowState* state) {
    if (!hwnd || !state) return;
    const DWORD style = static_cast<DWORD>(GetWindowLongW(hwnd, GWL_STYLE));
    if (state->borderlessFullscreen || (style & WS_OVERLAPPEDWINDOW) == 0) {
        if (state->savedPlacement.length == sizeof(WINDOWPLACEMENT) &&
            (state->savedPlacement.rcNormalPosition.right > state->savedPlacement.rcNormalPosition.left)) {
            SetWindowLongW(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
            SetWindowPlacement(hwnd, &state->savedPlacement);
            SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        } else {
            HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(mon, &mi);
            const int workW = mi.rcWork.right - mi.rcWork.left;
            const int workH = mi.rcWork.bottom - mi.rcWork.top;
            const int targetW = (std::min)(1600, (std::max)(640, workW - 80));
            const int targetH = (std::min)(900, (std::max)(360, workH - 80));
            RECT rc{0, 0, targetW, targetH};
            AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
            const int winW = rc.right - rc.left;
            const int winH = rc.bottom - rc.top;
            const int x = mi.rcWork.left + (workW - winW) / 2;
            const int y = mi.rcWork.top + (workH - winH) / 2;
            SetWindowLongW(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
            SetWindowPos(hwnd, nullptr, x, y, winW, winH,
                         SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        }
        state->borderlessFullscreen = false;
    } else {
        state->savedPlacement.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(hwnd, &state->savedPlacement);
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(mon, &mi);
        SetWindowLongW(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(hwnd, HWND_TOP,
                     mi.rcMonitor.left,
                     mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        state->borderlessFullscreen = true;
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam)) {
        return true;
    }

    auto* state = reinterpret_cast<AppWindowState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_MOUSEMOVE:
            if (state && state->overlay) {
                state->overlay->NotifyMouseActivity();
            }
            break;
        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED && state) {
                const uint32_t newW = LOWORD(lParam);
                const uint32_t newH = HIWORD(lParam);
                if (newW > 0 && newH > 0) {
                    state->pendingResizeWidth = newW;
                    state->pendingResizeHeight = newH;
                    state->resizePending = true;
                }
            }
            return 0;
        case WM_SYSKEYDOWN:
            if (wParam == VK_RETURN && (lParam & (1LL << 29)) != 0) {
                ToggleBorderlessFullscreen(hwnd, state);
                return 0;
            }
            break;
        case WM_KEYDOWN:
            if (wParam == VK_F1 && state && state->overlay) {
                state->overlay->ToggleOverlay();
                return 0;
            }
            if (wParam == VK_F2 && state && state->rawPassthrough) {
                *state->rawPassthrough = !(*state->rawPassthrough);
                state->rawPassthroughToggled = true;
                return 0;
            }
            if (wParam == VK_ESCAPE && (GetKeyState(VK_SHIFT) & 0x8000)) {
                if (state) state->quitRequested = true;
                PostQuitMessage(0);
                return 0;
            }
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

std::wstring GetExeDir() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path().wstring();
}

std::string FxUniformKey(const std::string& fxName, const std::string& uName, uint32_t comp, uint32_t totalComp) {
    return (totalComp > 1)
        ? (fxName + "." + uName + "." + std::to_string(comp))
        : (fxName + "." + uName);
}

void ApplyFxConfig(std::vector<fb::FxEffectDesc>& effects, const fb::AppConfig& cfg) {
    for (auto& fx : effects) {
        if (auto it = cfg.fxEnabled.find(fx.displayName); it != cfg.fxEnabled.end()) {
            fx.enabled = it->second && fx.compileError.empty();
        }
        for (auto& u : fx.uniforms) {
            for (uint32_t c = 0; c < u.countFloats; ++c) {
                const std::string key = FxUniformKey(fx.displayName, u.name, c, u.countFloats);
                if (auto uit = cfg.fxUniforms.find(key); uit != cfg.fxUniforms.end()) {
                    u.currentVal[c] = uit->second;
                }
            }
        }
    }
}

void SyncFxToConfig(const std::vector<fb::FxEffectDesc>& effects, fb::AppConfig& cfg) {
    for (const auto& fx : effects) {
        cfg.fxEnabled[fx.displayName] = fx.enabled;
        for (const auto& u : fx.uniforms) {
            for (uint32_t c = 0; c < u.countFloats; ++c) {
                const std::string key = FxUniformKey(fx.displayName, u.name, c, u.countFloats);
                cfg.fxUniforms[key] = u.currentVal[c];
            }
        }
    }
}

void WaitHighResMs(HANDLE hiResTimer, uint64_t targetQpc, double qpcFreqHz) {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double remainSec = static_cast<double>(targetQpc - static_cast<uint64_t>(now.QuadPart)) / qpcFreqHz;
    if (remainSec <= 0.0) return;

    if (hiResTimer && remainSec > 0.002) {
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>((remainSec - 0.0015) * 10000000.0);
        if (due.QuadPart < 0) {
            SetWaitableTimerEx(hiResTimer, &due, 0, nullptr, nullptr, nullptr, 0);
            WaitForSingleObject(hiResTimer, 100);
        }
    }

    do {
        YieldProcessor();
        QueryPerformanceCounter(&now);
    } while (static_cast<uint64_t>(now.QuadPart) < targetQpc);
}

int PickDefaultDevice(const std::vector<fb::CaptureDeviceInfo>& devices) {
    for (size_t i = 0; i < devices.size(); ++i) {
        const auto& link = devices[i].symbolicLink;
        if ((link.find(L"345f") != std::wstring::npos || link.find(L"345F") != std::wstring::npos) &&
            link.find(L"2131") != std::wstring::npos) {
            return static_cast<int>(i);
        }
    }
    return devices.empty() ? -1 : 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    timeBeginPeriod(1);

    DWORD mmcssIdx = 0;
    HANDLE mmcssHandle = AvSetMmThreadCharacteristicsW(L"Games", &mmcssIdx);

    bool smokeTest = false;
    bool benchmarkFg = false;
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int i = 0; i < argc; ++i) {
            if (wcscmp(argv[i], L"--smoke-test") == 0) {
                smokeTest = true;
            } else if (wcscmp(argv[i], L"--benchmark-fg") == 0) {
                benchmarkFg = true;
            }
        }
        LocalFree(argv);
    }

    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    const uint32_t monW = static_cast<uint32_t>(mi.rcMonitor.right - mi.rcMonitor.left);
    const uint32_t monH = static_cast<uint32_t>(mi.rcMonitor.bottom - mi.rcMonitor.top);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"FrameBridgeWindowClass";
    RegisterClassExW(&wc);

    AppWindowState winState{};
    fb::UIOverlay overlay;
    winState.overlay = &overlay;
    winState.winWidth = monW;
    winState.winHeight = monH;

    HWND hwnd = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"FrameBridge",
        WS_POPUP | WS_VISIBLE,
        mi.rcMonitor.left,
        mi.rcMonitor.top,
        static_cast<int>(monW),
        static_cast<int>(monH),
        nullptr,
        nullptr,
        hInstance,
        nullptr);

    if (!hwnd) {
        timeEndPeriod(1);
        return 1;
    }
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&winState));

    const std::wstring exeDir = GetExeDir();
    const std::wstring shaderDir = exeDir + L"\\shaders";
    const std::wstring customFxDir = shaderDir + L"\\fx";
    const std::wstring iconDir = exeDir + L"\\assets\\icons";

    fb::D3D12Context d3d;
    std::string err;
    if (!d3d.Initialize(hwnd, monW, monH, shaderDir, &err)) {
        if (!smokeTest) {
            MessageBoxA(hwnd, err.c_str(), "D3D12 Initialization Failed", MB_ICONERROR);
        } else {
            std::fprintf(stderr, "SMOKE TEST FAIL: %s\n", err.c_str());
        }
        DestroyWindow(hwnd);
        timeEndPeriod(1);
        return 2;
    }

    overlay.LoadFonts();

    fb::IconAtlasPixels iconPixels;
    std::string iconErr;
    bool iconsOk = fb::BuildIconAtlasFromSvgDir(iconDir, iconPixels, &iconErr);
    if (iconsOk) {
        iconsOk = d3d.UploadIconAtlas(iconPixels, &iconErr);
    }

    if (smokeTest) {
        fb::RenderSettings smokeSettings{};
        smokeSettings.testPattern = true;
        smokeSettings.upscaleMode = fb::UpscaleMode::TemporalSR;
        smokeSettings.frameGenMode = fb::FrameGenMode::InApp2x;
        fb::CadenceConfig smokeCadence{};
        std::vector<fb::CaptureDeviceInfo> noDevices;
        std::vector<fb::FxEffectDesc> smokeEffects;
        const bool fxAllOk = d3d.LoadCustomFxEffects(customFxDir, smokeEffects);
        for (auto& fx : smokeEffects) {
            if (fx.compileError.empty()) fx.enabled = true;
        }
        std::vector<std::string> noProfiles;
        int dIdx = -1, mIdx = -1, pIdx = -1;
        for (int i = 0; i < 6; ++i) {
            const bool isNew = (i % 2 == 0);
            const float alpha = isNew ? 0.5f : 1.0f;
            d3d.BeginFrame();
            overlay.Draw(
                0.016f, monW, monH,
                d3d.AcrylicBlurTextureId(), d3d.IconAtlasTextureId(),
                noDevices, dIdx, mIdx, smokeCadence, smokeSettings, smokeEffects,
                noProfiles, pIdx, {}, d3d.GetTelemetry(), "Smoke test");
            d3d.RenderVideoAndUi(nullptr, smokeSettings, smokeEffects, static_cast<float>(i) * 0.016f, true, alpha, isNew, false);
            d3d.EndFrame(smokeSettings.syncMode);
        }
        d3d.WaitForGpu();
        const auto hlslTel = d3d.GetTelemetry();

        double dmlFgMs = 0.0;
        if (hlslTel.dmlModelReady) {
            smokeSettings.fgBackend = fb::FrameGenBackend::DirectMlNeural;
            for (int i = 0; i < 4; ++i) {
                const bool isNew = (i % 2 == 0);
                const float alpha = 0.5f;
                d3d.BeginFrame();
                overlay.Draw(
                    0.016f, monW, monH,
                    d3d.AcrylicBlurTextureId(), d3d.IconAtlasTextureId(),
                    noDevices, dIdx, mIdx, smokeCadence, smokeSettings, smokeEffects,
                    noProfiles, pIdx, {}, d3d.GetTelemetry(), "Smoke test DML");
                d3d.RenderVideoAndUi(nullptr, smokeSettings, smokeEffects, static_cast<float>(6 + i) * 0.016f, true, alpha, isNew, false);
                d3d.EndFrame(smokeSettings.syncMode);
            }
            d3d.WaitForGpu();
            d3d.BeginFrame();
            ImGui::EndFrame();
            dmlFgMs = d3d.GetTelemetry().gpuFrameGenMs;
        }

        // Verify Raw Passthrough master switch path cleanly
        smokeSettings.rawPassthrough = true;
        for (int i = 0; i < 2; ++i) {
            d3d.BeginFrame();
            overlay.Draw(
                0.016f, monW, monH,
                d3d.AcrylicBlurTextureId(), d3d.IconAtlasTextureId(),
                noDevices, dIdx, mIdx, smokeCadence, smokeSettings, smokeEffects,
                noProfiles, pIdx, {}, d3d.GetTelemetry(), "Smoke test Raw");
            d3d.RenderVideoAndUi(nullptr, smokeSettings, smokeEffects, static_cast<float>(10 + i) * 0.016f, true, 1.0f, true, false);
            d3d.EndFrame(smokeSettings.syncMode);
        }
        d3d.WaitForGpu();

        const auto tel = d3d.GetTelemetry();
        if (!GetStdHandle(STD_OUTPUT_HANDLE) && AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE* f = nullptr;
            freopen_s(&f, "CONOUT$", "w", stdout);
        }
        std::printf("SMOKE TEST PASS | Adapter=%s | Output=%ux%u | Scaled=%ux%u | CustomFx=%zu (allOk=%s) | SvgAtlas=%s | MotionEngine=%s (Flow=%.3fms TSR=%.3fms FG=%.3fms) | DML=%s (DmlFG=%.3fms | %s)\n",
                    tel.adapterName.c_str(), tel.outputWidth, tel.outputHeight, tel.scaledWidth, tel.scaledHeight,
                    smokeEffects.size(), fxAllOk ? "true" : "false", iconsOk ? "ok" : iconErr.c_str(),
                    tel.motionEngineReady ? "ok" : "fail",
                    hlslTel.gpuOpticalFlowMs, hlslTel.gpuTsrPassMs, hlslTel.gpuFrameGenMs,
                    tel.dmlAvailable ? (tel.dmlModelReady ? "rife-active" : "fallback") : "unavailable",
                    dmlFgMs, tel.dmlStatus.c_str());
        d3d.Shutdown();
        DestroyWindow(hwnd);
        if (mmcssHandle) AvRevertMmThreadCharacteristics(mmcssHandle);
        timeEndPeriod(1);
        return (fxAllOk && iconsOk && tel.motionEngineReady) ? 0 : 3;
    }

    if (benchmarkFg) {
        std::filesystem::path logPath = std::filesystem::path(exeDir).parent_path() / L"tests" / L"fg_benchmark.log";
        if (!std::filesystem::exists(logPath.parent_path()) && std::filesystem::exists(L"tests")) {
            logPath = std::filesystem::path(L"tests") / L"fg_benchmark.log";
        }
        std::string benchSummary;
        const bool ok = fb::RunBackendFgBenchmark(d3d, logPath.wstring(), &benchSummary);
        if (!GetStdHandle(STD_OUTPUT_HANDLE) && AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE* f = nullptr;
            freopen_s(&f, "CONOUT$", "w", stdout);
        }
        std::printf("%s | %s | Log=%ls\n",
                    ok ? "BENCHMARK PASS" : "BENCHMARK FAIL",
                    benchSummary.c_str(),
                    logPath.c_str());
        d3d.Shutdown();
        DestroyWindow(hwnd);
        if (mmcssHandle) AvRevertMmThreadCharacteristics(mmcssHandle);
        timeEndPeriod(1);
        return ok ? 0 : 4;
    }

    std::vector<fb::CaptureDeviceInfo> devices;
    fb::EnumerateVideoCaptureDevices(devices, &err);
    int selectedDev = PickDefaultDevice(devices);
    int selectedMode = (selectedDev >= 0) ? fb::SelectPreferredModeIndex(devices[selectedDev].modes, true) : -1;

    const std::wstring configPath = exeDir + L"\\framebridge.ini";
    const std::wstring profilesDir = exeDir + L"\\profiles";
    fb::AppConfig appCfg{};
    appCfg.cadence.mode = fb::CadenceMode::AutoDetect;
    appCfg.cadence.madThreshold = 0.08;
    fb::LoadAppConfig(configPath, appCfg);

    fb::CadenceConfig& cadenceCfg = appCfg.cadence;
    fb::RenderSettings& renderSettings = appCfg.render;
    renderSettings.rawPassthrough = false;
    winState.rawPassthrough = &renderSettings.rawPassthrough;

    std::vector<std::string> savedProfiles = fb::ListProfiles(profilesDir);
    int selectedProfileIdx = savedProfiles.empty() ? -1 : 0;
    std::string statusBanner;
    if (!iconsOk) {
        statusBanner = "SVG icon warning: " + iconErr;
    }

    std::vector<fb::FxEffectDesc> customEffects;
    d3d.LoadCustomFxEffects(customFxDir, customEffects);
    ApplyFxConfig(customEffects, appCfg);

    fb::MfCaptureSession capture;
    auto startSelectedCapture = [&]() {
        capture.Stop();
        if (selectedDev < 0 || static_cast<size_t>(selectedDev) >= devices.size() ||
            selectedMode < 0 || static_cast<size_t>(selectedMode) >= devices[selectedDev].modes.size()) {
            if (statusBanner.empty()) {
                statusBanner = "No capture device/mode selected. Using idle or Test Pattern.";
            }
            return;
        }
        const auto& dev = devices[selectedDev];
        const auto& mode = dev.modes[selectedMode];
        if (mode.format != fb::PixelFormat::YUY2 && mode.format != fb::PixelFormat::NV12) {
            statusBanner = "Warning: Selected mode is " + mode.fourcc + " (compressed). Pick YUY2/NV12.";
            return;
        }
        std::string capErr;
        if (!capture.Start(dev.symbolicLink, mode, cadenceCfg, &capErr)) {
            statusBanner = "Capture start failed: " + capErr;
        } else {
            statusBanner = "Streaming " + mode.fourcc + " " + std::to_string(mode.width) + "x" + std::to_string(mode.height);
        }
    };

    startSelectedCapture();

    fb::FrameGenPacer fgPacer;
    auto prevAspectMode = renderSettings.aspectMode;
    auto prevFgMode = renderSettings.frameGenMode;

    HANDLE hiResTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER freq{}, lastTick{}, startTick{}, lastPacedQpc{}, lastPresentQpc{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&startTick);
    lastTick = startTick;
    lastPresentQpc = startTick;
    const double qpcFreqHz = static_cast<double>(freq.QuadPart);

    MSG msg{};
    bool running = true;
    while (running) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                running = false;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!running || winState.quitRequested) break;

        const fb::FrameSlot* freshFrame = capture.ConsumeLatestFrame();
        const auto capTel = capture.GetTelemetry();

        LARGE_INTEGER nowCheck{};
        QueryPerformanceCounter(&nowCheck);
        const uint64_t nowQpc = static_cast<uint64_t>(nowCheck.QuadPart);
        const double msSincePresent = (static_cast<double>(nowCheck.QuadPart - lastPresentQpc.QuadPart) * 1000.0) / qpcFreqHz;

        if (winState.rawPassthroughToggled) {
            winState.rawPassthroughToggled = false;
            fgPacer.Reset();
            d3d.ResetMotionHistory();
        }

        const bool inAppFgActive = !renderSettings.rawPassthrough && (renderSettings.frameGenMode != fb::FrameGenMode::Off);
        if (!renderSettings.rawPassthrough) {
            if (freshFrame != nullptr) {
                const bool sceneCut = (freshFrame->madVsLastAccepted >= static_cast<double>(renderSettings.fgSceneCutThreshold));
                fgPacer.OnUniqueFrameArrived(nowQpc, qpcFreqHz, renderSettings.frameGenMode, capTel.effectiveMode, sceneCut);
            } else if (renderSettings.testPattern && !fgPacer.HasPendingSubFrame()) {
                const fb::CadenceMode simMode = (inAppFgActive && capTel.effectiveMode == fb::CadenceMode::Fps60 && !capTel.hasSignal)
                    ? fb::CadenceMode::Fps60
                    : capTel.effectiveMode;
                fgPacer.OnUniqueFrameArrived(nowQpc, qpcFreqHz, renderSettings.frameGenMode, simMode, false);
            }
        }

        fb::PacedSubFrame sub = (!renderSettings.rawPassthrough)
            ? fgPacer.PopDueSubFrame(nowQpc, qpcFreqHz, 0.25)
            : fb::PacedSubFrame{};

        const bool liveStreamActive = capTel.running && capTel.hasSignal && !renderSettings.testPattern;
        bool shouldPresent = renderSettings.rawPassthrough
            ? ((freshFrame != nullptr) || renderSettings.testPattern || !capTel.running)
            : (sub.valid || (!inAppFgActive && (renderSettings.testPattern || !capTel.running)));
        if (!shouldPresent && !capTel.hasSignal && !renderSettings.testPattern && msSincePresent >= 16.0) {
            shouldPresent = true;
        }
        if (!shouldPresent && liveStreamActive && !fgPacer.HasPendingSubFrame() && overlay.IsOverlayOpen() && msSincePresent >= 33.3) {
            // Keep UI interactive during idle/paused frames
            shouldPresent = true;
        }

        if (!shouldPresent) {
            HANDLE ev = capture.FrameEventHandle();
            if (fgPacer.HasPendingSubFrame()) {
                const uint64_t targetQpc = fgPacer.NextTargetQpc();
                if (targetQpc > nowQpc) {
                    const double remainMs = (static_cast<double>(targetQpc - nowQpc) * 1000.0) / qpcFreqHz;
                    if (remainMs > 2.5) {
                        const DWORD sleepMs = static_cast<DWORD>(remainMs - 2.0);
                        MsgWaitForMultipleObjectsEx(ev ? 1 : 0, ev ? &ev : nullptr, sleepMs, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                        continue;
                    }
                    WaitHighResMs(hiResTimer, targetQpc, qpcFreqHz);
                    continue;
                }
            } else {
                MsgWaitForMultipleObjectsEx(ev ? 1 : 0, ev ? &ev : nullptr, 16, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            }
            continue;
        }

        // External Frame Gen cadence pacer only when In-App FG is Off
        if (!inAppFgActive && freshFrame && cadenceCfg.enablePacer &&
            (capTel.effectiveMode == fb::CadenceMode::AdaptiveOdd ||
             capTel.effectiveMode == fb::CadenceMode::Fps30Locked) &&
            lastPacedQpc.QuadPart != 0) {
            const double targetMs = (capTel.effectiveMode == fb::CadenceMode::Fps30Locked && cadenceCfg.pacerTargetMs < 30.0)
                ? 33.333
                : cadenceCfg.pacerTargetMs;
            const uint64_t targetQpc = static_cast<uint64_t>(lastPacedQpc.QuadPart) +
                                       static_cast<uint64_t>((targetMs / 1000.0) * qpcFreqHz);
            WaitHighResMs(hiResTimer, targetQpc, qpcFreqHz);
        }
        if (freshFrame) {
            QueryPerformanceCounter(&lastPacedQpc);
        }

        if (winState.resizePending) {
            winState.resizePending = false;
            if (winState.pendingResizeWidth > 0 && winState.pendingResizeHeight > 0 &&
                (winState.pendingResizeWidth != winState.winWidth || winState.pendingResizeHeight != winState.winHeight)) {
                std::string resizeErr;
                if (d3d.ResizeSwapChain(winState.pendingResizeWidth, winState.pendingResizeHeight, &resizeErr)) {
                    winState.winWidth = winState.pendingResizeWidth;
                    winState.winHeight = winState.pendingResizeHeight;
                } else {
                    statusBanner = "SwapChain resize warning: " + resizeErr;
                }
            }
        }

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const float dtSec = static_cast<float>(static_cast<double>(now.QuadPart - lastTick.QuadPart) / qpcFreqHz);
        const float elapsedSec = static_cast<float>(static_cast<double>(now.QuadPart - startTick.QuadPart) / qpcFreqHz);
        lastTick = now;

        d3d.BeginFrame();
        const auto renTel = d3d.GetTelemetry();
        const auto actions = overlay.Draw(
            dtSec, winState.winWidth, winState.winHeight,
            d3d.AcrylicBlurTextureId(), d3d.IconAtlasTextureId(),
            devices, selectedDev, selectedMode,
            cadenceCfg, renderSettings, customEffects,
            savedProfiles, selectedProfileIdx, capTel, renTel, statusBanner);

        if (actions.requestExit) {
            running = false;
        }
        if (actions.rawPassthroughToggled) {
            fgPacer.Reset();
            d3d.ResetMotionHistory();
        }
        if (actions.cadenceChanged) {
            capture.SetCadenceConfig(cadenceCfg);
        }
        if (actions.saveProfile) {
            SyncFxToConfig(customEffects, appCfg);
            if (fb::SaveProfile(profilesDir, actions.profileTargetName, appCfg)) {
                const std::string clean = fb::SanitizeProfileName(actions.profileTargetName);
                savedProfiles = fb::ListProfiles(profilesDir);
                for (size_t i = 0; i < savedProfiles.size(); ++i) {
                    if (savedProfiles[i] == clean) {
                        selectedProfileIdx = static_cast<int>(i);
                        break;
                    }
                }
                statusBanner = "Saved profile '" + clean + "'.";
            } else {
                statusBanner = "Failed to save profile (invalid name or path).";
            }
        } else if (actions.loadProfile) {
            const bool keepRaw = renderSettings.rawPassthrough;
            const bool keepTest = renderSettings.testPattern;
            if (fb::LoadProfile(profilesDir, actions.profileTargetName, appCfg)) {
                renderSettings.rawPassthrough = keepRaw;
                renderSettings.testPattern = keepTest;
                ApplyFxConfig(customEffects, appCfg);
                capture.SetCadenceConfig(cadenceCfg);
                fgPacer.Reset();
                d3d.ResetMotionHistory();
                fb::SaveAppConfig(configPath, appCfg);
                statusBanner = "Loaded profile '" + actions.profileTargetName + "'.";
            } else {
                statusBanner = "Failed to load profile '" + actions.profileTargetName + "'.";
            }
        } else if (actions.deleteProfile) {
            if (fb::DeleteProfile(profilesDir, actions.profileTargetName)) {
                savedProfiles = fb::ListProfiles(profilesDir);
                selectedProfileIdx = savedProfiles.empty() ? -1 : (std::min)(selectedProfileIdx, static_cast<int>(savedProfiles.size()) - 1);
                statusBanner = "Deleted profile '" + actions.profileTargetName + "'.";
            }
        }
        if (renderSettings.aspectMode != prevAspectMode || renderSettings.frameGenMode != prevFgMode) {
            if (renderSettings.aspectMode != prevAspectMode) {
                d3d.ResetMotionHistory();
            }
            if (renderSettings.frameGenMode != prevFgMode) {
                fgPacer.Reset();
            }
            prevAspectMode = renderSettings.aspectMode;
            prevFgMode = renderSettings.frameGenMode;
        }
        if (actions.reloadCustomFx) {
            SyncFxToConfig(customEffects, appCfg);
            const bool allOk = d3d.LoadCustomFxEffects(customFxDir, customEffects);
            ApplyFxConfig(customEffects, appCfg);
            statusBanner = allOk
                ? ("Reloaded " + std::to_string(customEffects.size()) + " .fx shader(s).")
                : "Reloaded .fx shaders (some failed to compile; see Picture & FX).";
        }
        if (actions.settingsChanged || actions.cadenceChanged) {
            SyncFxToConfig(customEffects, appCfg);
            fb::SaveAppConfig(configPath, appCfg);
        }
        if (actions.refreshDevices) {
            fb::EnumerateVideoCaptureDevices(devices, &err);
            selectedDev = PickDefaultDevice(devices);
            selectedMode = (selectedDev >= 0) ? fb::SelectPreferredModeIndex(devices[selectedDev].modes, true) : -1;
            fgPacer.Reset();
            d3d.ResetMotionHistory();
            startSelectedCapture();
        } else if (actions.restartCapture) {
            fgPacer.Reset();
            d3d.ResetMotionHistory();
            startSelectedCapture();
        }

        const float fgAlpha = renderSettings.rawPassthrough ? 1.0f : (sub.valid ? sub.alpha : 1.0f);
        const bool isNewUnique = renderSettings.rawPassthrough
            ? (freshFrame != nullptr || renderSettings.testPattern)
            : (sub.valid ? sub.isNewUniqueFrame : (freshFrame != nullptr || renderSettings.testPattern));
        const bool isSceneCut = (!renderSettings.rawPassthrough && sub.valid) ? sub.isSceneCut : false;
        d3d.RenderVideoAndUi(freshFrame, renderSettings, customEffects, elapsedSec,
                             overlay.HasVisibleElements(renderSettings.rawPassthrough), fgAlpha, isNewUnique, isSceneCut);
        if (!d3d.EndFrame(renderSettings.syncMode)) {
            const auto devErr = d3d.GetTelemetry();
            if (devErr.deviceRemovedReason != 0) {
                char msgBuf[256]{};
                std::snprintf(msgBuf, sizeof(msgBuf),
                    "The DirectX 12 graphics device was lost or reset (HRESULT 0x%08lX).\n\nFrameBridge will now close.",
                    static_cast<unsigned long>(devErr.deviceRemovedReason));
                MessageBoxA(hwnd, msgBuf, "FrameBridge - Graphics Device Lost", MB_ICONERROR | MB_OK);
            }
            running = false;
        }
        QueryPerformanceCounter(&lastPresentQpc);
    }

    SyncFxToConfig(customEffects, appCfg);
    fb::SaveAppConfig(configPath, appCfg);
    capture.Stop();
    d3d.Shutdown();
    if (hiResTimer) CloseHandle(hiResTimer);
    DestroyWindow(hwnd);
    if (mmcssHandle) AvRevertMmThreadCharacteristics(mmcssHandle);
    timeEndPeriod(1);
    return 0;
}
