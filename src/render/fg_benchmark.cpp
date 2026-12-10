#include "render/fg_benchmark.h"

#include "cadence/frame_gen_pacer.h"

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <vector>

namespace fb {

namespace {

struct QualityMetrics {
    double fullPsnrDb = 0.0;
    double fullMae = 0.0;
    double motionPsnrDb = 0.0;
    double motionMae = 0.0;
    double hudPsnrDb = 0.0;
    double hudMae = 0.0;
};

QualityMetrics ComputeMetrics(const std::vector<uint8_t>& pred, const std::vector<uint8_t>& gt, uint32_t w, uint32_t h) {
    QualityMetrics q{};
    if (pred.size() != gt.size() || pred.size() != static_cast<size_t>(w) * h * 4) return q;

    double fullSq = 0.0, fullAbs = 0.0;
    uint64_t fullCnt = 0;

    double motSq = 0.0, motAbs = 0.0;
    uint64_t motCnt = 0;

    double hudSq = 0.0, hudAbs = 0.0;
    uint64_t hudCnt = 0;

    const uint32_t motY0 = (h * 12u) / 100u;
    const uint32_t motY1 = (h * 75u) / 100u;
    const uint32_t hudX0 = (w * 77u) / 100u;
    const uint32_t hudX1 = (w * 95u) / 100u;
    const uint32_t hudY0 = (h * 79u) / 100u;
    const uint32_t hudY1 = (h * 92u) / 100u;

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            double pixSq = 0.0;
            double pixAbs = 0.0;
            for (int c = 0; c < 3; ++c) {
                const double d = static_cast<double>(pred[idx + c]) - static_cast<double>(gt[idx + c]);
                pixSq += d * d;
                pixAbs += std::abs(d);
            }
            fullSq += pixSq;
            fullAbs += pixAbs;
            fullCnt += 3;

            if (y >= motY0 && y < motY1) {
                motSq += pixSq;
                motAbs += pixAbs;
                motCnt += 3;
            }
            if (x >= hudX0 && x < hudX1 && y >= hudY0 && y < hudY1) {
                hudSq += pixSq;
                hudAbs += pixAbs;
                hudCnt += 3;
            }
        }
    }

    auto toPsnr = [](double mse) -> double {
        if (mse <= 1e-6) return 99.99;
        return 10.0 * std::log10((255.0 * 255.0) / mse);
    };

    if (fullCnt > 0) {
        q.fullMae = fullAbs / static_cast<double>(fullCnt);
        q.fullPsnrDb = toPsnr(fullSq / static_cast<double>(fullCnt));
    }
    if (motCnt > 0) {
        q.motionMae = motAbs / static_cast<double>(motCnt);
        q.motionPsnrDb = toPsnr(motSq / static_cast<double>(motCnt));
    }
    if (hudCnt > 0) {
        q.hudMae = hudAbs / static_cast<double>(hudCnt);
        q.hudPsnrDb = toPsnr(hudSq / static_cast<double>(hudCnt));
    }
    return q;
}

double Percentile(std::vector<double> vals, double p) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    const size_t idx = (std::min)(vals.size() - 1, static_cast<size_t>(p * static_cast<double>(vals.size() - 1)));
    return vals[idx];
}

double Mean(const std::vector<double>& vals) {
    if (vals.empty()) return 0.0;
    double sum = 0.0;
    for (double v : vals) sum += v;
    return sum / static_cast<double>(vals.size());
}

struct ModeBenchResult {
    std::string name;
    bool executed = false;
    QualityMetrics quality{};
    double avgFlowMs = 0.0;
    double p95FlowMs = 0.0;
    double avgTsrMs = 0.0;
    double p95TsrMs = 0.0;
    double avgFgMs = 0.0;
    double p95FgMs = 0.0;
};

ModeBenchResult EvaluateMode(
    D3D12Context& d3d,
    const std::string& label,
    FrameGenMode fgMode,
    FrameGenBackend backend,
    const std::vector<std::vector<uint8_t>>& oddGtFrames,
    uint32_t gtW,
    uint32_t gtH,
    uint32_t totalSteps) {
    ModeBenchResult res{};
    res.name = label;
    res.executed = true;

    d3d.WaitForGpu();
    d3d.ResetMotionHistory();

    RenderSettings s{};
    s.rawPassthrough = false;
    s.testPattern = true;
    s.enablePostFx = false;
    s.enableCas = false;
    s.aspectMode = AspectRatioMode::Fit16x9;
    s.upscaleMode = UpscaleMode::EdgeAdaptive;
    s.frameGenMode = fgMode;
    s.fgBackend = backend;
    s.fgHudMask = true;

    const std::vector<FxEffectDesc> noFx;
    std::vector<uint8_t> predBuf;
    std::vector<double> fullPsnrs, motPsnrs, hudPsnrs, fullMaes, motMaes, hudMaes;
    std::vector<double> flowMs, tsrMs, fgMs;

    // Feed even frames t = 0, 2, 4, ... (30 Hz capture) and evaluate midpoint alpha = 0.5 against odd ground truth
    for (uint32_t evenIdx = 0; evenIdx + 1 < totalSteps; evenIdx += 2) {
        const float tSec = static_cast<float>(evenIdx) / 60.0f;
        const float alpha = (fgMode == FrameGenMode::Off) ? 1.0f : 0.5f;

        d3d.BeginFrame();
        d3d.RenderVideoAndUi(nullptr, s, noFx, tSec, false, alpha, true, false);
        d3d.EndFrame(PresentSyncMode::AllowTearing);

        // Flush a dummy frame so timestamps resolve into telemetry
        const auto tel = d3d.GetTelemetry();
        if (evenIdx >= 6) {
            flowMs.push_back(tel.gpuOpticalFlowMs);
            tsrMs.push_back(tel.gpuTsrPassMs);
            fgMs.push_back(tel.gpuFrameGenMs);

            const uint32_t gtSlot = (evenIdx - 1) / 2;  // F_{evenIdx-1} between F_{evenIdx-2} and F_{evenIdx}
            if (fgMode == FrameGenMode::Off) {
                // Baseline sample-and-hold uses previous even frame (evenIdx - 2) vs F_{evenIdx-1}
                // Wait: after feeding F_{evenIdx}, compare current scaledSdr against GT[evenIdx + 1]
                const uint32_t nextGtSlot = evenIdx / 2;
                if (nextGtSlot < oddGtFrames.size()) {
                    uint32_t rw = 0, rh = 0;
                    if (d3d.ReadbackScaledSdr(predBuf, rw, rh) && rw == gtW && rh == gtH) {
                        const auto m = ComputeMetrics(predBuf, oddGtFrames[nextGtSlot], gtW, rh);
                        fullPsnrs.push_back(m.fullPsnrDb);
                        motPsnrs.push_back(m.motionPsnrDb);
                        hudPsnrs.push_back(m.hudPsnrDb);
                        fullMaes.push_back(m.fullMae);
                        motMaes.push_back(m.motionMae);
                        hudMaes.push_back(m.hudMae);
                    }
                }
            } else if (gtSlot < oddGtFrames.size()) {
                uint32_t rw = 0, rh = 0;
                if (d3d.ReadbackScaledSdr(predBuf, rw, rh) && rw == gtW && rh == gtH) {
                    const auto m = ComputeMetrics(predBuf, oddGtFrames[gtSlot], gtW, rh);
                    fullPsnrs.push_back(m.fullPsnrDb);
                    motPsnrs.push_back(m.motionPsnrDb);
                    hudPsnrs.push_back(m.hudPsnrDb);
                    fullMaes.push_back(m.fullMae);
                    motMaes.push_back(m.motionMae);
                    hudMaes.push_back(m.hudMae);
                }
            }
        }
    }

    // Read final slot timestamps cleanly
    d3d.WaitForGpu();
    for (int k = 0; k < 3; ++k) {
        d3d.BeginFrame();
        ImGui::EndFrame();
        const auto tel = d3d.GetTelemetry();
        if (k == 2) {
            if (flowMs.empty()) flowMs.push_back(tel.gpuOpticalFlowMs);
            if (tsrMs.empty()) tsrMs.push_back(tel.gpuTsrPassMs);
            if (fgMs.empty()) fgMs.push_back(tel.gpuFrameGenMs);
        }
    }

    res.quality.fullPsnrDb = Mean(fullPsnrs);
    res.quality.motionPsnrDb = Mean(motPsnrs);
    res.quality.hudPsnrDb = Mean(hudPsnrs);
    res.quality.fullMae = Mean(fullMaes);
    res.quality.motionMae = Mean(motMaes);
    res.quality.hudMae = Mean(hudMaes);

    res.avgFlowMs = Mean(flowMs);
    res.p95FlowMs = Percentile(flowMs, 0.95);
    res.avgTsrMs = Mean(tsrMs);
    res.p95TsrMs = Percentile(tsrMs, 0.95);
    res.avgFgMs = Mean(fgMs);
    res.p95FgMs = Percentile(fgMs, 0.95);
    return res;
}

}  // namespace

bool RunBackendFgBenchmark(
    D3D12Context& d3d,
    const std::wstring& logFilePath,
    std::string* outSummary) {
    constexpr uint32_t kTotalSteps = 24;

    RenderSettings gtSettings{};
    gtSettings.rawPassthrough = false;
    gtSettings.testPattern = true;
    gtSettings.enablePostFx = false;
    gtSettings.enableCas = false;
    gtSettings.aspectMode = AspectRatioMode::Fit16x9;
    gtSettings.upscaleMode = UpscaleMode::EdgeAdaptive;
    gtSettings.frameGenMode = FrameGenMode::Off;

    const std::vector<FxEffectDesc> noFx;
    std::vector<std::vector<uint8_t>> oddGtFrames(kTotalSteps / 2);
    uint32_t gtW = 0, gtH = 0;

    // Step 1: Capture exact odd ground-truth frames (1, 3, 5, ..., 23) at 60 Hz reference timeline
    for (uint32_t i = 0; i < kTotalSteps; ++i) {
        if ((i % 2) == 0) continue;
        const float tSec = static_cast<float>(i) / 60.0f;
        d3d.BeginFrame();
        d3d.RenderVideoAndUi(nullptr, gtSettings, noFx, tSec, false, 1.0f, true, false);
        d3d.EndFrame(PresentSyncMode::AllowTearing);

        uint32_t rw = 0, rh = 0;
        std::vector<uint8_t> buf;
        if (!d3d.ReadbackScaledSdr(buf, rw, rh)) {
            if (outSummary) *outSummary = "Benchmark failed: ReadbackScaledSdr returned false";
            return false;
        }
        gtW = rw;
        gtH = rh;
        oddGtFrames[i / 2] = std::move(buf);
    }

    // Step 2: Evaluate Baseline vs HLSL Flow v2 vs DirectML Neural (if loaded)
    const auto baseRes = EvaluateMode(
        d3d, "Baseline (No FG Hold)", FrameGenMode::Off, FrameGenBackend::HlslFlowV2,
        oddGtFrames, gtW, gtH, kTotalSteps);

    const auto hlslRes = EvaluateMode(
        d3d, "HLSL Flow v2 (2x FG)", FrameGenMode::InApp2x, FrameGenBackend::HlslFlowV2,
        oddGtFrames, gtW, gtH, kTotalSteps);

    const auto telAfterInit = d3d.GetTelemetry();
    ModeBenchResult dmlRes{};
    dmlRes.name = "DirectML Neural (RIFE)";
    if (telAfterInit.dmlModelReady) {
        dmlRes = EvaluateMode(
            d3d, "DirectML Neural (RIFE 2x)", FrameGenMode::InApp2x, FrameGenBackend::DirectMlNeural,
            oddGtFrames, gtW, gtH, kTotalSteps);
    }

    // Step 3: FrameGenPacer sub-frame cadence uniformity verification (300 frames across 2x/3x/4x)
    auto measurePacer = [](FrameGenMode mode, uint32_t mult) {
        FrameGenPacer pacer;
        constexpr double kFreqHz = 10'000'000.0;
        const double nominalStepMs = 33.3333 / static_cast<double>(mult);
        std::vector<double> errs;
        uint64_t t = 1'000'000;
        uint64_t prevOut = 0;
        for (int f = 0; f < 100; ++f) {
            const uint64_t arrivalJitter = static_cast<uint64_t>(((f % 3) - 1) * 800);  // +/- 0.08ms jitter
            pacer.OnUniqueFrameArrived(t + arrivalJitter, kFreqHz, mode, CadenceMode::Fps30Locked, false);
            for (uint32_t k = 0; k < mult; ++k) {
                const uint64_t nextQ = pacer.NextTargetQpc();
                auto sf = pacer.PopDueSubFrame(nextQ, kFreqHz, 0.0);
                if (sf.valid) {
                    if (prevOut != 0) {
                        const double dtMs = (static_cast<double>(sf.targetQpc - prevOut) * 1000.0) / kFreqHz;
                        errs.push_back(std::abs(dtMs - nominalStepMs));
                    }
                    prevOut = sf.targetQpc;
                }
            }
            t += static_cast<uint64_t>(0.0333333 * kFreqHz);
        }
        return std::pair<double, double>{Percentile(errs, 0.95), Percentile(errs, 0.99)};
    };
    const auto p2 = measurePacer(FrameGenMode::InApp2x, 2);
    const auto p3 = measurePacer(FrameGenMode::InApp3x, 3);
    const auto p4 = measurePacer(FrameGenMode::InApp4x, 4);

    // Step 4: Write plain-text report to tests/fg_benchmark.log
    std::error_code ec;
    const auto parentDir = std::filesystem::path(logFilePath).parent_path();
    if (!parentDir.empty()) {
        std::filesystem::create_directories(parentDir, ec);
    }

    const std::time_t nowT = std::time(nullptr);
    std::tm tmBuf{};
    localtime_s(&tmBuf, &nowT);
    char timeStr[64]{};
    std::strftime(timeStr, sizeof(timeStr), "%Y-%m-%d %H:%M:%S", &tmBuf);

    std::ostringstream ss;
    ss << "========================================================================\n";
    ss << "  Frame Generation Quality & Pacing Benchmark Report\n";
    ss << "  Timestamp : " << timeStr << "\n";
    ss << "  Adapter   : " << telAfterInit.adapterName << "\n";
    ss << "  Resolution: " << gtW << "x" << gtH << " (Synthetic 60->30->60 Drop-Odd Reference)\n";
    ss << "  DML Status: " << telAfterInit.dmlStatus << "\n";
    ss << "========================================================================\n\n";

    auto printRow = [&](const ModeBenchResult& r) {
        if (!r.executed) {
            ss << std::left << std::setw(26) << r.name << " | SKIPPED (model/DLL not installed)\n";
            return;
        }
        ss << std::fixed << std::setprecision(2)
           << std::left << std::setw(26) << r.name
           << " | Full PSNR: " << std::setw(5) << r.quality.fullPsnrDb << " dB (MAE " << std::setw(5) << r.quality.fullMae << ")"
           << " | Moving PSNR: " << std::setw(5) << r.quality.motionPsnrDb << " dB"
           << " | HUD PSNR: " << std::setw(5) << r.quality.hudPsnrDb << " dB\n";
    };

    ss << "[Quality Comparison vs. Ground-Truth Odd Frames]\n";
    printRow(baseRes);
    printRow(hlslRes);
    printRow(dmlRes);
    ss << "\n[GPU Pass Timings (ms)]\n";
    ss << std::fixed << std::setprecision(3)
       << "  HLSL Flow v2 -> Flow: avg " << hlslRes.avgFlowMs << " ms (p95 " << hlslRes.p95FlowMs << " ms)"
       << " | 2D-TSR/Edge: avg " << hlslRes.avgTsrMs << " ms"
       << " | FG Synth: avg " << hlslRes.avgFgMs << " ms (p95 " << hlslRes.p95FgMs << " ms)\n";
    if (dmlRes.executed) {
        ss << std::fixed << std::setprecision(3)
           << "  DirectML RIFE -> Async Neural FG + 1440p Unpack: avg " << dmlRes.avgFgMs
           << " ms (p95 " << dmlRes.p95FgMs << " ms)\n";
    }
    ss << "\n[FrameGenPacer Cadence Jitter vs Ideal (30 Hz source, ms)]\n";
    ss << std::fixed << std::setprecision(4)
       << "  2x (60 FPS) -> p95 err: " << p2.first << " ms | p99 err: " << p2.second << " ms\n"
       << "  3x (90 FPS) -> p95 err: " << p3.first << " ms | p99 err: " << p3.second << " ms\n"
       << "  4x (120FPS) -> p95 err: " << p4.first << " ms | p99 err: " << p4.second << " ms\n\n";

    std::ofstream logOut(logFilePath, std::ios::trunc);
    if (!logOut.is_open()) {
        if (outSummary) *outSummary = "Benchmark failed: cannot open output log file";
        return false;
    }
    logOut << ss.str();
    logOut.close();

    if (outSummary) {
        std::ostringstream sum;
        sum << std::fixed << std::setprecision(2)
            << "Base=" << baseRes.quality.fullPsnrDb << "dB"
            << " | HLSL_v2=" << hlslRes.quality.fullPsnrDb << "dB (HUD=" << hlslRes.quality.hudPsnrDb << "dB, "
            << std::setprecision(3) << hlslRes.avgFlowMs << "+" << hlslRes.avgFgMs << "ms)";
        if (dmlRes.executed) {
            sum << std::setprecision(2)
                << " | DML=" << dmlRes.quality.fullPsnrDb << "dB (HUD=" << dmlRes.quality.hudPsnrDb << "dB, "
                << std::setprecision(3) << dmlRes.avgFgMs << "ms)";
        }
        *outSummary = sum.str();
    }
    return true;
}

}  // namespace fb
