#include "capture/mf_capture.h"
#include "cadence/luma_mad_avx2.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <avrt.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shlwapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace fb {

namespace {

struct MfLifetime {
    bool ok = false;
    MfLifetime() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) {
            hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
            ok = SUCCEEDED(hr);
        }
    }
};

bool EnsureMfStarted() {
    static MfLifetime s_mf;
    return s_mf.ok;
}

std::string FourCcFromSubtype(const GUID& subtype, PixelFormat& outFmt, bool& outUncompressed) {
    outUncompressed = false;
    outFmt = PixelFormat::Unknown;

    if (subtype == MFVideoFormat_YUY2) {
        outFmt = PixelFormat::YUY2;
        outUncompressed = true;
        return "YUY2";
    }
    if (subtype == MFVideoFormat_NV12) {
        outFmt = PixelFormat::NV12;
        outUncompressed = true;
        return "NV12";
    }
    if (subtype == MFVideoFormat_MJPG) {
        outFmt = PixelFormat::MJPEG;
        outUncompressed = false;
        return "MJPG";
    }
    if (subtype == MFVideoFormat_RGB24) {
        outUncompressed = true;
        return "RGB24";
    }
    if (subtype == MFVideoFormat_RGB32 || subtype == MFVideoFormat_ARGB32) {
        outUncompressed = true;
        return "RGB32";
    }
    if (subtype == MFVideoFormat_UYVY) {
        outUncompressed = true;
        return "UYVY";
    }
    if (subtype == MFVideoFormat_YV12) {
        outUncompressed = true;
        return "YV12";
    }
    if (subtype == MFVideoFormat_I420) {
        outUncompressed = true;
        return "I420";
    }
    if (subtype == MFVideoFormat_H264) {
        return "H264";
    }

    char buf[16]{};
    const uint32_t fcc = subtype.Data1;
    std::snprintf(
        buf, sizeof(buf), "%c%c%c%c",
        static_cast<char>(fcc & 0xFF),
        static_cast<char>((fcc >> 8) & 0xFF),
        static_cast<char>((fcc >> 16) & 0xFF),
        static_cast<char>((fcc >> 24) & 0xFF));
    return std::string(buf);
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string HrHex(HRESULT hr) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string(buf);
}

}  // namespace

class MfCaptureSession::ReaderCallback final : public IMFSourceReaderCallback {
public:
    explicit ReaderCallback(MfCaptureSession* owner) : owner_(owner) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        static const QITAB qit[] = {
            QITABENT(ReaderCallback, IMFSourceReaderCallback),
            {0},
        };
        return QISearch(this, qit, riid, ppv);
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override {
        const ULONG count = static_cast<ULONG>(refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (count == 0) {
            delete this;
        }
        return count;
    }

    void SetStopping(bool s) { stopping_.store(s, std::memory_order_release); }

    STDMETHODIMP OnReadSample(
        HRESULT hrStatus,
        DWORD /*dwStreamIndex*/,
        DWORD dwStreamFlags,
        LONGLONG /*llTimestamp*/,
        IMFSample* pSample) override {
        if (!mmcssSet_) {
            DWORD taskIdx = 0;
            AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);
            mmcssSet_ = true;
        }

        if (stopping_.load(std::memory_order_acquire)) {
            return S_OK;
        }

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);

        if (SUCCEEDED(hrStatus) && pSample && !(dwStreamFlags & MF_SOURCE_READERF_ENDOFSTREAM)) {
            ComPtr<IMFMediaBuffer> buffer;
            if (SUCCEEDED(pSample->ConvertToContiguousBuffer(&buffer)) && buffer) {
                ComPtr<IMF2DBuffer2> buf2d;
                BYTE* dataPtr = nullptr;
                LONG pitch = 0;
                BYTE* bufStart = nullptr;
                DWORD bufLen = 0;
                bool locked2d = false;

                if (SUCCEEDED(buffer.As(&buf2d)) && buf2d) {
                    if (SUCCEEDED(buf2d->Lock2DSize(MF2DBuffer_LockFlags_Read, &dataPtr, &pitch, &bufStart, &bufLen))) {
                        locked2d = true;
                    }
                }

                if (locked2d) {
                    owner_->OnSampleReceived(
                        static_cast<uint64_t>(now.QuadPart),
                        dataPtr,
                        pitch,
                        owner_->activeMode_.width,
                        owner_->activeMode_.height,
                        owner_->activeMode_.format);
                    buf2d->Unlock2D();
                } else {
                    DWORD maxLen = 0;
                    DWORD curLen = 0;
                    if (SUCCEEDED(buffer->Lock(&dataPtr, &maxLen, &curLen)) && dataPtr) {
                        const int32_t nominalPitch = (owner_->activeMode_.format == PixelFormat::YUY2)
                            ? static_cast<int32_t>(owner_->activeMode_.width * 2)
                            : static_cast<int32_t>(owner_->activeMode_.width);
                        owner_->OnSampleReceived(
                            static_cast<uint64_t>(now.QuadPart),
                            dataPtr,
                            nominalPitch,
                            owner_->activeMode_.width,
                            owner_->activeMode_.height,
                            owner_->activeMode_.format);
                        buffer->Unlock();
                    }
                }
            }
        }

        if (!stopping_.load(std::memory_order_acquire) && owner_->sourceReader_) {
            owner_->sourceReader_->ReadSample(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, nullptr, nullptr, nullptr);
        }
        return S_OK;
    }

    STDMETHODIMP OnFlush(DWORD /*dwStreamIndex*/) override { return S_OK; }
    STDMETHODIMP OnEvent(DWORD /*dwStreamIndex*/, IMFMediaEvent* /*pEvent*/) override { return S_OK; }

private:
    ~ReaderCallback() = default;

    MfCaptureSession* owner_ = nullptr;
    std::atomic<long> refCount_{1};
    std::atomic<bool> stopping_{false};
    bool mmcssSet_ = false;
};

bool EnumerateVideoCaptureDevices(std::vector<CaptureDeviceInfo>& outDevices, std::string* outError) {
    outDevices.clear();
    if (!EnsureMfStarted()) {
        if (outError) *outError = "MFStartup failed";
        return false;
    }

    ComPtr<IMFAttributes> attr;
    HRESULT hr = MFCreateAttributes(&attr, 1);
    if (FAILED(hr)) {
        if (outError) *outError = "MFCreateAttributes failed: " + HrHex(hr);
        return false;
    }

    hr = attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    if (FAILED(hr)) {
        if (outError) *outError = "SetGUID failed: " + HrHex(hr);
        return false;
    }

    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    hr = MFEnumDeviceSources(attr.Get(), &activates, &count);
    if (FAILED(hr)) {
        if (outError) *outError = "MFEnumDeviceSources failed: " + HrHex(hr);
        return false;
    }

    for (UINT32 i = 0; i < count; ++i) {
        CaptureDeviceInfo info{};

        WCHAR* namePtr = nullptr;
        UINT32 nameLen = 0;
        if (SUCCEEDED(activates[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &namePtr, &nameLen)) && namePtr) {
            info.friendlyName.assign(namePtr, nameLen);
            CoTaskMemFree(namePtr);
        }

        WCHAR* linkPtr = nullptr;
        UINT32 linkLen = 0;
        if (SUCCEEDED(activates[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &linkPtr, &linkLen)) && linkPtr) {
            info.symbolicLink.assign(linkPtr, linkLen);
            CoTaskMemFree(linkPtr);
        }

        ComPtr<IMFMediaSource> source;
        if (SUCCEEDED(activates[i]->ActivateObject(IID_PPV_ARGS(&source))) && source) {
            ComPtr<IMFAttributes> readerAttr;
            MFCreateAttributes(&readerAttr, 2);
            if (readerAttr) {
                readerAttr->SetUINT32(MF_LOW_LATENCY, TRUE);
                readerAttr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, FALSE);
            }

            ComPtr<IMFSourceReader> reader;
            if (SUCCEEDED(MFCreateSourceReaderFromMediaSource(source.Get(), readerAttr.Get(), &reader)) && reader) {
                for (DWORD typeIdx = 0;; ++typeIdx) {
                    ComPtr<IMFMediaType> mt;
                    hr = reader->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), typeIdx, &mt);
                    if (FAILED(hr)) {
                        break;
                    }

                    GUID subtype{};
                    UINT32 w = 0, h = 0, num = 0, den = 1;
                    mt->GetGUID(MF_MT_SUBTYPE, &subtype);
                    MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &w, &h);
                    MFGetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, &num, &den);

                    CaptureMediaMode mode{};
                    mode.streamIndex = static_cast<uint32_t>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
                    mode.mediaTypeIndex = typeIdx;
                    mode.fourcc = FourCcFromSubtype(subtype, mode.format, mode.isUncompressed);
                    mode.width = w;
                    mode.height = h;
                    mode.fpsNum = num;
                    mode.fpsDen = den ? den : 1;
                    info.modes.push_back(mode);
                }
            }
            source->Shutdown();
        }

        outDevices.push_back(std::move(info));
        activates[i]->Release();
    }
    CoTaskMemFree(activates);
    return true;
}

int SelectPreferredModeIndex(const std::vector<CaptureMediaMode>& modes, bool allowMjpegFallback) {
    int bestIdx = -1;
    int bestScore = -1;

    for (size_t i = 0; i < modes.size(); ++i) {
        const auto& m = modes[i];
        if (!m.isUncompressed && !allowMjpegFallback) {
            continue;
        }
        int score = 0;
        if (m.format == PixelFormat::YUY2) score += 10000;
        else if (m.format == PixelFormat::NV12) score += 8000;
        else if (m.isUncompressed) score += 5000;
        else if (m.format == PixelFormat::MJPEG) score += 1000;

        if (m.width == 1920 && m.height == 1080) score += 2000;
        else if (m.width >= 1920 && m.height >= 1080) score += 1500;
        else if (m.width == 1280 && m.height == 720) score += 500;

        const double fps = m.Fps();
        if (fps >= 59.0 && fps <= 61.0) score += 800;
        else if (fps >= 119.0) score += 900;
        else if (fps >= 29.0) score += 200;

        if (score > bestScore) {
            bestScore = score;
            bestIdx = static_cast<int>(i);
        }
    }
    return bestIdx;
}

MfCaptureSession::MfCaptureSession() {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    qpcFreqMs_ = 1000.0 / static_cast<double>(freq.QuadPart);
    frameEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

MfCaptureSession::~MfCaptureSession() {
    Stop();
    if (frameEvent_) {
        CloseHandle(static_cast<HANDLE>(frameEvent_));
        frameEvent_ = nullptr;
    }
}

bool MfCaptureSession::Start(
    const std::wstring& symbolicLink,
    const CaptureMediaMode& mode,
    const CadenceConfig& cadenceConfig,
    std::string* outError,
    RawSampleHook rawHook) {
    Stop();

    if (!EnsureMfStarted()) {
        if (outError) *outError = "MFStartup failed";
        return false;
    }

    if (mode.format != PixelFormat::YUY2 && mode.format != PixelFormat::NV12) {
        if (outError) {
            *outError = "Selected capture format (" + mode.fourcc + ") is not YUY2 or NV12";
        }
        return false;
    }

    activeMode_ = mode;
    rawHook_ = std::move(rawHook);
    cadence_.Reset();
    cadence_.SetConfig(cadenceConfig);
    {
        std::lock_guard<std::mutex> lk(configMutex_);
        pendingConfig_ = cadenceConfig;
        configDirty_ = false;
    }

    hasPrevCapture_ = false;
    hasLastAccepted_ = false;
    prevQpc_ = 0;
    seqCounter_ = 0;
    mailboxState_.store(0, std::memory_order_release);
    producerIdx_ = 1;
    consumerIdx_ = 2;

    const size_t packedBytes = (mode.format == PixelFormat::YUY2)
        ? static_cast<size_t>(mode.width) * mode.height * 2
        : static_cast<size_t>(mode.width) * mode.height * 3 / 2;

    for (auto& s : slots_) {
        s.data.assign(packedBytes, 0);
        s.width = mode.width;
        s.height = mode.height;
        s.stride = (mode.format == PixelFormat::YUY2) ? (mode.width * 2) : mode.width;
        s.format = mode.format;
    }
    prevCaptureFrame_.assign(packedBytes, 0);
    lastAcceptedFrame_.assign(packedBytes, 0);

    {
        std::lock_guard<std::mutex> lk(telemetryMutex_);
        telemetry_ = CaptureTelemetry{};
        telemetry_.running = true;
        telemetry_.activeFormat = mode.format;
        telemetry_.width = mode.width;
        telemetry_.height = mode.height;
        telemetry_.nominalFps = mode.Fps();
        char desc[96]{};
        std::snprintf(desc, sizeof(desc), "%ux%u @ %.2f Hz (%s)", mode.width, mode.height, mode.Fps(), mode.fourcc.c_str());
        telemetry_.activeFormatDesc = desc;
    }

    ComPtr<IMFAttributes> devAttr;
    HRESULT hr = MFCreateAttributes(&devAttr, 2);
    if (FAILED(hr)) {
        if (outError) *outError = "MFCreateAttributes failed: " + HrHex(hr);
        return false;
    }
    devAttr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    devAttr->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, symbolicLink.c_str());

    hr = MFCreateDeviceSource(devAttr.Get(), &mediaSource_);
    if (FAILED(hr) || !mediaSource_) {
        if (outError) *outError = "MFCreateDeviceSource failed: " + HrHex(hr);
        return false;
    }

    callback_ = new ReaderCallback(this);

    ComPtr<IMFAttributes> readerAttr;
    hr = MFCreateAttributes(&readerAttr, 4);
    if (SUCCEEDED(hr)) {
        readerAttr->SetUINT32(MF_LOW_LATENCY, TRUE);
        readerAttr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, FALSE);
        readerAttr->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, callback_);
    }

    hr = MFCreateSourceReaderFromMediaSource(mediaSource_, readerAttr.Get(), &sourceReader_);
    if (FAILED(hr) || !sourceReader_) {
        if (outError) *outError = "MFCreateSourceReaderFromMediaSource failed: " + HrHex(hr);
        Stop();
        return false;
    }

    ComPtr<IMFMediaType> nativeType;
    hr = sourceReader_->GetNativeMediaType(mode.streamIndex, mode.mediaTypeIndex, &nativeType);
    if (FAILED(hr)) {
        if (outError) *outError = "GetNativeMediaType failed: " + HrHex(hr);
        Stop();
        return false;
    }

    hr = sourceReader_->SetCurrentMediaType(mode.streamIndex, nullptr, nativeType.Get());
    if (FAILED(hr)) {
        if (outError) *outError = "SetCurrentMediaType failed: " + HrHex(hr);
        Stop();
        return false;
    }

    hr = sourceReader_->ReadSample(mode.streamIndex, 0, nullptr, nullptr, nullptr, nullptr);
    if (FAILED(hr)) {
        if (outError) *outError = "Initial ReadSample failed: " + HrHex(hr);
        Stop();
        return false;
    }

    return true;
}

void MfCaptureSession::Stop() {
    if (callback_) {
        callback_->SetStopping(true);
    }
    if (sourceReader_) {
        sourceReader_->Flush(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS));
        sourceReader_->Release();
        sourceReader_ = nullptr;
    }
    if (mediaSource_) {
        mediaSource_->Shutdown();
        mediaSource_->Release();
        mediaSource_ = nullptr;
    }
    if (callback_) {
        callback_->Release();
        callback_ = nullptr;
    }
    rawHook_ = nullptr;
    std::lock_guard<std::mutex> lk(telemetryMutex_);
    telemetry_.running = false;
}

void MfCaptureSession::SetCadenceConfig(const CadenceConfig& cfg) {
    std::lock_guard<std::mutex> lk(configMutex_);
    pendingConfig_ = cfg;
    configDirty_ = true;
}

CadenceConfig MfCaptureSession::GetCadenceConfig() const {
    std::lock_guard<std::mutex> lk(configMutex_);
    return pendingConfig_;
}

void MfCaptureSession::OnSampleReceived(
    uint64_t qpcNow,
    const uint8_t* src,
    int32_t srcPitch,
    uint32_t width,
    uint32_t height,
    PixelFormat fmt) {
    if (!src || width == 0 || height == 0) {
        return;
    }

    {
        std::lock_guard<std::mutex> lk(configMutex_);
        if (configDirty_) {
            cadence_.SetConfig(pendingConfig_);
            configDirty_ = false;
        }
    }

    const double intervalMs = (prevQpc_ != 0)
        ? (static_cast<double>(qpcNow - prevQpc_) * qpcFreqMs_)
        : 0.0;
    prevQpc_ = qpcNow;

    const int32_t packedRowBytes = (fmt == PixelFormat::YUY2)
        ? static_cast<int32_t>(width * 2)
        : static_cast<int32_t>(width);

    double madVsPrev = 255.0;
    double madVsAccepted = 255.0;

    if (fmt == PixelFormat::YUY2) {
        if (hasPrevCapture_) {
            madVsPrev = ComputeYuy2LumaMadStridedAvx2(
                src, srcPitch, prevCaptureFrame_.data(), packedRowBytes, width, height);
        }
        if (hasLastAccepted_) {
            madVsAccepted = ComputeYuy2LumaMadStridedAvx2(
                src, srcPitch, lastAcceptedFrame_.data(), packedRowBytes, width, height);
        }
    } else if (fmt == PixelFormat::NV12) {
        if (hasPrevCapture_) {
            madVsPrev = ComputeNv12LumaMadStridedAvx2(
                src, srcPitch, prevCaptureFrame_.data(), packedRowBytes, width, height);
        }
        if (hasLastAccepted_) {
            madVsAccepted = ComputeNv12LumaMadStridedAvx2(
                src, srcPitch, lastAcceptedFrame_.data(), packedRowBytes, width, height);
        }
    }

    // Helper to copy row-by-row (or single memcpy if contiguous)
    auto copyPacked = [&](uint8_t* dst) {
        if (fmt == PixelFormat::YUY2) {
            if (srcPitch == packedRowBytes) {
                std::memcpy(dst, src, static_cast<size_t>(packedRowBytes) * height);
            } else {
                for (uint32_t y = 0; y < height; ++y) {
                    std::memcpy(dst + static_cast<size_t>(y) * packedRowBytes,
                                src + static_cast<ptrdiff_t>(y) * srcPitch,
                                static_cast<size_t>(packedRowBytes));
                }
            }
        } else if (fmt == PixelFormat::NV12) {
            const uint32_t totalRows = height + height / 2;
            if (srcPitch == packedRowBytes) {
                std::memcpy(dst, src, static_cast<size_t>(packedRowBytes) * totalRows);
            } else {
                for (uint32_t y = 0; y < totalRows; ++y) {
                    std::memcpy(dst + static_cast<size_t>(y) * packedRowBytes,
                                src + static_cast<ptrdiff_t>(y) * srcPitch,
                                static_cast<size_t>(packedRowBytes));
                }
            }
        }
    };

    const CadenceDecision decision = cadence_.Evaluate(madVsPrev, madVsAccepted);

    // Update previous raw capture frame for sliding Auto-Detect / MAD
    copyPacked(prevCaptureFrame_.data());
    hasPrevCapture_ = true;

    if (decision.acceptFrame) {
        FrameSlot& target = slots_[producerIdx_];
        copyPacked(target.data.data());
        target.width = width;
        target.height = height;
        target.stride = static_cast<uint32_t>(packedRowBytes);
        target.format = fmt;
        target.qpcTimestamp = qpcNow;
        target.sequenceId = ++seqCounter_;
        target.madVsLastAccepted = madVsAccepted;

        // Keep reference copy for future MAD comparisons
        std::memcpy(lastAcceptedFrame_.data(), target.data.data(), target.data.size());
        hasLastAccepted_ = true;

        // Wait-free publish to triple-buffer mailbox
        const uint8_t newState = static_cast<uint8_t>((producerIdx_ & 0x03U) | 0x04U);
        const uint8_t prevState = mailboxState_.exchange(newState, std::memory_order_acq_rel);
        producerIdx_ = static_cast<uint8_t>(prevState & 0x03U);

        if (frameEvent_) {
            SetEvent(static_cast<HANDLE>(frameEvent_));
        }
    }

    if (rawHook_) {
        rawHook_(qpcNow, intervalMs, madVsPrev, madVsAccepted, decision.acceptFrame);
    }

    {
        std::lock_guard<std::mutex> lk(telemetryMutex_);
        telemetry_.hasSignal = true;
        if (intervalMs > 0.0) {
            telemetry_.lastIntervalMs = intervalMs;
            if (intervalMs > 22.0) {
                ++telemetry_.usbLateFrames;
            }
            telemetry_.intervalHistoryMs[telemetry_.historyHead] = static_cast<float>(intervalMs);
            telemetry_.historyHead = (telemetry_.historyHead + 1) % telemetry_.intervalHistoryMs.size();
            if (telemetry_.historyCount < telemetry_.intervalHistoryMs.size()) {
                ++telemetry_.historyCount;
            }
            double sum = 0.0;
            for (size_t i = 0; i < telemetry_.historyCount; ++i) {
                sum += telemetry_.intervalHistoryMs[i];
            }
            telemetry_.avgIntervalMs = sum / static_cast<double>(telemetry_.historyCount);
        }
        telemetry_.lastMad = madVsAccepted;
        telemetry_.estimatedUniqueFps = decision.estimatedUniqueFps;
        telemetry_.effectiveMode = decision.effectiveMode;
        telemetry_.totalRawFrames = cadence_.TotalFrames();
        telemetry_.acceptedFrames = cadence_.AcceptedFrames();
        telemetry_.droppedDuplicates = cadence_.DroppedFrames();
        telemetry_.phaseShifts = cadence_.PhaseShifts();
    }
}

const FrameSlot* MfCaptureSession::ConsumeLatestFrame() {
    const uint8_t st = mailboxState_.load(std::memory_order_acquire);
    if ((st & 0x04U) == 0) {
        return nullptr;
    }
    const uint8_t prevState = mailboxState_.exchange(static_cast<uint8_t>(consumerIdx_ & 0x03U), std::memory_order_acq_rel);
    consumerIdx_ = static_cast<uint8_t>(prevState & 0x03U);
    return &slots_[consumerIdx_];
}

CaptureTelemetry MfCaptureSession::GetTelemetry() const {
    std::lock_guard<std::mutex> lk(telemetryMutex_);
    return telemetry_;
}

}  // namespace fb
