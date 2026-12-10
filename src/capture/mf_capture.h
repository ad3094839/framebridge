#pragma once

#include "cadence/cadence_engine.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

struct IMFMediaSource;
struct IMFSourceReader;

namespace fb {

enum class PixelFormat : uint8_t {
    Unknown = 0,
    YUY2 = 1,
    NV12 = 2,
    MJPEG = 3,
};

struct CaptureMediaMode {
    uint32_t streamIndex = 0;
    uint32_t mediaTypeIndex = 0;
    std::string fourcc;
    PixelFormat format = PixelFormat::Unknown;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fpsNum = 0;
    uint32_t fpsDen = 1;
    bool isUncompressed = false;

    double Fps() const {
        return (fpsDen > 0) ? (static_cast<double>(fpsNum) / static_cast<double>(fpsDen)) : 0.0;
    }
};

struct CaptureDeviceInfo {
    std::wstring friendlyName;
    std::wstring symbolicLink;
    std::vector<CaptureMediaMode> modes;
};

struct FrameSlot {
    std::vector<uint8_t> data;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    PixelFormat format = PixelFormat::Unknown;
    uint64_t qpcTimestamp = 0;
    uint64_t sequenceId = 0;
    double madVsLastAccepted = 0.0;
};

struct CaptureTelemetry {
    bool running = false;
    bool hasSignal = false;
    std::string activeFormatDesc;
    PixelFormat activeFormat = PixelFormat::Unknown;
    uint32_t width = 0;
    uint32_t height = 0;
    double nominalFps = 0.0;
    double lastIntervalMs = 0.0;
    double avgIntervalMs = 0.0;
    double lastMad = 0.0;
    double estimatedUniqueFps = 0.0;
    CadenceMode effectiveMode = CadenceMode::Fps60;
    uint64_t totalRawFrames = 0;
    uint64_t acceptedFrames = 0;
    uint64_t droppedDuplicates = 0;
    uint64_t phaseShifts = 0;
    uint64_t usbLateFrames = 0;
    std::array<float, 120> intervalHistoryMs{};
    size_t historyCount = 0;
    size_t historyHead = 0;
};

/// Enumerates all Media Foundation video capture devices and their native media types.
bool EnumerateVideoCaptureDevices(std::vector<CaptureDeviceInfo>& outDevices, std::string* outError = nullptr);

/// Picks the best low-latency uncompressed 1080p60 mode (YUY2 preferred, then NV12, then highest).
int SelectPreferredModeIndex(const std::vector<CaptureMediaMode>& modes, bool allowMjpegFallback = true);

class MfCaptureSession {
public:
    MfCaptureSession();
    ~MfCaptureSession();

    MfCaptureSession(const MfCaptureSession&) = delete;
    MfCaptureSession& operator=(const MfCaptureSession&) = delete;

    /// Optional raw callback invoked on the capture thread for every incoming sample (used by xbox_probe).
    using RawSampleHook = std::function<void(uint64_t qpcNow, double intervalMs, double madVsPrev, double madVsAccepted, bool accepted)>;

    bool Start(
        const std::wstring& symbolicLink,
        const CaptureMediaMode& mode,
        const CadenceConfig& cadenceConfig,
        std::string* outError = nullptr,
        RawSampleHook rawHook = nullptr);

    void Stop();

    void SetCadenceConfig(const CadenceConfig& cfg);
    CadenceConfig GetCadenceConfig() const;

    /// Waitable event signaled when a new accepted unique frame is placed into the mailbox.
    void* FrameEventHandle() const { return frameEvent_; }

    /// Wait-free triple-buffer consume: returns pointer to latest accepted frame slot if a new frame arrived.
    const FrameSlot* ConsumeLatestFrame();

    CaptureTelemetry GetTelemetry() const;

private:
    class ReaderCallback;
    friend class ReaderCallback;

    void OnSampleReceived(
        uint64_t qpcNow,
        const uint8_t* src,
        int32_t srcPitch,
        uint32_t width,
        uint32_t height,
        PixelFormat fmt);

    IMFMediaSource* mediaSource_ = nullptr;
    IMFSourceReader* sourceReader_ = nullptr;
    ReaderCallback* callback_ = nullptr;
    void* frameEvent_ = nullptr;  // Win32 auto-reset HANDLE

    CaptureMediaMode activeMode_{};
    RawSampleHook rawHook_;

    // Cadence & MAD state (accessed on capture callback thread, protected by configMutex_ for config updates)
    mutable std::mutex configMutex_;
    CadenceConfig pendingConfig_{};
    bool configDirty_ = false;
    CadenceEngine cadence_;
    std::vector<uint8_t> prevCaptureFrame_;
    std::vector<uint8_t> lastAcceptedFrame_;
    bool hasPrevCapture_ = false;
    bool hasLastAccepted_ = false;
    uint64_t prevQpc_ = 0;
    double qpcFreqMs_ = 0.0;

    // Wait-free triple-buffer mailbox
    std::array<FrameSlot, 3> slots_{};
    std::atomic<uint8_t> mailboxState_{0};  // bits 0..1 = slot index, bit 2 (0x04) = fresh flag
    uint8_t producerIdx_ = 1;
    uint8_t consumerIdx_ = 2;
    uint64_t seqCounter_ = 0;

    // Telemetry snapshot
    mutable std::mutex telemetryMutex_;
    CaptureTelemetry telemetry_{};
};

}  // namespace fb
