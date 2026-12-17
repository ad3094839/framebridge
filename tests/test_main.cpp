#include "audio/audio_delay_ring.h"
#include "cadence/cadence_engine.h"
#include "cadence/frame_gen_pacer.h"
#include "cadence/luma_mad_avx2.h"
#include "config/app_config.h"
#include "config/profile_manager.h"
#include "postfx/custom_fx.h"
#include "ui/icon_atlas.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <vector>

namespace {

bool Expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        return false;
    }
    return true;
}

bool TestAvx2LumaMadAccuracyAndSpeed() {
    constexpr uint32_t width = 1920;
    constexpr uint32_t height = 1080;
    constexpr size_t byteCount = static_cast<size_t>(width) * height * 2;

    std::vector<uint8_t> a(byteCount);
    std::vector<uint8_t> b(byteCount);

    for (size_t i = 0; i < byteCount; i += 2) {
        const uint8_t yA = static_cast<uint8_t>((i * 13 + 7) & 0xFF);
        const uint8_t yB = static_cast<uint8_t>((i * 17 + 23) & 0xFF);
        a[i] = yA;
        a[i + 1] = static_cast<uint8_t>((i * 5) & 0xFF);  // UV byte differs wildly
        b[i] = yB;
        b[i + 1] = static_cast<uint8_t>(255 - ((i * 5) & 0xFF));
    }

    const double scalarMad = fb::ComputeYuy2LumaMadScalar(a.data(), b.data(), byteCount);
    const double avx2Mad = fb::ComputeYuy2LumaMadAvx2(a.data(), b.data(), byteCount);
    if (!Expect(std::abs(scalarMad - avx2Mad) < 1e-9, "YUY2 AVX2 MAD must match scalar reference")) {
        return false;
    }

    // Identical Y bytes with completely different UV bytes must yield MAD == 0.0
    std::vector<uint8_t> sameLuma = a;
    for (size_t i = 1; i < byteCount; i += 2) {
        sameLuma[i] ^= 0xFF;
    }
    const double zeroMad = fb::ComputeYuy2LumaMadAvx2(a.data(), sameLuma.data(), byteCount);
    if (!Expect(zeroMad == 0.0, "Identical Y with differing UV must yield 0.0 MAD")) {
        return false;
    }

    // Odd-tail & strided check
    constexpr uint32_t subW = 19;
    constexpr uint32_t subH = 7;
    constexpr int32_t pitchA = 48;
    constexpr int32_t pitchB = 64;
    std::vector<uint8_t> sa(static_cast<size_t>(pitchA) * subH, 10);
    std::vector<uint8_t> sb(static_cast<size_t>(pitchB) * subH, 10);
    for (uint32_t y = 0; y < subH; ++y) {
        for (uint32_t x = 0; x < subW; ++x) {
            sa[y * pitchA + x * 2] = 50;
            sb[y * pitchB + x * 2] = 52;
        }
    }
    const double stridedMad = fb::ComputeYuy2LumaMadStridedAvx2(sa.data(), pitchA, sb.data(), pitchB, subW, subH);
    if (!Expect(std::abs(stridedMad - 2.0) < 1e-9, "Strided YUY2 AVX2 MAD must equal 2.0")) {
        return false;
    }

    // NV12 check
    std::vector<uint8_t> nvA(width * height, 100);
    std::vector<uint8_t> nvB(width * height, 105);
    const double nvMad = fb::ComputeNv12LumaMadAvx2(nvA.data(), nvB.data(), nvA.size());
    if (!Expect(std::abs(nvMad - 5.0) < 1e-9, "NV12 AVX2 MAD must equal 5.0")) {
        return false;
    }

    // Speed benchmark (10 iterations)
    volatile double sink = 0.0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int iter = 0; iter < 10; ++iter) {
        sink += fb::ComputeYuy2LumaMadAvx2(a.data(), b.data(), byteCount);
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double avgMs = std::chrono::duration<double, std::milli>(t1 - t0).count() / 10.0;
    std::printf("INFO: YUY2 1080p AVX2 MAD avg = %.4f ms (sink=%.2f)\n", avgMs, sink);
    if (!Expect(avgMs < 2.0, "1080p AVX2 MAD should run well under 2.0 ms")) {
        return false;
    }

    return true;
}

bool TestCadenceEngine() {
    using namespace fb;

    // 1. 60 FPS: accept 100%
    {
        CadenceEngine eng;
        eng.SetConfig({CadenceMode::Fps60, 0.4, false, 25.0});
        for (int i = 0; i < 10; ++i) {
            auto d = eng.Evaluate(0.0, 0.0);
            if (!Expect(d.acceptFrame, "Fps60 must accept every frame")) return false;
        }
        if (!Expect(eng.AcceptedFrames() == 10 && eng.DroppedFrames() == 0, "Fps60 counts")) return false;
    }

    // 2. 30 FPS Locked: [A, A, B, B, C, C] + static pause [P, P, P, P]
    {
        CadenceEngine eng;
        eng.SetConfig({CadenceMode::Fps30Locked, 0.08, false, 25.0});
        struct Sample { double vsCap; double vsAcc; bool expected; };
        const Sample seq[] = {
            {0.0, 0.0, true},     // A0 (1st copy)
            {0.02, 0.02, false},  // A1 (dropped)
            {12.0, 12.0, true},   // B0 (1st copy, differs from A0 & A1)
            {0.02, 0.02, false},  // B1 (dropped)
            {0.01, 0.01, true},   // static screen -> MUST still keep 30 Hz cadence
            {0.01, 0.01, false},  // static screen -> dropped
            {15.0, 15.0, true},   // C0 (1st copy)
            {0.02, 0.02, false},  // C1 (dropped)
        };
        for (const auto& s : seq) {
            auto d = eng.Evaluate(s.vsCap, s.vsAcc);
            if (!Expect(d.acceptFrame == s.expected && !d.phaseShifted, "30 FPS 2:1 locked sequence")) return false;
        }
    }

    // 3. 30 FPS Phase-Lock Watchdog recovery: locked on 2nd (late) copy snaps back to 1st copy
    // Suppose packet drop caused [A0(kept), B0(dropped), B1(kept!)]
    {
        CadenceEngine eng;
        eng.SetConfig({CadenceMode::Fps30Locked, 0.08, false, 25.0});
        Expect(eng.Evaluate(0.0, 0.0).acceptFrame, "phase init A0");      // idx 0 (even)
        Expect(!eng.Evaluate(10.0, 10.0).acceptFrame, "drop B0");          // idx 1 (odd)
        // idx 2 (even): B1 arrives -> identical to B0 (vsCap=0.02) yet differs from A0 (vsAcc=10.0)!
        auto shiftDec = eng.Evaluate(0.02, 10.0);
        if (!Expect(shiftDec.acceptFrame && shiftDec.phaseShifted, "30 FPS phase-lock watchdog must snap to 1st copy")) return false;
        // idx 3 (odd, now matches flipped phase=1): C0 arrives -> MUST be accepted!
        auto cDec = eng.Evaluate(12.0, 12.0);
        if (!Expect(cDec.acceptFrame && !cDec.phaseShifted, "30 FPS accepts C0 on new odd phase")) return false;
    }

    // 4. 40 FPS Adaptive Gate: [A, A, B, C, C, D]
    {
        CadenceEngine eng;
        eng.SetConfig({CadenceMode::AdaptiveOdd, 0.08, false, 25.0});
        struct Sample { double vsCap; double vsAcc; bool expected; };
        const Sample seq[] = {
            {0.0, 0.0, true},     // A
            {0.03, 0.03, false},  // A
            {8.0, 8.0, true},     // B
            {9.0, 9.0, true},     // C
            {0.03, 0.03, false},  // C
            {11.0, 11.0, true},   // D
        };
        for (const auto& s : seq) {
            if (!Expect(eng.Evaluate(s.vsCap, s.vsAcc).acceptFrame == s.expected, "40 FPS adaptive gate")) return false;
        }
    }

    // 5. Auto-Detect: switch from 30 FPS to 60 FPS
    {
        CadenceEngine eng;
        eng.SetConfig({CadenceMode::AutoDetect, 0.08, false, 25.0});
        for (int i = 0; i < 30; ++i) {
            const bool isNew = (i % 2 == 0);
            eng.Evaluate(isNew ? 10.0 : 0.05, isNew ? 10.0 : 0.05);
        }
        auto d30 = eng.Evaluate(10.0, 10.0);
        if (!Expect(d30.effectiveMode == CadenceMode::Fps30Locked, "AutoDetect settles on 30 FPS")) return false;

        for (int i = 0; i < 30; ++i) {
            eng.Evaluate(10.0, 10.0);
        }
        auto d60 = eng.Evaluate(10.0, 10.0);
        if (!Expect(d60.effectiveMode == CadenceMode::Fps60, "AutoDetect settles on 60 FPS")) return false;
    }

    return true;
}

bool TestCustomFxParserAndCompiler() {
    std::filesystem::path fxDir = L"shaders/fx";
    if (!std::filesystem::exists(fxDir)) {
        fxDir = L"../shaders/fx";
    }
    auto effects = fb::DiscoverCustomFxEffects(fxDir.wstring());
    if (!Expect(effects.size() >= 5, "Discover at least 5 built-in .fx shaders")) return false;

    for (const auto& fx : effects) {
        if (!Expect(fx.compileError.empty(), ("Parse .fx: " + fx.filename).c_str())) {
            std::fprintf(stderr, "  Parse error: %s\n", fx.compileError.c_str());
            return false;
        }
        if (!Expect(!fx.passes.empty(), ("Pass count > 0: " + fx.filename).c_str())) return false;
        std::vector<uint8_t> bytecode;
        std::string compErr;
        if (!fb::CompileCustomFxPass(fx, 0, bytecode, &compErr)) {
            std::fprintf(stderr, "FAIL: CompileCustomFxPass(%s): %s\n", fx.filename.c_str(), compErr.c_str());
            return false;
        }
        if (!Expect(!bytecode.empty(), ("Non-empty bytecode: " + fx.filename).c_str())) return false;
    }
    return true;
}

bool TestAppConfigRoundTrip() {
    fb::AppConfig cfg{};
    cfg.cadence.mode = fb::CadenceMode::Fps30Locked;
    cfg.cadence.madThreshold = 0.065;
    cfg.cadence.enablePacer = true;
    cfg.cadence.pacerTargetMs = 33.333;
    cfg.render.syncMode = fb::PresentSyncMode::TearFreeVrr;
    cfg.render.aspectMode = fb::AspectRatioMode::Fill21x9;
    cfg.render.edgeAdaptiveUpscale = false;
    cfg.render.upscaleMode = fb::UpscaleMode::TemporalSR;
    cfg.render.tsrStability = 0.88f;
    cfg.render.frameGenMode = fb::FrameGenMode::InApp3x;
    cfg.render.fgBackend = fb::FrameGenBackend::DirectMlNeural;
    cfg.render.fgSceneCutThreshold = 31.5f;
    cfg.render.fgHudMask = false;
    cfg.render.fgDisocclusionBias = 1.45f;
    cfg.render.lift = -0.025f;
    cfg.render.gain = 1.08f;
    cfg.render.vibrance = 0.35f;
    cfg.render.debandThreshold = 0.015f;
    cfg.fxEnabled["Clarity"] = true;
    cfg.fxUniforms["Clarity.ClarityStrength"] = 0.42f;
    cfg.audio.enabled = true;
    cfg.audio.muted = true;
    cfg.audio.volume = 0.72f;
    cfg.audio.inputDeviceId = "{0.0.1.00000000}.{in-guid}";
    cfg.audio.outputDeviceId = "{0.0.0.00000000}.{out-guid}";
    cfg.audio.autoLipSync = false;
    cfg.audio.manualDelayMs = 24.5f;
    cfg.captureDeviceLink = R"(\\?\usb#vid_345f&pid_2131&mi_00#test)";

    const auto tmpIni = std::filesystem::temp_directory_path() / "framebridge_test.ini";
    if (!Expect(fb::SaveAppConfig(tmpIni.wstring(), cfg), "SaveAppConfig")) return false;

    fb::AppConfig loaded{};
    const bool ok = fb::LoadAppConfig(tmpIni.wstring(), loaded);
    std::filesystem::remove(tmpIni);
    if (!Expect(ok, "LoadAppConfig")) return false;
    if (!Expect(loaded.cadence.mode == fb::CadenceMode::Fps30Locked, "RoundTrip mode")) return false;
    if (!Expect(std::abs(loaded.cadence.madThreshold - 0.065) < 1e-5, "RoundTrip madThreshold")) return false;
    if (!Expect(loaded.cadence.enablePacer && std::abs(loaded.cadence.pacerTargetMs - 33.333) < 1e-3, "RoundTrip pacer")) return false;
    if (!Expect(loaded.render.syncMode == fb::PresentSyncMode::TearFreeVrr, "RoundTrip syncMode")) return false;
    if (!Expect(loaded.render.aspectMode == fb::AspectRatioMode::Fill21x9, "RoundTrip aspectMode")) return false;
    if (!Expect(loaded.render.upscaleMode == fb::UpscaleMode::TemporalSR, "RoundTrip upscaleMode")) return false;
    if (!Expect(std::abs(loaded.render.tsrStability - 0.88f) < 1e-5f, "RoundTrip tsrStability")) return false;
    if (!Expect(loaded.render.frameGenMode == fb::FrameGenMode::InApp3x, "RoundTrip frameGenMode")) return false;
    if (!Expect(loaded.render.fgBackend == fb::FrameGenBackend::DirectMlNeural, "RoundTrip fgBackend")) return false;
    if (!Expect(std::abs(loaded.render.fgSceneCutThreshold - 31.5f) < 1e-5f, "RoundTrip fgSceneCutThreshold")) return false;
    if (!Expect(!loaded.render.fgHudMask, "RoundTrip fgHudMask")) return false;
    if (!Expect(std::abs(loaded.render.fgDisocclusionBias - 1.45f) < 1e-5f, "RoundTrip fgDisocclusionBias")) return false;
    if (!Expect(std::abs(loaded.render.lift - (-0.025f)) < 1e-5f, "RoundTrip lift")) return false;
    if (!Expect(std::abs(loaded.render.gain - 1.08f) < 1e-5f, "RoundTrip gain")) return false;
    if (!Expect(std::abs(loaded.render.vibrance - 0.35f) < 1e-5f, "RoundTrip vibrance")) return false;
    if (!Expect(loaded.fxEnabled["Clarity"], "RoundTrip fxEnabled")) return false;
    if (!Expect(std::abs(loaded.fxUniforms["Clarity.ClarityStrength"] - 0.42f) < 1e-5f, "RoundTrip fxUniforms")) return false;
    if (!Expect(loaded.audio.enabled && loaded.audio.muted && !loaded.audio.autoLipSync, "RoundTrip audio flags")) return false;
    if (!Expect(std::abs(loaded.audio.volume - 0.72f) < 1e-5f, "RoundTrip audio volume")) return false;
    if (!Expect(std::abs(loaded.audio.manualDelayMs - 24.5f) < 1e-5f, "RoundTrip audio manualDelayMs")) return false;
    if (!Expect(loaded.audio.inputDeviceId == cfg.audio.inputDeviceId && loaded.audio.outputDeviceId == cfg.audio.outputDeviceId, "RoundTrip audio IDs")) return false;
    if (!Expect(loaded.captureDeviceLink == cfg.captureDeviceLink, "RoundTrip captureDeviceLink")) return false;
    return true;
}

bool TestSvgIconAtlas() {
    std::filesystem::path iconDir = L"assets/icons";
    if (!std::filesystem::exists(iconDir)) {
        iconDir = L"../assets/icons";
    }
    fb::IconAtlasPixels atlas;
    std::string err;
    if (!fb::BuildIconAtlasFromSvgDir(iconDir.wstring(), atlas, &err)) {
        std::fprintf(stderr, "FAIL: BuildIconAtlasFromSvgDir: %s\n", err.c_str());
        return false;
    }
    const uint32_t expectedCount = static_cast<uint32_t>(fb::IconId::Count);
    if (!Expect(atlas.width == expectedCount * 64 && atlas.height == 64, "SVG atlas dimensions")) return false;

    // Verify every single icon tile has non-zero rasterized pixels
    for (uint32_t i = 0; i < expectedCount; ++i) {
        uint64_t alphaSum = 0;
        for (uint32_t y = 0; y < 64; ++y) {
            for (uint32_t x = 0; x < 64; ++x) {
                alphaSum += atlas.rgba[(static_cast<size_t>(y) * atlas.width + i * 64 + x) * 4 + 3];
            }
        }
        if (!Expect(alphaSum > 0, "SVG icon tile has rasterized alpha")) return false;
    }
    return true;
}

bool TestFrameGenPacer() {
    using namespace fb;
    constexpr double kFreqHz = 10'000'000.0;  // 10 MHz QPC
    auto msToTicks = [&](double ms) -> uint64_t {
        return static_cast<uint64_t>((ms / 1000.0) * kFreqHz);
    };

    // 1. Off mode: 1 sub-frame with alpha = 1.0, immediately due
    {
        FrameGenPacer pacer;
        pacer.OnUniqueFrameArrived(1'000'000, kFreqHz, FrameGenMode::Off, CadenceMode::Fps60, false);
        if (!Expect(pacer.HasPendingSubFrame(), "Off schedules 1 sub-frame")) return false;
        auto sf = pacer.PopDueSubFrame(1'000'000, kFreqHz);
        if (!Expect(sf.valid && sf.isNewUniqueFrame && std::abs(sf.alpha - 1.0f) < 1e-5f, "Off sub-frame values")) return false;
        if (!Expect(!pacer.HasPendingSubFrame(), "Off queue empty after 1 pop")) return false;
    }

    // 2. 30 FPS 3x FG (30 -> 90 FPS): alphas 1/3, 2/3, 1.0 spaced ~11.11ms apart, sceneCut propagated
    {
        FrameGenPacer pacer;
        const uint64_t t0 = 5'000'000;
        pacer.OnUniqueFrameArrived(t0, kFreqHz, FrameGenMode::InApp3x, CadenceMode::Fps30Locked, true);

        auto s1 = pacer.PopDueSubFrame(t0, kFreqHz);
        if (!Expect(s1.valid && s1.isNewUniqueFrame && s1.isSceneCut && std::abs(s1.alpha - (1.0f / 3.0f)) < 1e-4f, "3x sub-frame 1")) return false;

        // Before 11.11ms: not due yet
        auto early = pacer.PopDueSubFrame(t0 + msToTicks(5.0), kFreqHz, 0.25);
        if (!Expect(!early.valid, "3x sub-frame 2 must wait before target QPC")) return false;

        auto s2 = pacer.PopDueSubFrame(t0 + msToTicks(11.111), kFreqHz, 0.25);
        if (!Expect(s2.valid && !s2.isNewUniqueFrame && s2.isSceneCut && std::abs(s2.alpha - (2.0f / 3.0f)) < 1e-4f, "3x sub-frame 2")) return false;

        auto s3 = pacer.PopDueSubFrame(t0 + msToTicks(22.222), kFreqHz, 0.25);
        if (!Expect(s3.valid && !s3.isNewUniqueFrame && std::abs(s3.alpha - 1.0f) < 1e-4f, "3x sub-frame 3")) return false;
        if (!Expect(!pacer.HasPendingSubFrame(), "3x queue empty after 3 pops")) return false;
    }

    // 3. Early arrival flushes stale remaining sub-frames cleanly
    {
        FrameGenPacer pacer;
        const uint64_t t0 = 10'000'000;
        pacer.OnUniqueFrameArrived(t0, kFreqHz, FrameGenMode::InApp4x, CadenceMode::Fps30Locked, false);
        auto s1 = pacer.PopDueSubFrame(t0, kFreqHz);
        if (!Expect(s1.valid && std::abs(s1.alpha - 0.25f) < 1e-4f, "4x first pop")) return false;

        // Next unique frame arrives early -> resets queue and starts fresh with alpha = 0.25 and isNewUniqueFrame = true
        const uint64_t t1 = t0 + msToTicks(16.667);
        pacer.OnUniqueFrameArrived(t1, kFreqHz, FrameGenMode::InApp4x, CadenceMode::Fps30Locked, false);
        auto fresh1 = pacer.PopDueSubFrame(t1, kFreqHz);
        if (!Expect(fresh1.valid && fresh1.isNewUniqueFrame && std::abs(fresh1.alpha - 0.25f) < 1e-4f, "Early arrival flushes stale queue")) return false;
    }

    return true;
}

bool TestProfileManager() {
    using namespace fb;
    const auto profDir = std::filesystem::temp_directory_path() / "framebridge_profiles_test";
    std::error_code ec;
    std::filesystem::remove_all(profDir, ec);

    // Non-existent / empty dir returns empty list (zero built-in presets)
    if (!Expect(ListProfiles(profDir.wstring()).empty(), "Profiles start empty")) return false;

    // Name sanitization strips traversal and invalid characters
    if (!Expect(SanitizeProfileName("../../Evil:Name*?") == "EvilName", "Sanitize traversal")) return false;
    if (!Expect(SanitizeProfileName("   Halo Infinite - 30fps!  ") == "Halo Infinite - 30fps", "Sanitize valid spacing")) return false;
    if (!Expect(SanitizeProfileName("///...") == "", "Sanitize all-invalid -> empty")) return false;

    AppConfig cfg{};
    cfg.cadence.mode = CadenceMode::Fps30Locked;
    cfg.render.frameGenMode = FrameGenMode::InApp2x;
    cfg.render.fgBackend = FrameGenBackend::DirectMlNeural;
    cfg.render.upscaleMode = UpscaleMode::TemporalSR;
    cfg.render.vibrance = 0.45f;
    cfg.render.rawPassthrough = true;  // Runtime-only: must not persist as true!
    cfg.fxEnabled["Clarity"] = true;
    cfg.fxUniforms["Clarity.ClarityStrength"] = 0.55f;
    cfg.audio.enabled = true;
    cfg.audio.manualDelayMs = 15.0f;

    if (!Expect(SaveProfile(profDir.wstring(), "Halo 30fps", cfg), "SaveProfile 1")) return false;
    cfg.render.frameGenMode = FrameGenMode::InApp4x;
    if (!Expect(SaveProfile(profDir.wstring(), "Alpha Game", cfg), "SaveProfile 2")) return false;

    const auto list = ListProfiles(profDir.wstring());
    if (!Expect(list.size() == 2 && list[0] == "Alpha Game" && list[1] == "Halo 30fps", "ListProfiles alphabetical")) return false;

    AppConfig loaded{};
    if (!Expect(LoadProfile(profDir.wstring(), "Halo 30fps", loaded), "LoadProfile")) return false;
    if (!Expect(loaded.cadence.mode == CadenceMode::Fps30Locked, "Profile cadence")) return false;
    if (!Expect(loaded.render.frameGenMode == FrameGenMode::InApp2x, "Profile frameGenMode")) return false;
    if (!Expect(loaded.render.fgBackend == FrameGenBackend::DirectMlNeural, "Profile fgBackend")) return false;
    if (!Expect(std::abs(loaded.render.vibrance - 0.45f) < 1e-5f, "Profile vibrance")) return false;
    if (!Expect(!loaded.render.rawPassthrough, "rawPassthrough must not persist in profile INI")) return false;
    if (!Expect(loaded.fxEnabled["Clarity"] && std::abs(loaded.fxUniforms["Clarity.ClarityStrength"] - 0.55f) < 1e-5f, "Profile Custom fx")) return false;
    if (!Expect(loaded.audio.enabled && std::abs(loaded.audio.manualDelayMs - 15.0f) < 1e-5f, "Profile Audio")) return false;

    if (!Expect(DeleteProfile(profDir.wstring(), "Halo 30fps"), "DeleteProfile")) return false;
    const auto listAfter = ListProfiles(profDir.wstring());
    if (!Expect(listAfter.size() == 1 && listAfter[0] == "Alpha Game", "ListProfiles after delete")) return false;

    std::filesystem::remove_all(profDir, ec);
    return true;
}

bool TestAudioDelayRing() {
    using namespace fb;
    AudioDelayRing ring;

    // 1. Exact impulse delay at 40 ms (1920 frames @ 48 kHz)
    ring.Reset(48000, 40.0);
    std::vector<float> inBlock(480 * 2, 0.0f);
    std::vector<float> outBlock(480 * 2, 0.0f);
    size_t impulseAt = SIZE_MAX;
    for (size_t blk = 0; blk < 6; ++blk) {
        std::fill(inBlock.begin(), inBlock.end(), 0.0f);
        if (blk == 0) {
            inBlock[0] = 1.0f;
            inBlock[1] = -1.0f;
        }
        ring.PushInterleaved(inBlock.data(), 480);
        ring.PopResampled(outBlock.data(), 480, 40.0, 1.0f, false);
        for (size_t i = 0; i < 480; ++i) {
            if (outBlock[i * 2] > 0.8f) {
                impulseAt = blk * 480 + i;
            }
        }
    }
    if (!Expect(impulseAt == 1920, "AudioDelayRing exact 40ms impulse delay")) return false;
    if (!Expect(ring.Underruns() == 0 && ring.Overruns() == 0, "AudioDelayRing zero xruns on steady stream")) return false;

    // 2. Clock-drift resampler tracks +2083 ppm (481 in vs 480 out per 10 ms)
    ring.Reset(48000, 40.0);
    std::vector<float> fastIn(481 * 2, 0.1f);
    for (int blk = 0; blk < 250; ++blk) {
        ring.PushInterleaved(fastIn.data(), 481);
        ring.PopResampled(outBlock.data(), 480, 40.0, 0.8f, false);
    }
    if (!Expect(ring.EffectiveDelayMs() >= 35.0 && ring.EffectiveDelayMs() <= 45.0, "Drift resampler stabilizes delay")) return false;
    if (!Expect(ring.DriftPct() > 0.05, "Drift resampler increases playback rate for faster producer")) return false;
    if (!Expect(ring.Underruns() == 0 && ring.Overruns() == 0, "Drift resampler avoids xruns")) return false;

    // 3. Smooth delay slew (10 ms -> 35 ms)
    ring.Reset(48000, 10.0);
    std::fill(inBlock.begin(), inBlock.end(), 0.25f);
    for (int blk = 0; blk < 700; ++blk) {
        ring.PushInterleaved(inBlock.data(), 480);
        ring.PopResampled(outBlock.data(), 480, 35.0, 0.85f, false);
    }
    if (!Expect(ring.EffectiveDelayMs() >= 32.0 && ring.EffectiveDelayMs() <= 38.0, "Delay ring slews cleanly to 35 ms")) return false;

    // 4. Mute ramp reaches 0.0 cleanly within 10 ms (480 frames > 5 ms ramp)
    ring.PushInterleaved(inBlock.data(), 480);
    ring.PopResampled(outBlock.data(), 480, 35.0, 0.85f, true);
    if (!Expect(std::abs(outBlock[(480 - 1) * 2]) < 1e-6f, "Mute ramp silences output cleanly")) return false;

    return true;
}

bool TestAutoLipSyncEstimator() {
    using namespace fb;
    LipSyncEstimateInput in{};
    in.autoLipSync = true;
    in.gpuTotalMs = 2.0;

    // Raw passthrough forces 0 auto delay
    in.rawPassthrough = true;
    in.frameGenMode = FrameGenMode::InApp3x;
    in.smoothedUniqueIntervalMs = 33.333;
    double autoPart = -1.0;
    double total = ComputeAutoLipSyncDelayMs(in, &autoPart);
    if (!Expect(std::abs(autoPart) < 1e-6 && std::abs(total) < 1e-6, "Raw passthrough zeroes auto lip-sync")) return false;

    // FG Off without pacer -> GPU latency only
    in.rawPassthrough = false;
    in.frameGenMode = FrameGenMode::Off;
    in.smoothPacerEnabled = false;
    total = ComputeAutoLipSyncDelayMs(in, &autoPart);
    if (!Expect(std::abs(total - 2.0) < 1e-5, "FG Off auto lip-sync equals GPU latency")) return false;

    // FG Off with pacer -> GPU + half pacer target
    in.smoothPacerEnabled = true;
    in.pacerTargetMs = 33.333;
    total = ComputeAutoLipSyncDelayMs(in, &autoPart);
    if (!Expect(std::abs(total - (2.0 + 16.6665)) < 1e-3, "FG Off + pacer auto lip-sync")) return false;

    // FG 2x @ 30 FPS -> unique interval + GPU
    in.frameGenMode = FrameGenMode::InApp2x;
    in.smoothedUniqueIntervalMs = 33.333;
    in.gpuTotalMs = 3.0;
    total = ComputeAutoLipSyncDelayMs(in, &autoPart);
    if (!Expect(std::abs(total - 36.333) < 1e-3, "FG 2x auto lip-sync")) return false;

    // Negative manual trim clamps safely at 0.0
    in.frameGenMode = FrameGenMode::Off;
    in.smoothPacerEnabled = false;
    in.gpuTotalMs = 2.0;
    in.manualDelayMs = -20.0f;
    total = ComputeAutoLipSyncDelayMs(in, &autoPart);
    if (!Expect(std::abs(total) < 1e-6, "Negative manual trim clamps at 0 ms")) return false;

    return true;
}

}  // namespace

int main() {
    if (!TestAvx2LumaMadAccuracyAndSpeed()) {
        return 1;
    }
    if (!TestCadenceEngine()) {
        return 1;
    }
    if (!TestFrameGenPacer()) {
        return 1;
    }
    if (!TestCustomFxParserAndCompiler()) {
        return 1;
    }
    if (!TestAppConfigRoundTrip()) {
        return 1;
    }
    if (!TestSvgIconAtlas()) {
        return 1;
    }
    if (!TestProfileManager()) {
        return 1;
    }
    if (!TestAudioDelayRing()) {
        return 1;
    }
    if (!TestAutoLipSyncEstimator()) {
        return 1;
    }
    std::printf("ALL TESTS PASSED\n");
    return 0;
}
