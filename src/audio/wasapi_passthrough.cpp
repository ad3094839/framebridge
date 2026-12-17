#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <wrl/client.h>

#include "audio/wasapi_passthrough.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cwctype>

using Microsoft::WRL::ComPtr;

namespace fb {

namespace {

struct ComScope {
    bool shouldUninit = false;
    explicit ComScope(DWORD flags = COINIT_MULTITHREADED) {
        const HRESULT hr = CoInitializeEx(nullptr, flags);
        shouldUninit = (hr == S_OK || hr == S_FALSE);
    }
    ~ComScope() {
        if (shouldUninit) {
            CoUninitialize();
        }
    }
};

std::string HrMsg(const char* op, HRESULT hr) {
    char buf[128]{};
    std::snprintf(buf, sizeof(buf), "%s (0x%08lX)", op, static_cast<unsigned long>(hr));
    return std::string(buf);
}

std::wstring ToLowerWide(const std::wstring& s) {
    std::wstring out = s;
    for (wchar_t& ch : out) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return out;
}

std::wstring ReadDeviceFriendlyName(IMMDevice* dev) {
    if (!dev) return L"Unknown Audio Device";
    ComPtr<IPropertyStore> props;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &props)) || !props) {
        return L"Audio Device";
    }
    PROPVARIANT var;
    PropVariantInit(&var);
    std::wstring name = L"Audio Device";
    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var)) && var.vt == VT_LPWSTR && var.pwszVal) {
        name = var.pwszVal;
    }
    PropVariantClear(&var);
    return name;
}

bool EnumerateFlow(
    IMMDeviceEnumerator* enumerator,
    EDataFlow flow,
    std::vector<AudioEndpointInfo>& outList,
    std::string* outError) {
    outList.clear();

    std::wstring defaultId;
    ComPtr<IMMDevice> defDev;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &defDev)) && defDev) {
        LPWSTR idPtr = nullptr;
        if (SUCCEEDED(defDev->GetId(&idPtr)) && idPtr) {
            defaultId = idPtr;
            CoTaskMemFree(idPtr);
        }
    }

    ComPtr<IMMDeviceCollection> col;
    HRESULT hr = enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col);
    if (FAILED(hr) || !col) {
        if (outError) *outError = HrMsg("EnumAudioEndpoints", hr);
        return false;
    }

    UINT count = 0;
    col->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(col->Item(i, &dev)) || !dev) continue;

        LPWSTR idPtr = nullptr;
        if (FAILED(dev->GetId(&idPtr)) || !idPtr) continue;

        AudioEndpointInfo info{};
        info.id = idPtr;
        CoTaskMemFree(idPtr);
        info.friendlyName = ReadDeviceFriendlyName(dev.Get());
        info.isDefault = (!defaultId.empty() && info.id == defaultId);
        outList.push_back(std::move(info));
    }

    return true;
}

WAVEFORMATEXTENSIBLE MakeCanonicalFormat(uint32_t sampleRate = 48000) {
    WAVEFORMATEXTENSIBLE fmt{};
    fmt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    fmt.Format.nChannels = 2;
    fmt.Format.nSamplesPerSec = sampleRate;
    fmt.Format.wBitsPerSample = 32;
    fmt.Format.nBlockAlign = (fmt.Format.nChannels * fmt.Format.wBitsPerSample) / 8;
    fmt.Format.nAvgBytesPerSec = fmt.Format.nSamplesPerSec * fmt.Format.nBlockAlign;
    fmt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    fmt.Samples.wValidBitsPerSample = 32;
    fmt.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    fmt.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    return fmt;
}

bool IsCanonicalFloat48kStereo(const WAVEFORMATEX* wf) {
    if (!wf) return false;
    if (wf->nSamplesPerSec != 48000 || wf->nChannels != 2 || wf->wBitsPerSample != 32) {
        return false;
    }
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        return true;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
    }
    return false;
}

bool InitializeSharedClient(
    IMMDevice* device,
    HANDLE eventHandle,
    ComPtr<IAudioClient>& outClient,
    uint32_t& outBufferFrames,
    double& outPeriodMs,
    std::string* outError) {
    ComPtr<IAudioClient> client;
    HRESULT hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
    if (FAILED(hr) || !client) {
        if (outError) *outError = HrMsg("Activate IAudioClient", hr);
        return false;
    }

    WAVEFORMATEX* mixFmt = nullptr;
    hr = client->GetMixFormat(&mixFmt);
    if (FAILED(hr) || !mixFmt) {
        if (outError) *outError = HrMsg("GetMixFormat", hr);
        return false;
    }

    bool initialized = false;
    if (IsCanonicalFloat48kStereo(mixFmt)) {
        ComPtr<IAudioClient3> client3;
        if (SUCCEEDED(client.As(&client3)) && client3) {
            UINT32 defPeriod = 0, fundPeriod = 0, minPeriod = 0, maxPeriod = 0;
            if (SUCCEEDED(client3->GetSharedModeEnginePeriod(mixFmt, &defPeriod, &fundPeriod, &minPeriod, &maxPeriod)) && minPeriod > 0) {
                const UINT32 reqPeriod = (std::max)(minPeriod, (std::min)(defPeriod, static_cast<UINT32>(144)));
                hr = client3->InitializeSharedAudioStream(
                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                    reqPeriod,
                    mixFmt,
                    nullptr);
                if (SUCCEEDED(hr)) {
                    initialized = true;
                    outPeriodMs = (static_cast<double>(reqPeriod) * 1000.0) / 48000.0;
                }
            }
        }
    }
    CoTaskMemFree(mixFmt);

    if (!initialized) {
        const WAVEFORMATEXTENSIBLE canonical = MakeCanonicalFormat(48000);
        const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                            AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        hr = client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            flags,
            0,
            0,
            reinterpret_cast<const WAVEFORMATEX*>(&canonical),
            nullptr);
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("IAudioClient::Initialize", hr);
            return false;
        }
        REFERENCE_TIME defDur = 0, minDur = 0;
        if (SUCCEEDED(client->GetDevicePeriod(&defDur, &minDur)) && defDur > 0) {
            outPeriodMs = static_cast<double>(defDur) / 10000.0;
        } else {
            outPeriodMs = 10.0;
        }
    }

    hr = client->SetEventHandle(eventHandle);
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("SetEventHandle", hr);
        return false;
    }

    UINT32 bufFrames = 0;
    hr = client->GetBufferSize(&bufFrames);
    if (FAILED(hr) || bufFrames == 0) {
        if (outError) *outError = HrMsg("GetBufferSize", hr);
        return false;
    }

    outClient = std::move(client);
    outBufferFrames = bufFrames;
    return true;
}

}  // namespace

bool EnumerateAudioEndpoints(
    std::vector<AudioEndpointInfo>& outInputs,
    std::vector<AudioEndpointInfo>& outOutputs,
    std::string* outError) {
    ComScope com(COINIT_MULTITHREADED);

    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        IID_PPV_ARGS(&enumerator));
    if (FAILED(hr) || !enumerator) {
        if (outError) *outError = HrMsg("CoCreateInstance MMDeviceEnumerator", hr);
        return false;
    }

    if (!EnumerateFlow(enumerator.Get(), eCapture, outInputs, outError)) {
        return false;
    }
    if (!EnumerateFlow(enumerator.Get(), eRender, outOutputs, outError)) {
        return false;
    }
    return true;
}

int PickDefaultAudioInput(
    const std::vector<AudioEndpointInfo>& inputs,
    const std::wstring& videoDeviceFriendlyName) {
    if (inputs.empty()) return -1;

    const std::wstring vidLower = ToLowerWide(videoDeviceFriendlyName);
    std::vector<std::wstring> tokens;
    {
        std::wstring cur;
        for (wchar_t ch : vidLower) {
            if (std::iswalnum(ch)) {
                cur.push_back(ch);
            } else if (!cur.empty()) {
                if (cur.size() >= 3 && cur != L"usb" && cur != L"video" && cur != L"device") {
                    tokens.push_back(cur);
                }
                cur.clear();
            }
        }
        if (cur.size() >= 3 && cur != L"usb" && cur != L"video" && cur != L"device") {
            tokens.push_back(cur);
        }
    }

    static const wchar_t* kCaptureHints[] = {
        L"digital audio interface",
        L"ms2131",
        L"usb3",
        L"hdmi",
        L"capture",
        L"elgato",
        L"avermedia",
        L"cam link",
        L"macrosilicon"
    };

    int bestIdx = -1;
    int bestScore = 0;
    for (size_t i = 0; i < inputs.size(); ++i) {
        const std::wstring name = ToLowerWide(inputs[i].friendlyName);
        int score = 0;
        for (const auto& tok : tokens) {
            if (name.find(tok) != std::wstring::npos) {
                score += 10;
            }
        }
        for (const wchar_t* hint : kCaptureHints) {
            if (name.find(hint) != std::wstring::npos) {
                score += 5;
            }
        }
        if (score > bestScore) {
            bestScore = score;
            bestIdx = static_cast<int>(i);
        }
    }
    return bestIdx;
}

WasapiPassthrough::~WasapiPassthrough() {
    Stop();
}

void WasapiPassthrough::SetTargetDelayMs(double totalDelayMs, double autoPartMs) {
    targetDelayMs_.store(totalDelayMs, std::memory_order_relaxed);
    autoPartMs_.store(autoPartMs, std::memory_order_relaxed);
}

void WasapiPassthrough::SetVolumeAndMute(float volume, bool muted) {
    volume_.store(std::clamp(volume, 0.0f, 1.0f), std::memory_order_relaxed);
    muted_.store(muted, std::memory_order_relaxed);
}

AudioTelemetry WasapiPassthrough::GetTelemetry() const {
    std::lock_guard<std::mutex> lock(telemetryMutex_);
    return telemetry_;
}

void WasapiPassthrough::UpdateTelemetry(const AudioTelemetry& snap) {
    std::lock_guard<std::mutex> lock(telemetryMutex_);
    telemetry_ = snap;
}

bool WasapiPassthrough::Start(const std::wstring& inputId, const std::wstring& outputId, std::string* outError) {
    Stop();

    if (inputId.empty()) {
        if (outError) *outError = "No HDMI audio input device selected";
        AudioTelemetry t{};
        t.status = *outError;
        UpdateTelemetry(t);
        return false;
    }

    HANDLE stopEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE initEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stopEv || !initEv) {
        if (stopEv) CloseHandle(stopEv);
        if (initEv) CloseHandle(initEv);
        if (outError) *outError = "CreateEventW failed";
        return false;
    }

    stopEvent_ = stopEv;
    bool initOk = false;
    std::string initErr;
    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&WasapiPassthrough::WorkerMain, this, inputId, outputId, initEv, &initOk, &initErr);

    WaitForSingleObject(initEv, 3000);
    CloseHandle(initEv);

    if (!initOk) {
        Stop();
        if (outError) *outError = initErr.empty() ? "WASAPI initialization failed" : initErr;
        AudioTelemetry t{};
        t.status = outError ? *outError : initErr;
        UpdateTelemetry(t);
        return false;
    }
    return true;
}

void WasapiPassthrough::Stop() {
    running_.store(false, std::memory_order_release);
    if (stopEvent_) {
        SetEvent(static_cast<HANDLE>(stopEvent_));
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    if (stopEvent_) {
        CloseHandle(static_cast<HANDLE>(stopEvent_));
        stopEvent_ = nullptr;
    }

    AudioTelemetry t{};
    t.running = false;
    t.active = false;
    t.status = "Off";
    UpdateTelemetry(t);
}

void WasapiPassthrough::WorkerMain(
    std::wstring inputId,
    std::wstring outputId,
    void* initEvent,
    bool* outInitOk,
    std::string* outInitErr) {
    ComScope com(COINIT_MULTITHREADED);

    DWORD mmcssIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcssIdx);

    bool firstInitReported = false;
    auto signalInit = [&](bool ok, const std::string& err) {
        if (!firstInitReported) {
            firstInitReported = true;
            *outInitOk = ok;
            *outInitErr = err;
            SetEvent(static_cast<HANDLE>(initEvent));
        }
    };

    HANDLE capEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE renEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!capEvent || !renEvent) {
        if (capEvent) CloseHandle(capEvent);
        if (renEvent) CloseHandle(renEvent);
        signalInit(false, "Failed to create audio events");
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        return;
    }

    std::vector<float> zeroScratch;
    std::vector<float> renderScratch;

    while (running_.load(std::memory_order_acquire)) {
        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            IID_PPV_ARGS(&enumerator));
        if (FAILED(hr) || !enumerator) {
            const std::string err = HrMsg("MMDeviceEnumerator", hr);
            signalInit(false, err);
            break;
        }

        ComPtr<IMMDevice> capDev;
        hr = enumerator->GetDevice(inputId.c_str(), &capDev);
        if (FAILED(hr) || !capDev) {
            const std::string err = HrMsg("Open audio input", hr);
            signalInit(false, err);
            AudioTelemetry t{};
            t.running = true;
            t.status = "Waiting for input device...";
            UpdateTelemetry(t);
            if (WaitForSingleObject(static_cast<HANDLE>(stopEvent_), 300) == WAIT_OBJECT_0) break;
            continue;
        }

        ComPtr<IMMDevice> renDev;
        if (!outputId.empty()) {
            hr = enumerator->GetDevice(outputId.c_str(), &renDev);
        } else {
            hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &renDev);
        }
        if (FAILED(hr) || !renDev) {
            const std::string err = HrMsg("Open audio output", hr);
            signalInit(false, err);
            AudioTelemetry t{};
            t.running = true;
            t.status = "Waiting for output device...";
            UpdateTelemetry(t);
            if (WaitForSingleObject(static_cast<HANDLE>(stopEvent_), 300) == WAIT_OBJECT_0) break;
            continue;
        }

        ComPtr<IAudioClient> capClient;
        ComPtr<IAudioClient> renClient;
        uint32_t capBufFrames = 0;
        uint32_t renBufFrames = 0;
        double capPeriodMs = 0.0;
        double renPeriodMs = 0.0;
        std::string initErr;

        if (!InitializeSharedClient(capDev.Get(), capEvent, capClient, capBufFrames, capPeriodMs, &initErr) ||
            !InitializeSharedClient(renDev.Get(), renEvent, renClient, renBufFrames, renPeriodMs, &initErr)) {
            signalInit(false, initErr);
            AudioTelemetry t{};
            t.running = true;
            t.status = initErr;
            UpdateTelemetry(t);
            if (WaitForSingleObject(static_cast<HANDLE>(stopEvent_), 300) == WAIT_OBJECT_0) break;
            continue;
        }

        ComPtr<IAudioCaptureClient> captureClient;
        ComPtr<IAudioRenderClient> renderClient;
        hr = capClient->GetService(IID_PPV_ARGS(&captureClient));
        if (SUCCEEDED(hr)) {
            hr = renClient->GetService(IID_PPV_ARGS(&renderClient));
        }
        if (FAILED(hr) || !captureClient || !renderClient) {
            const std::string err = HrMsg("GetService audio client", hr);
            signalInit(false, err);
            break;
        }

        const double baseBufferMs = capPeriodMs + renPeriodMs;
        const double initTotalDelay = baseBufferMs + targetDelayMs_.load(std::memory_order_relaxed);
        ring_.Reset(48000, initTotalDelay);

        // Pre-fill render buffer with silence before starting playback
        BYTE* preData = nullptr;
        if (SUCCEEDED(renderClient->GetBuffer(renBufFrames, &preData)) && preData) {
            std::memset(preData, 0, static_cast<size_t>(renBufFrames) * 2 * sizeof(float));
            renderClient->ReleaseBuffer(renBufFrames, AUDCLNT_BUFFERFLAGS_SILENT);
        }

        hr = capClient->Start();
        if (SUCCEEDED(hr)) {
            hr = renClient->Start();
        }
        if (FAILED(hr)) {
            const std::string err = HrMsg("IAudioClient::Start", hr);
            signalInit(false, err);
            capClient->Stop();
            renClient->Stop();
            if (WaitForSingleObject(static_cast<HANDLE>(stopEvent_), 300) == WAIT_OBJECT_0) break;
            continue;
        }

        signalInit(true, "");

        HANDLE waitHandles[3] = {static_cast<HANDLE>(stopEvent_), capEvent, renEvent};
        bool invalidated = false;
        uint32_t telTick = 0;

        while (running_.load(std::memory_order_acquire) && !invalidated) {
            const DWORD w = WaitForMultipleObjects(3, waitHandles, FALSE, 100);
            if (w == WAIT_OBJECT_0) {
                break;
            }

            if (w == WAIT_OBJECT_0 + 1 || w == WAIT_TIMEOUT) {
                UINT32 packetFrames = 0;
                while (SUCCEEDED(captureClient->GetNextPacketSize(&packetFrames)) && packetFrames > 0) {
                    BYTE* pData = nullptr;
                    UINT32 framesAvail = 0;
                    DWORD flags = 0;
                    hr = captureClient->GetBuffer(&pData, &framesAvail, &flags, nullptr, nullptr);
                    if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                        invalidated = true;
                        break;
                    }
                    if (FAILED(hr)) break;

                    if (framesAvail > 0) {
                        if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !pData) {
                            zeroScratch.assign(static_cast<size_t>(framesAvail) * 2, 0.0f);
                            ring_.PushInterleaved(zeroScratch.data(), framesAvail);
                        } else {
                            ring_.PushInterleaved(reinterpret_cast<const float*>(pData), framesAvail);
                        }
                    }
                    captureClient->ReleaseBuffer(framesAvail);
                }
            }

            if (!invalidated && (w == WAIT_OBJECT_0 + 2 || w == WAIT_TIMEOUT)) {
                UINT32 padding = 0;
                hr = renClient->GetCurrentPadding(&padding);
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                    invalidated = true;
                } else if (SUCCEEDED(hr) && padding < renBufFrames) {
                    const UINT32 framesToWrite = renBufFrames - padding;
                    BYTE* pOut = nullptr;
                    hr = renderClient->GetBuffer(framesToWrite, &pOut);
                    if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                        invalidated = true;
                    } else if (SUCCEEDED(hr) && pOut) {
                        const double targetTotal = (std::max)(
                            baseBufferMs,
                            targetDelayMs_.load(std::memory_order_relaxed) + baseBufferMs);
                        const float vol = volume_.load(std::memory_order_relaxed);
                        const bool mut = muted_.load(std::memory_order_relaxed);

                        renderScratch.resize(static_cast<size_t>(framesToWrite) * 2);
                        ring_.PopResampled(renderScratch.data(), framesToWrite, targetTotal, vol, mut);
                        std::memcpy(pOut, renderScratch.data(), renderScratch.size() * sizeof(float));
                        renderClient->ReleaseBuffer(framesToWrite, 0);
                    }
                }
            }

            if (++telTick >= 8) {
                telTick = 0;
                AudioTelemetry snap{};
                snap.running = true;
                snap.active = !invalidated;
                snap.sampleRate = ring_.SampleRate();
                snap.bufferMs = baseBufferMs;
                snap.autoDelayMs = autoPartMs_.load(std::memory_order_relaxed);
                snap.effectiveDelayMs = ring_.EffectiveDelayMs();
                snap.driftPct = ring_.DriftPct();
                snap.peakL = ring_.PeakLeft();
                snap.peakR = ring_.PeakRight();
                snap.underruns = ring_.Underruns();
                snap.overruns = ring_.Overruns();
                snap.status = invalidated ? "Reconnecting..." : "Active (48 kHz)";
                UpdateTelemetry(snap);
            }
        }

        capClient->Stop();
        renClient->Stop();

        if (invalidated && running_.load(std::memory_order_acquire)) {
            AudioTelemetry snap = GetTelemetry();
            snap.active = false;
            snap.status = "Device changed; reconnecting...";
            UpdateTelemetry(snap);
            if (WaitForSingleObject(static_cast<HANDLE>(stopEvent_), 250) == WAIT_OBJECT_0) {
                break;
            }
        }
    }

    CloseHandle(capEvent);
    CloseHandle(renEvent);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}

}  // namespace fb
