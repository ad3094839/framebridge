#pragma once

#include "capture/mf_capture.h"
#include "config/render_settings.h"
#include "postfx/custom_fx.h"
#include "render/dml_neural_fg.h"
#include "render/motion_engine.h"
#include "ui/icon_atlas.h"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace fb {

struct RenderTelemetry {
    std::string adapterName;
    uint32_t outputWidth = 3440;
    uint32_t outputHeight = 1440;
    uint32_t scaledWidth = 2560;
    uint32_t scaledHeight = 1440;
    double gpuColorPassMs = 0.0;
    double gpuPostFxPassMs = 0.0;
    double gpuReShadePassMs = 0.0;
    double gpuOpticalFlowMs = 0.0;
    double gpuTsrPassMs = 0.0;
    double gpuFrameGenMs = 0.0;
    double gpuCasPassMs = 0.0;
    double presentIntervalMs = 0.0;
    double presentFps = 0.0;
    uint64_t presentSpikes = 0;
    uint32_t inAppFgMultiplier = 1;
    bool rawPassthrough = false;
    bool motionEngineReady = false;
    bool dmlAvailable = false;
    bool dmlModelReady = false;
    std::string dmlStatus;
    bool tearingSupported = false;
    long deviceRemovedReason = 0;
};

class D3D12Context {
public:
    D3D12Context() = default;
    ~D3D12Context();

    D3D12Context(const D3D12Context&) = delete;
    D3D12Context& operator=(const D3D12Context&) = delete;

    bool Initialize(HWND hwnd, uint32_t width, uint32_t height, const std::wstring& shaderDir, std::string* outError = nullptr);
    void Shutdown();
    bool ResizeSwapChain(uint32_t newWidth, uint32_t newHeight, std::string* outError = nullptr);

    bool LoadCustomFxEffects(const std::wstring& fxDir, std::vector<FxEffectDesc>& outEffects);
    bool VerifyCustomFxFxcPso(const FxEffectDesc& fx, std::string* outError = nullptr);
    bool UploadIconAtlas(const IconAtlasPixels& atlas, std::string* outError = nullptr);

    bool BeginFrame();
    void RenderVideoAndUi(
        const FrameSlot* incomingFrame,
        const RenderSettings& settings,
        const std::vector<FxEffectDesc>& customEffects,
        float elapsedTimeSec,
        bool drawUi,
        float fgAlpha = 1.0f,
        bool isNewUniqueFrame = true,
        bool isSceneCut = false);
    bool EndFrame(PresentSyncMode syncMode = PresentSyncMode::TearFreeVrr);

    void ResetPresentStats() { telemetry_.presentSpikes = 0; }
    void ResetMotionHistory() { motionEngine_.ResetHistory(); }
    bool ReadbackScaledSdr(std::vector<uint8_t>& outRgba, uint32_t& outW, uint32_t& outH);

    void WaitForGpu();
    RenderTelemetry GetTelemetry() const { return telemetry_; }

    uint64_t AcrylicBlurTextureId() const;
    uint64_t IconAtlasTextureId() const;
    ID3D12Device* Device() const { return device_.Get(); }

private:
    static constexpr uint32_t kFrameCount = 3;
    static constexpr uint32_t kQueriesPerFrame = 8;
    static constexpr uint32_t kMaxSrcWidth = 1920;
    static constexpr uint32_t kMaxSrcHeight = 1080;
    static constexpr uint32_t kSlotBytes = ((kMaxSrcWidth * kMaxSrcHeight * 2) + 255U) & ~255U;
    static constexpr uint32_t kMaxReShadePasses = 64;
    static constexpr uint32_t kReShadeCbStride = 256;

    bool CreatePipelineStates(const std::wstring& shaderDir, std::string* outError);
    bool CreateRenderTargets(std::string* outError);
    bool InitImGui(HWND hwnd, std::string* outError);

    Microsoft::WRL::ComPtr<IDXGIFactory6> factory_;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> cmdQueue_;
    Microsoft::WRL::ComPtr<IDXGISwapChain4> swapChain_;
    HANDLE waitableObject_ = nullptr;

    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap_;
    uint32_t rtvDescSize_ = 0;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srvUavHeap_;
    uint32_t srvUavDescSize_ = 0;

    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kFrameCount> backBuffers_;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kFrameCount> backBufferRtvs_{};
    D3D12_CPU_DESCRIPTOR_HANDLE postFxRtv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE reshadePingRtv_{};

    std::array<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>, kFrameCount> cmdAllocators_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmdList_;

    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    HANDLE fenceEvent_ = nullptr;
    uint64_t nextFenceValue_ = 1;
    std::array<uint64_t, kFrameCount> frameFenceValues_{};

    // Persistent 3-slot upload buffer for raw YUY2/NV12 frames
    Microsoft::WRL::ComPtr<ID3D12Resource> uploadRingBuffer_;
    uint8_t* mappedUploadPtr_ = nullptr;

    // 1080p linear RGBA intermediate textures + upscaled SDR + Acrylic blur + SVG Icon atlas
    Microsoft::WRL::ComPtr<ID3D12Resource> rgba1080Tex_;
    Microsoft::WRL::ComPtr<ID3D12Resource> postFx1080Tex_;
    Microsoft::WRL::ComPtr<ID3D12Resource> reshadePingTex_;
    Microsoft::WRL::ComPtr<ID3D12Resource> scaledSdrTex_;
    Microsoft::WRL::ComPtr<ID3D12Resource> acrylicTempTex_;
    Microsoft::WRL::ComPtr<ID3D12Resource> acrylicBlurTex_;
    Microsoft::WRL::ComPtr<ID3D12Resource> iconAtlasTex_;
    uint32_t scaledTexWidth_ = 2560;
    uint32_t scaledTexHeight_ = 1440;
    uint32_t acrylicWidth_ = 860;
    uint32_t acrylicHeight_ = 360;
    bool hasIconAtlas_ = false;

    // Compute & Graphics PSOs / Root Signatures
    Microsoft::WRL::ComPtr<ID3D12RootSignature> colorRootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> yuy2Pso_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> nv12Pso_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> postFxRootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> postFxPso_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> casRootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> casPso_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> acrylicRootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> acrylicPso_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> presentRootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> presentPso_;

    // ReShade .fx Graphics PSOs + CBV upload ring
    std::vector<uint8_t> presentVsBytecode_;
    std::vector<uint8_t> presentVsDxbcBytecode_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> reshadeRootSig_;
    std::vector<std::vector<Microsoft::WRL::ComPtr<ID3D12PipelineState>>> reshadePsos_;
    Microsoft::WRL::ComPtr<ID3D12Resource> reshadeCbBuffer_;
    uint8_t* mappedReShadeCbPtr_ = nullptr;

    // GPU Timestamps (8 queries per frame)
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> queryHeap_;
    Microsoft::WRL::ComPtr<ID3D12Resource> queryReadback_;
    std::array<bool, kFrameCount> slotRanFg_{};
    std::array<bool, kFrameCount> slotRanCas_{};
    double gpuTickMs_ = 0.0;

    MotionEngine motionEngine_;
    DmlNeuralFg dmlNeuralFg_;

    // State tracking
    uint32_t width_ = 3440;
    uint32_t height_ = 1440;
    uint32_t currentBackBuffer_ = 0;
    bool hasUploadedAnyFrame_ = false;
    uint32_t lastSrcWidth_ = 1920;
    uint32_t lastSrcHeight_ = 1080;
    uint32_t lastSrcStride_ = 3840;
    PixelFormat lastSrcFormat_ = PixelFormat::YUY2;
    uint32_t lastUploadedSlot_ = 0;
    uint32_t postFxFrameIndex_ = 0;

    uint64_t lastPresentQpc_ = 0;
    double qpcFreqMs_ = 0.0;
    bool imguiInitialized_ = false;
    RenderTelemetry telemetry_{};
};

}  // namespace fb
