#include "audio/wasapi_passthrough.h"
#include "capture/mf_capture.h"

#include <Windows.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

double Percentile(std::vector<double>& sorted, double pct) {
    if (sorted.empty()) return 0.0;
    const double idx = pct * static_cast<double>(sorted.size() - 1);
    const size_t lo = static_cast<size_t>(idx);
    const size_t hi = (std::min)(lo + 1, sorted.size() - 1);
    const double t = idx - static_cast<double>(lo);
    return sorted[lo] * (1.0 - t) + sorted[hi] * t;
}

void PrintDevices(const std::vector<fb::CaptureDeviceInfo>& devices) {
    std::printf("Found %zu video capture device(s):\n", devices.size());
    for (size_t i = 0; i < devices.size(); ++i) {
        const auto& d = devices[i];
        const std::string name = WideToUtf8(d.friendlyName);
        const std::string link = WideToUtf8(d.symbolicLink);
        const bool isMs2131 = (link.find("345f") != std::string::npos || link.find("345F") != std::string::npos) &&
                              (link.find("2131") != std::string::npos);
        std::printf("\n[%zu] %s%s\n", i, name.c_str(), isMs2131 ? "  <-- MacroSilicon MS2131 (VID_345F&PID_2131)" : "");
        std::printf("    Link: %s\n", link.c_str());

        const int pref = fb::SelectPreferredModeIndex(d.modes, true);
        for (size_t m = 0; m < d.modes.size(); ++m) {
            const auto& md = d.modes[m];
            std::printf("    %s mode[%2zu]: %-5s %4ux%-4u @ %6.2f fps (%s)\n",
                        (static_cast<int>(m) == pref) ? "*" : " ",
                        m,
                        md.fourcc.c_str(),
                        md.width,
                        md.height,
                        md.Fps(),
                        md.isUncompressed ? "Uncompressed" : "Compressed");
        }
    }
}

void PrintAudioEndpoints(
    const std::vector<fb::AudioEndpointInfo>& inputs,
    const std::vector<fb::AudioEndpointInfo>& outputs) {
    std::printf("\nFound %zu audio capture (input) endpoint(s):\n", inputs.size());
    for (size_t i = 0; i < inputs.size(); ++i) {
        std::printf("  [%zu]%s %s\n", i, inputs[i].isDefault ? " *" : "  ",
                    WideToUtf8(inputs[i].friendlyName).c_str());
        std::printf("       ID: %s\n", WideToUtf8(inputs[i].id).c_str());
    }
    std::printf("\nFound %zu audio render (output) endpoint(s):\n", outputs.size());
    for (size_t i = 0; i < outputs.size(); ++i) {
        std::printf("  [%zu]%s %s\n", i, outputs[i].isDefault ? " *" : "  ",
                    WideToUtf8(outputs[i].friendlyName).c_str());
        std::printf("       ID: %s\n", WideToUtf8(outputs[i].id).c_str());
    }
}

}  // namespace

int main(int argc, char** argv) {
    bool doList = false;
    bool doListAudio = false;
    bool doR1 = false;
    int seconds = 5;
    int deviceIdx = -1;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--list") == 0) {
            doList = true;
        } else if (std::strcmp(argv[i], "--list-audio") == 0) {
            doListAudio = true;
        } else if (std::strcmp(argv[i], "--benchmark-r1") == 0) {
            doR1 = true;
        } else if (std::strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) {
            seconds = std::atoi(argv[++i]);
            if (seconds < 1) seconds = 1;
        } else if (std::strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
            deviceIdx = std::atoi(argv[++i]);
        }
    }

    if (!doList && !doListAudio && !doR1) {
        doList = true;
    }

    std::vector<fb::CaptureDeviceInfo> devices;
    std::string err;
    if ((doList || doR1) && !fb::EnumerateVideoCaptureDevices(devices, &err)) {
        std::fprintf(stderr, "ERROR enumerating devices: %s\n", err.c_str());
        return 1;
    }

    if (doList) {
        PrintDevices(devices);
    }

    if (doListAudio) {
        std::vector<fb::AudioEndpointInfo> inEps, outEps;
        std::string audErr;
        if (!fb::EnumerateAudioEndpoints(inEps, outEps, &audErr)) {
            std::fprintf(stderr, "ERROR enumerating audio endpoints: %s\n", audErr.c_str());
            return 1;
        }
        PrintAudioEndpoints(inEps, outEps);
    }

    if (!doR1) {
        return 0;
    }

    if (devices.empty()) {
        std::fprintf(stderr, "ERROR: No video capture devices found for R1 benchmark.\n");
        return 1;
    }

    if (deviceIdx < 0) {
        deviceIdx = 0;
        for (size_t i = 0; i < devices.size(); ++i) {
            const std::string link = WideToUtf8(devices[i].symbolicLink);
            if (link.find("345f") != std::string::npos || link.find("345F") != std::string::npos) {
                deviceIdx = static_cast<int>(i);
                break;
            }
        }
    }

    if (deviceIdx < 0 || static_cast<size_t>(deviceIdx) >= devices.size()) {
        std::fprintf(stderr, "ERROR: Invalid device index %d.\n", deviceIdx);
        return 1;
    }

    const auto& dev = devices[static_cast<size_t>(deviceIdx)];
    int modeIdx = fb::SelectPreferredModeIndex(dev.modes, false);
    if (modeIdx < 0) {
        modeIdx = fb::SelectPreferredModeIndex(dev.modes, true);
        if (modeIdx >= 0 && !dev.modes[static_cast<size_t>(modeIdx)].isUncompressed) {
            std::fprintf(stderr, "WARNING: No uncompressed YUY2/NV12 modes found; card only offers %s.\n",
                         dev.modes[static_cast<size_t>(modeIdx)].fourcc.c_str());
            return 2;
        }
    }

    if (modeIdx < 0) {
        std::fprintf(stderr, "ERROR: Device has no supported modes.\n");
        return 1;
    }

    const auto& mode = dev.modes[static_cast<size_t>(modeIdx)];
    std::printf("\n=== R1 Benchmark: %s ===\n", WideToUtf8(dev.friendlyName).c_str());
    std::printf("Selected mode: %s %ux%u @ %.2f Hz (%s)\n",
                mode.fourcc.c_str(), mode.width, mode.height, mode.Fps(),
                mode.isUncompressed ? "Uncompressed" : "Compressed");

    std::vector<double> intervalsMs;
    std::vector<double> mads;
    intervalsMs.reserve(static_cast<size_t>(seconds) * 70);
    mads.reserve(static_cast<size_t>(seconds) * 70);
    std::mutex dataMutex;

    fb::MfCaptureSession session;
    fb::CadenceConfig cfg{};
    cfg.mode = fb::CadenceMode::Fps60;  // accept all to measure raw wire timing

    const bool started = session.Start(
        dev.symbolicLink,
        mode,
        cfg,
        &err,
        [&](uint64_t /*qpcNow*/, double intervalMs, double madVsPrev, double /*madVsAccepted*/, bool /*accepted*/) {
            std::lock_guard<std::mutex> lk(dataMutex);
            if (intervalMs > 0.0) {
                intervalsMs.push_back(intervalMs);
            }
            if (madVsPrev < 254.0) {
                mads.push_back(madVsPrev);
            }
        });

    if (!started) {
        std::fprintf(stderr, "ERROR starting capture: %s\n", err.c_str());
        return 1;
    }

    std::printf("Capturing for %d seconds...\n", seconds);
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    session.Stop();

    std::lock_guard<std::mutex> lk(dataMutex);
    std::printf("Received %zu frame intervals.\n", intervalsMs.size());
    if (!intervalsMs.empty()) {
        std::sort(intervalsMs.begin(), intervalsMs.end());
        const double minV = intervalsMs.front();
        const double p50 = Percentile(intervalsMs, 0.50);
        const double p95 = Percentile(intervalsMs, 0.95);
        const double p99 = Percentile(intervalsMs, 0.99);
        const double maxV = intervalsMs.back();
        const double jitterHalfRange = (std::max)(std::abs(p95 - p50), std::abs(p50 - minV));
        std::printf("Arrival Interval (ms): min=%.3f  p50=%.3f  p95=%.3f  p99=%.3f  max=%.3f\n",
                    minV, p50, p95, p99, maxV);
        std::printf("Gate R1 (p95-p50 spread): %.3f ms (target <= 1.500 ms) -> %s\n",
                    jitterHalfRange, (jitterHalfRange <= 1.5) ? "PASS" : "HIGH JITTER - ENABLE PACER");
    }

    if (!mads.empty()) {
        double sumMad = 0.0;
        double minMad = mads.front();
        double maxMad = mads.front();
        for (double v : mads) {
            sumMad += v;
            if (v < minMad) minMad = v;
            if (v > maxMad) maxMad = v;
        }
        const double meanMad = sumMad / static_cast<double>(mads.size());
        std::printf("Raw Luma MAD (0..255): min=%.4f  mean=%.4f  max=%.4f\n", minMad, meanMad, maxMad);
        std::printf("Recommended Adaptive Threshold (2.5x max idle noise): %.4f\n", maxMad * 2.5);
    }

    return 0;
}
