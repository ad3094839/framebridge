#pragma once

#include "config/render_settings.h"

#include <DirectML.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <string>

namespace fb {

/// DirectML 1.15+ Neural Frame Generation backend (zero-copy D3D12 Compute <-> ORT DirectML EP).
/// Runs RIFE inference on a dedicated D3D12 Async Compute queue using pure GPU-to-GPU fences,
/// paired with 12-tap edge-adaptive 1440p unpack + confidence-gated HF detail injection.
class DmlNeuralFg {
public:
    static constexpr uint32_t kDescriptorCount = 6;  // inA(UAV,SRV), inB(UAV,SRV), out(UAV,SRV)
    static constexpr uint32_t kTensorWidth = 960;    // 1080p / 2 aligned cleanly to 64
    static constexpr uint32_t kTensorHeight = 576;   // ceil(540 / 64) * 64
    static constexpr uint32_t kActiveWidth = 960;
    static constexpr uint32_t kActiveHeight = 540;

    DmlNeuralFg() = default;
    ~DmlNeuralFg();

    DmlNeuralFg(const DmlNeuralFg&) = delete;
    DmlNeuralFg& operator=(const DmlNeuralFg&) = delete;

    bool Initialize(
        ID3D12Device* device,
        ID3D12CommandQueue* mainQueue,
        ID3D12DescriptorHeap* srvUavHeap,
        uint32_t srvUavDescSize,
        uint32_t descriptorBaseOffset,
        const std::wstring& exeDir,
        const std::wstring& shaderDir,
        std::string* outError = nullptr);

    void Shutdown();
    void WaitForComputeQueue();

    bool IsDirectMlReady() const { return dmlDevice_ != nullptr; }
    bool IsModelReady() const { return modelReady_; }
    const std::string& StatusMessage() const { return statusMsg_; }

    /// Packs tensors on `mainCmdList`, submits & syncs GPU-to-GPU via persistent fences on dedicated
    /// `dmlQueue_`, runs ORT DirectML, and re-opens `mainCmdList` with `unpackAllocs_[slotIdx % 3]`
    /// to unpack 1440p edge-adaptive + HF detail -> `scaledSdrUavGpu`.
    bool Execute(
        uint32_t slotIdx,
        ID3D12GraphicsCommandList* mainCmdList,
        ID3D12CommandQueue* mainQueue,
        D3D12_GPU_DESCRIPTOR_HANDLE tsrFrameASrvGpu,
        D3D12_GPU_DESCRIPTOR_HANDLE tsrFrameBSrvGpu,
        D3D12_GPU_DESCRIPTOR_HANDLE motionMaskSrvGpu,
        D3D12_GPU_DESCRIPTOR_HANDLE scaledSdrUavGpu,
        uint32_t outWidth,
        uint32_t outHeight,
        float alpha,
        const RenderSettings& settings,
        uint32_t frameIndex);

private:
    bool CreateResourcesAndPipelines(
        ID3D12Device* device,
        const std::wstring& shaderDir,
        std::string* outError);

    void TransitionBuf(
        ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource* res,
        D3D12_RESOURCE_STATES& curState,
        D3D12_RESOURCE_STATES targetState);

    D3D12_GPU_DESCRIPTOR_HANDLE GpuAt(uint32_t relIdx) const;

    Microsoft::WRL::ComPtr<IDMLDevice> dmlDevice_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> dmlQueue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> packDoneFence_;
    Microsoft::WRL::ComPtr<ID3D12Fence> dmlDoneFence_;
    HANDLE queueIdleEvent_ = nullptr;
    uint64_t syncFenceVal_ = 0;

    std::array<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>, 3> unpackAllocs_;

    ID3D12DescriptorHeap* srvUavHeap_ = nullptr;
    uint32_t srvUavDescSize_ = 0;
    uint32_t descBase_ = 0;

    Microsoft::WRL::ComPtr<ID3D12Resource> inTensorBufA_;
    D3D12_RESOURCE_STATES inBufAState_ = D3D12_RESOURCE_STATE_COMMON;
    Microsoft::WRL::ComPtr<ID3D12Resource> inTensorBufB_;
    D3D12_RESOURCE_STATES inBufBState_ = D3D12_RESOURCE_STATE_COMMON;
    Microsoft::WRL::ComPtr<ID3D12Resource> outTensorBuf_;
    D3D12_RESOURCE_STATES outBufState_ = D3D12_RESOURCE_STATE_COMMON;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> ioRootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> ioPso_;

    struct OrtState;
    OrtState* ort_ = nullptr;

    bool modelReady_ = false;
    std::string statusMsg_ = "Not initialized";
};

}  // namespace fb
