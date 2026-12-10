#pragma once

#include "config/render_settings.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <string>

namespace fb {

/// Owns D3D12 compute pipelines and textures for the Unified Motion Engine:
/// 1) 5-level Luma + 3x3 Census Pyramid (R16_UINT)
/// 2) Coarse-to-fine Bidirectional msad4 + Census Optical Flow (R16G16_FLOAT)
/// 3) Forward/Backward Disocclusion & Auto Static-HUD Masks (R8G8_UNORM)
/// 4) Shared-Flow 2D Temporal Super-Resolution 1080p -> 1440p (R16G16B16A16_FLOAT)
/// 5) Multi-rate In-App 2D Frame Synthesis (2x / 3x / 4x)
class MotionEngine {
public:
    static constexpr uint32_t kDescriptorCount = 52;

    MotionEngine() = default;
    ~MotionEngine() = default;

    MotionEngine(const MotionEngine&) = delete;
    MotionEngine& operator=(const MotionEngine&) = delete;

    bool Initialize(
        ID3D12Device* device,
        ID3D12DescriptorHeap* srvUavHeap,
        uint32_t srvUavDescSize,
        uint32_t descriptorBaseOffset,
        uint32_t srcWidth,
        uint32_t srcHeight,
        uint32_t scaledWidth,
        uint32_t scaledHeight,
        const std::wstring& shaderDir,
        std::string* outError = nullptr);

    void Shutdown();
    void ResetHistory();

    bool IsInitialized() const { return initialized_; }
    bool HasPreviousHistory() const { return hasHistory_; }
    bool HasPairHistory() const { return hasPair_; }
    uint32_t FlowWidth() const { return pyrWidth_[0]; }
    uint32_t FlowHeight() const { return pyrHeight_[0]; }

    D3D12_GPU_DESCRIPTOR_HANDLE TsrFrameASrvGpu() const;
    D3D12_GPU_DESCRIPTOR_HANDLE TsrFrameBSrvGpu() const;
    D3D12_GPU_DESCRIPTOR_HANDLE MotionMaskSrvGpu() const;
    void PrepareInputsForExternalFg(ID3D12GraphicsCommandList* cmdList);

    /// Records Optical Flow (when needed for 2D-TSR or Frame Gen) and Temporal Super-Resolution
    /// on a unique game frame. If `writeSdrDirectly` is true, also writes sRGB+IGN output to
    /// `scaledSdrUavGpu` (assuming scaledSdrRes is in UNORDERED_ACCESS).
    void RecordMotionAndTsr(
        ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource* src1080Res,
        D3D12_GPU_DESCRIPTOR_HANDLE src1080SrvGpu,
        D3D12_GPU_DESCRIPTOR_HANDLE scaledSdrUavGpu,
        uint32_t srcWidth,
        uint32_t srcHeight,
        uint32_t outWidth,
        uint32_t outHeight,
        const RenderSettings& settings,
        bool isSceneCut,
        uint32_t frameIndex,
        ID3D12QueryHeap* queryHeap,
        uint32_t qOpticalFlowStart,
        uint32_t qOpticalFlowEnd,
        uint32_t qTsrEnd);

    /// Records bidirectional occlusion-aware 2D Frame Generation at interpolation `alpha in (0, 1]`.
    /// Must be called after at least one unique frame has populated history; `scaledSdrRes` must be
    /// in UNORDERED_ACCESS state on entry.
    void RecordFrameGenSynthesize(
        ID3D12GraphicsCommandList* cmdList,
        D3D12_GPU_DESCRIPTOR_HANDLE scaledSdrUavGpu,
        uint32_t outWidth,
        uint32_t outHeight,
        float alpha,
        const RenderSettings& settings,
        bool isSceneCut,
        uint32_t frameIndex);

private:
    static constexpr uint32_t kPyrLevels = 5;   // L0(960x540) .. L4(60x34)
    static constexpr uint32_t kFlowLevels = 5;  // L0(960x540) .. L4(60x34)

    bool CreateResources(
        ID3D12Device* device,
        ID3D12DescriptorHeap* srvUavHeap,
        uint32_t srvUavDescSize,
        uint32_t descriptorBaseOffset,
        uint32_t srcWidth,
        uint32_t srcHeight,
        uint32_t scaledWidth,
        uint32_t scaledHeight,
        std::string* outError);

    bool CreatePipelines(ID3D12Device* device, const std::wstring& shaderDir, std::string* outError);

    void Transition(
        ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource* res,
        D3D12_RESOURCE_STATES& curState,
        D3D12_RESOURCE_STATES targetState);

    D3D12_GPU_DESCRIPTOR_HANDLE GpuAt(uint32_t relIdx) const;

    ID3D12DescriptorHeap* srvUavHeap_ = nullptr;
    uint32_t srvUavDescSize_ = 0;
    uint32_t descBase_ = 0;

    uint32_t srcWidth_ = 1920;
    uint32_t srcHeight_ = 1080;
    uint32_t scaledWidth_ = 2560;
    uint32_t scaledHeight_ = 1440;

    std::array<uint32_t, kPyrLevels> pyrWidth_{};
    std::array<uint32_t, kPyrLevels> pyrHeight_{};

    // Ping-pong frame banks: bank (1 - currBank_) = Frame A (prev), currBank_ = Frame B (curr)
    uint32_t currBank_ = 0;
    bool hasHistory_ = false;
    bool hasPair_ = false;
    bool initialized_ = false;

    std::array<std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kPyrLevels>, 2> lumaPyr_;
    std::array<std::array<D3D12_RESOURCE_STATES, kPyrLevels>, 2> lumaPyrState_{};

    // Index 0 = L0 (960x540) .. 4 = L4 (60x34)
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kFlowLevels> flowFwd_;
    std::array<D3D12_RESOURCE_STATES, kFlowLevels> flowFwdState_{};
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kFlowLevels> flowBwd_;
    std::array<D3D12_RESOURCE_STATES, kFlowLevels> flowBwdState_{};
    Microsoft::WRL::ComPtr<ID3D12Resource> flowTemp_;
    D3D12_RESOURCE_STATES flowTempState_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    Microsoft::WRL::ComPtr<ID3D12Resource> motionMaskTex_;
    D3D12_RESOURCE_STATES motionMaskState_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> hudAccum_;
    std::array<D3D12_RESOURCE_STATES, 2> hudAccumState_{};

    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> tsrHistory_;
    std::array<D3D12_RESOURCE_STATES, 2> tsrHistoryState_{};

    Microsoft::WRL::ComPtr<ID3D12RootSignature> pyrRootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pyrPso_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> flowEstRootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> flowEstPso_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> filterRootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> filterPso_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> maskRootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> maskPso_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> tsrRootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> tsrPso_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> fgSynthRootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> fgSynthPso_;
};

}  // namespace fb
