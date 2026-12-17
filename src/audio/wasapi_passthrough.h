#pragma once

#include "audio/audio_delay_ring.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fb {

struct AudioEndpointInfo {
    std::wstring id;
    std::wstring friendlyName;
    bool isDefault = false;
};

struct AudioTelemetry {
    bool running = false;
    bool active = false;
    uint32_t sampleRate = 48000;
    double bufferMs = 0.0;
    double autoDelayMs = 0.0;
    double effectiveDelayMs = 0.0;
    double driftPct = 0.0;
    float peakL = 0.0f;
    float peakR = 0.0f;
    uint64_t underruns = 0;
    uint64_t overruns = 0;
    std::string status;
};

/// Enumerates active WASAPI capture (input) and render (output) endpoints.
bool EnumerateAudioEndpoints(
    std::vector<AudioEndpointInfo>& outInputs,
    std::vector<AudioEndpointInfo>& outOutputs,
    std::string* outError = nullptr);

/// Picks the best matching HDMI/UVC audio input endpoint for the active video capture device, or -1 if none match.
int PickDefaultAudioInput(
    const std::vector<AudioEndpointInfo>& inputs,
    const std::wstring& videoDeviceFriendlyName);

class WasapiPassthrough {
public:
    WasapiPassthrough() = default;
    ~WasapiPassthrough();

    WasapiPassthrough(const WasapiPassthrough&) = delete;
    WasapiPassthrough& operator=(const WasapiPassthrough&) = delete;

    /// Starts low-latency WASAPI passthrough. `inputId` must be a valid capture endpoint ID;
    /// `outputId` may be empty to use the system default console render endpoint.
    bool Start(const std::wstring& inputId, const std::wstring& outputId, std::string* outError = nullptr);
    void Stop();

    void SetTargetDelayMs(double totalDelayMs, double autoPartMs);
    void SetVolumeAndMute(float volume, bool muted);

    bool IsRunning() const { return running_.load(std::memory_order_acquire); }
    AudioTelemetry GetTelemetry() const;

private:
    void WorkerMain(std::wstring inputId, std::wstring outputId, void* initEvent, bool* outInitOk, std::string* outInitErr);
    void UpdateTelemetry(const AudioTelemetry& snap);

    std::atomic<bool> running_{false};
    std::atomic<double> targetDelayMs_{10.0};
    std::atomic<double> autoPartMs_{0.0};
    std::atomic<float> volume_{0.85f};
    std::atomic<bool> muted_{false};

    void* stopEvent_ = nullptr;
    std::thread worker_;
    AudioDelayRing ring_;

    mutable std::mutex telemetryMutex_;
    AudioTelemetry telemetry_{};
};

}  // namespace fb
