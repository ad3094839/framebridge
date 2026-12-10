#include "render/motion_engine.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace fb {

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string HrMsg(const char* label, HRESULT hr) {
    char buf[128]{};
    std::snprintf(buf, sizeof(buf), "%s failed (hr=0x%08lX)", label, static_cast<unsigned long>(hr));
    return std::string(buf);
}

bool LoadBinaryFile(const std::wstring& path, std::vector<uint8_t>& outBytes) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f.is_open()) return false;
    const auto sz = f.tellg();
    if (sz <= 0) return false;
    outBytes.resize(static_cast<size_t>(sz));
    f.seekg(0, std::ios::beg);
    return static_cast<bool>(f.read(reinterpret_cast<char*>(outBytes.data()), sz));
}

// Descriptor table offset helpers inside MotionEngine's [0..51] relative region
constexpr uint32_t PyrUavRel(uint32_t bank, uint32_t lvl) { return bank * 10u + lvl * 2u; }
constexpr uint32_t PyrSrvRel(uint32_t bank, uint32_t lvl) { return bank * 10u + lvl * 2u + 1u; }
constexpr uint32_t FlowFwdUavRel(uint32_t lvl) { return 20u + lvl * 2u; }
constexpr uint32_t FlowFwdSrvRel(uint32_t lvl) { return 20u + lvl * 2u + 1u; }
constexpr uint32_t FlowBwdUavRel(uint32_t lvl) { return 30u + lvl * 2u; }
constexpr uint32_t FlowBwdSrvRel(uint32_t lvl) { return 30u + lvl * 2u + 1u; }
constexpr uint32_t kFlowTempUavRel = 40u;
constexpr uint32_t kFlowTempSrvRel = 41u;
constexpr uint32_t kMaskUavRel = 42u;
constexpr uint32_t kMaskSrvRel = 43u;
constexpr uint32_t HudUavRel(uint32_t bank) { return 44u + bank * 2u; }
constexpr uint32_t HudSrvRel(uint32_t bank) { return 44u + bank * 2u + 1u; }
constexpr uint32_t TsrUavRel(uint32_t bank) { return 48u + bank * 2u; }
constexpr uint32_t TsrSrvRel(uint32_t bank) { return 48u + bank * 2u + 1u; }

bool BuildComputeRootSig(
    ID3D12Device* device,
    uint32_t numConstants,
    uint32_t numSrvs,
    uint32_t numUavs,
    bool withLinearSampler,
    ComPtr<ID3D12RootSignature>& outRs,
    std::string* outError) {
    std::vector<D3D12_DESCRIPTOR_RANGE> ranges(numSrvs + numUavs);
    std::vector<D3D12_ROOT_PARAMETER> params(1 + numSrvs + numUavs);

    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.Num32BitValues = numConstants;

    for (uint32_t i = 0; i < numSrvs; ++i) {
        ranges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[i].NumDescriptors = 1;
        ranges[i].BaseShaderRegister = i;
        params[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1 + i].DescriptorTable.NumDescriptorRanges = 1;
        params[1 + i].DescriptorTable.pDescriptorRanges = &ranges[i];
    }

    for (uint32_t i = 0; i < numUavs; ++i) {
        const uint32_t r = numSrvs + i;
        ranges[r].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[r].NumDescriptors = 1;
        ranges[r].BaseShaderRegister = i;
        params[1 + r].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1 + r].DescriptorTable.NumDescriptorRanges = 1;
        params[1 + r].DescriptorTable.pDescriptorRanges = &ranges[r];
    }

    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = static_cast<UINT>(params.size());
    rsDesc.pParameters = params.data();
    rsDesc.NumStaticSamplers = withLinearSampler ? 1u : 0u;
    rsDesc.pStaticSamplers = withLinearSampler ? &sampler : nullptr;

    ComPtr<ID3DBlob> sigBlob, errBlob;
    HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("D3D12SerializeRootSignature (MotionEngine)", hr);
        return false;
    }
    hr = device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&outRs));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateRootSignature (MotionEngine)", hr);
        return false;
    }
    return true;
}

}  // namespace

bool MotionEngine::Initialize(
    ID3D12Device* device,
    ID3D12DescriptorHeap* srvUavHeap,
    uint32_t srvUavDescSize,
    uint32_t descriptorBaseOffset,
    uint32_t srcWidth,
    uint32_t srcHeight,
    uint32_t scaledWidth,
    uint32_t scaledHeight,
    const std::wstring& shaderDir,
    std::string* outError) {
    Shutdown();

    if (!CreateResources(device, srvUavHeap, srvUavDescSize, descriptorBaseOffset,
                         srcWidth, srcHeight, scaledWidth, scaledHeight, outError)) {
        return false;
    }
    if (!CreatePipelines(device, shaderDir, outError)) {
        return false;
    }

    currBank_ = 0;
    hasHistory_ = false;
    hasPair_ = false;
    initialized_ = true;
    return true;
}

void MotionEngine::Shutdown() {
    initialized_ = false;
    hasHistory_ = false;
    hasPair_ = false;
    currBank_ = 0;

    pyrPso_.Reset();
    pyrRootSig_.Reset();
    flowEstPso_.Reset();
    flowEstRootSig_.Reset();
    filterPso_.Reset();
    filterRootSig_.Reset();
    maskPso_.Reset();
    maskRootSig_.Reset();
    tsrPso_.Reset();
    tsrRootSig_.Reset();
    fgSynthPso_.Reset();
    fgSynthRootSig_.Reset();

    for (auto& bank : lumaPyr_) {
        for (auto& t : bank) t.Reset();
    }
    for (auto& t : flowFwd_) t.Reset();
    for (auto& t : flowBwd_) t.Reset();
    flowTemp_.Reset();
    motionMaskTex_.Reset();
    for (auto& t : hudAccum_) t.Reset();
    for (auto& t : tsrHistory_) t.Reset();
}

void MotionEngine::ResetHistory() {
    hasHistory_ = false;
    hasPair_ = false;
    currBank_ = 0;
}

D3D12_GPU_DESCRIPTOR_HANDLE MotionEngine::TsrFrameASrvGpu() const {
    const uint32_t bankA = hasPair_ ? (1u - currBank_) : currBank_;
    return GpuAt(TsrSrvRel(bankA));
}

D3D12_GPU_DESCRIPTOR_HANDLE MotionEngine::TsrFrameBSrvGpu() const {
    return GpuAt(TsrSrvRel(currBank_));
}

D3D12_GPU_DESCRIPTOR_HANDLE MotionEngine::MotionMaskSrvGpu() const {
    return GpuAt(kMaskSrvRel);
}

void MotionEngine::PrepareInputsForExternalFg(ID3D12GraphicsCommandList* cmdList) {
    if (!initialized_ || !hasHistory_) return;
    const uint32_t bankB = currBank_;
    const uint32_t bankA = hasPair_ ? (1u - currBank_) : currBank_;
    Transition(cmdList, tsrHistory_[bankA].Get(), tsrHistoryState_[bankA], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cmdList, tsrHistory_[bankB].Get(), tsrHistoryState_[bankB], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cmdList, motionMaskTex_.Get(), motionMaskState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

bool MotionEngine::CreateResources(
    ID3D12Device* device,
    ID3D12DescriptorHeap* srvUavHeap,
    uint32_t srvUavDescSize,
    uint32_t descriptorBaseOffset,
    uint32_t srcWidth,
    uint32_t srcHeight,
    uint32_t scaledWidth,
    uint32_t scaledHeight,
    std::string* outError) {
    srvUavHeap_ = srvUavHeap;
    srvUavDescSize_ = srvUavDescSize;
    descBase_ = descriptorBaseOffset;
    srcWidth_ = srcWidth;
    srcHeight_ = srcHeight;
    scaledWidth_ = scaledWidth;
    scaledHeight_ = scaledHeight;

    uint32_t w = srcWidth;
    uint32_t h = srcHeight;
    for (uint32_t lvl = 0; lvl < kPyrLevels; ++lvl) {
        w = (std::max)(1u, (w + 1u) / 2u);
        h = (std::max)(1u, (h + 1u) / 2u);
        pyrWidth_[lvl] = w;
        pyrHeight_[lvl] = h;
    }

    D3D12_HEAP_PROPERTIES defProp{D3D12_HEAP_TYPE_DEFAULT};
    auto makeTex2D = [&](uint32_t tw, uint32_t th, DXGI_FORMAT fmt, D3D12_RESOURCE_STATES initState,
                         ComPtr<ID3D12Resource>& outRes, const char* name) -> bool {
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = tw;
        td.Height = th;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        HRESULT hr = device->CreateCommittedResource(
            &defProp, D3D12_HEAP_FLAG_NONE, &td, initState, nullptr, IID_PPV_ARGS(&outRes));
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg(name, hr);
            return false;
        }
        return true;
    };

    auto cpuAt = [&](uint32_t relIdx) {
        auto handle = srvUavHeap_->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(descBase_ + relIdx) * srvUavDescSize_;
        return handle;
    };

    auto createUavSrv = [&](ID3D12Resource* res, DXGI_FORMAT fmt, uint32_t uavRel, uint32_t srvRel) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = fmt;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(res, nullptr, &ud, cpuAt(uavRel));

        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = fmt;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(res, &sd, cpuAt(srvRel));
    };

    for (uint32_t b = 0; b < 2; ++b) {
        for (uint32_t lvl = 0; lvl < kPyrLevels; ++lvl) {
            if (!makeTex2D(pyrWidth_[lvl], pyrHeight_[lvl], DXGI_FORMAT_R16_UINT,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, lumaPyr_[b][lvl], "lumaPyr")) {
                return false;
            }
            lumaPyrState_[b][lvl] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            createUavSrv(lumaPyr_[b][lvl].Get(), DXGI_FORMAT_R16_UINT, PyrUavRel(b, lvl), PyrSrvRel(b, lvl));
        }

        // Sharp 960x540 (L0) HUD accumulator
        if (!makeTex2D(pyrWidth_[0], pyrHeight_[0], DXGI_FORMAT_R16G16_FLOAT,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, hudAccum_[b], "hudAccum")) {
            return false;
        }
        hudAccumState_[b] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        createUavSrv(hudAccum_[b].Get(), DXGI_FORMAT_R16G16_FLOAT, HudUavRel(b), HudSrvRel(b));

        if (!makeTex2D(scaledWidth_, scaledHeight_, DXGI_FORMAT_R16G16B16A16_FLOAT,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, tsrHistory_[b], "tsrHistory")) {
            return false;
        }
        tsrHistoryState_[b] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        createUavSrv(tsrHistory_[b].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, TsrUavRel(b), TsrSrvRel(b));
    }

    for (uint32_t lvl = 0; lvl < kFlowLevels; ++lvl) {
        if (!makeTex2D(pyrWidth_[lvl], pyrHeight_[lvl], DXGI_FORMAT_R16G16_FLOAT,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, flowFwd_[lvl], "flowFwd")) {
            return false;
        }
        flowFwdState_[lvl] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        createUavSrv(flowFwd_[lvl].Get(), DXGI_FORMAT_R16G16_FLOAT, FlowFwdUavRel(lvl), FlowFwdSrvRel(lvl));

        if (!makeTex2D(pyrWidth_[lvl], pyrHeight_[lvl], DXGI_FORMAT_R16G16_FLOAT,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, flowBwd_[lvl], "flowBwd")) {
            return false;
        }
        flowBwdState_[lvl] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        createUavSrv(flowBwd_[lvl].Get(), DXGI_FORMAT_R16G16_FLOAT, FlowBwdUavRel(lvl), FlowBwdSrvRel(lvl));
    }

    if (!makeTex2D(pyrWidth_[0], pyrHeight_[0], DXGI_FORMAT_R16G16_FLOAT,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, flowTemp_, "flowTemp")) {
        return false;
    }
    flowTempState_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    createUavSrv(flowTemp_.Get(), DXGI_FORMAT_R16G16_FLOAT, kFlowTempUavRel, kFlowTempSrvRel);

    if (!makeTex2D(pyrWidth_[0], pyrHeight_[0], DXGI_FORMAT_R8G8_UNORM,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, motionMaskTex_, "motionMask")) {
        return false;
    }
    motionMaskState_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    createUavSrv(motionMaskTex_.Get(), DXGI_FORMAT_R8G8_UNORM, kMaskUavRel, kMaskSrvRel);

    return true;
}

bool MotionEngine::CreatePipelines(ID3D12Device* device, const std::wstring& shaderDir, std::string* outError) {
    if (!BuildComputeRootSig(device, 8, 2, 1, false, pyrRootSig_, outError)) return false;
    if (!BuildComputeRootSig(device, 8, 3, 1, true, flowEstRootSig_, outError)) return false;
    if (!BuildComputeRootSig(device, 8, 2, 1, false, filterRootSig_, outError)) return false;
    if (!BuildComputeRootSig(device, 8, 5, 2, true, maskRootSig_, outError)) return false;
    if (!BuildComputeRootSig(device, 16, 5, 2, true, tsrRootSig_, outError)) return false;
    if (!BuildComputeRootSig(device, 12, 5, 1, true, fgSynthRootSig_, outError)) return false;

    auto makePso = [&](const std::wstring& cso, ID3D12RootSignature* rs, ComPtr<ID3D12PipelineState>& outPso) -> bool {
        std::vector<uint8_t> bytes;
        const std::wstring path = shaderDir + L"\\" + cso;
        if (!LoadBinaryFile(path, bytes)) {
            if (outError) *outError = "Failed to load motion shader: " + WideToUtf8(path);
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = rs;
        desc.CS = {bytes.data(), bytes.size()};
        HRESULT hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&outPso));
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg(("CreateComputePipelineState " + WideToUtf8(cso)).c_str(), hr);
            return false;
        }
        return true;
    };

    if (!makePso(L"of_pyramid.cso", pyrRootSig_.Get(), pyrPso_)) return false;
    if (!makePso(L"of_estimate.cso", flowEstRootSig_.Get(), flowEstPso_)) return false;
    if (!makePso(L"of_filter.cso", filterRootSig_.Get(), filterPso_)) return false;
    if (!makePso(L"of_masks.cso", maskRootSig_.Get(), maskPso_)) return false;
    if (!makePso(L"tsr_resolve.cso", tsrRootSig_.Get(), tsrPso_)) return false;
    if (!makePso(L"fg_synthesize.cso", fgSynthRootSig_.Get(), fgSynthPso_)) return false;

    return true;
}

void MotionEngine::Transition(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource* res,
    D3D12_RESOURCE_STATES& curState,
    D3D12_RESOURCE_STATES targetState) {
    if (curState == targetState) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.StateBefore = curState;
    b.Transition.StateAfter = targetState;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmdList->ResourceBarrier(1, &b);
    curState = targetState;
}

D3D12_GPU_DESCRIPTOR_HANDLE MotionEngine::GpuAt(uint32_t relIdx) const {
    auto h = srvUavHeap_->GetGPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<UINT64>(descBase_ + relIdx) * srvUavDescSize_;
    return h;
}

void MotionEngine::RecordMotionAndTsr(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource*,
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
    uint32_t qTsrEnd) {
    if (!initialized_) return;

    const bool hadPrevHistory = hasHistory_;
    if (hadPrevHistory) {
        currBank_ = 1u - currBank_;
    }
    const uint32_t prevBank = 1u - currBank_;
    const bool needFlow =
        (settings.upscaleMode == UpscaleMode::TemporalSR) ||
        (settings.frameGenMode != FrameGenMode::Off) ||
        (settings.motionDebugView != MotionDebugView::Off);

    if (queryHeap) {
        cmdList->EndQuery(queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, qOpticalFlowStart);
    }

    if (needFlow) {
        // 1. Build 5-level Luma + 3x3 Census Pyramid for current frame into currBank_
        cmdList->SetPipelineState(pyrPso_.Get());
        cmdList->SetComputeRootSignature(pyrRootSig_.Get());

        for (uint32_t lvl = 0; lvl < kPyrLevels; ++lvl) {
            Transition(cmdList, lumaPyr_[currBank_][lvl].Get(), lumaPyrState_[currBank_][lvl], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            const uint32_t inW = (lvl == 0) ? srcWidth : pyrWidth_[lvl - 1];
            const uint32_t inH = (lvl == 0) ? srcHeight : pyrHeight_[lvl - 1];
            const uint32_t dstW = pyrWidth_[lvl];
            const uint32_t dstH = pyrHeight_[lvl];
            const uint32_t cb[8] = {inW, inH, dstW, dstH, (lvl == 0) ? 0u : 1u, 0u, 0u, 0u};

            const auto uintSrv = (lvl == 0) ? GpuAt(PyrSrvRel(prevBank, 0)) : GpuAt(PyrSrvRel(currBank_, lvl - 1));
            cmdList->SetComputeRoot32BitConstants(0, 8, cb, 0);
            cmdList->SetComputeRootDescriptorTable(1, src1080SrvGpu);
            cmdList->SetComputeRootDescriptorTable(2, uintSrv);
            cmdList->SetComputeRootDescriptorTable(3, GpuAt(PyrUavRel(currBank_, lvl)));
            cmdList->Dispatch((dstW + 15u) / 16u, (dstH + 15u) / 16u, 1);

            Transition(cmdList, lumaPyr_[currBank_][lvl].Get(), lumaPyrState_[currBank_][lvl], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }

        // 2. Coarse-to-Fine 5-Level Bidirectional Optical Flow (L4 60x34 -> L0 960x540) + Bilateral/Median Filter
        if (hadPrevHistory && !isSceneCut) {
            static constexpr uint32_t kSearchRad[kFlowLevels] = {1u, 2u, 2u, 2u, 4u};  // L0..L4
            for (int lvl = static_cast<int>(kFlowLevels) - 1; lvl >= 0; --lvl) {
                const uint32_t ulvl = static_cast<uint32_t>(lvl);
                const bool hasCoarse = (lvl < static_cast<int>(kFlowLevels) - 1);
                const uint32_t coarseLvl = hasCoarse ? (ulvl + 1u) : 0u;
                const uint32_t lvlW = pyrWidth_[ulvl];
                const uint32_t lvlH = pyrHeight_[ulvl];

                // --- Forward Flow (prevBank -> currBank_): Estimate into flowTemp_ -> Filter into flowFwd_[ulvl] ---
                Transition(cmdList, flowTemp_.Get(), flowTempState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                {
                    const uint32_t cb[8] = {
                        lvlW, lvlH,
                        hasCoarse ? pyrWidth_[coarseLvl] : 0u,
                        hasCoarse ? pyrHeight_[coarseLvl] : 0u,
                        kSearchRad[ulvl], hasCoarse ? 1u : 0u, 0u, 0u
                    };
                    cmdList->SetPipelineState(flowEstPso_.Get());
                    cmdList->SetComputeRootSignature(flowEstRootSig_.Get());
                    cmdList->SetComputeRoot32BitConstants(0, 8, cb, 0);
                    cmdList->SetComputeRootDescriptorTable(1, GpuAt(PyrSrvRel(prevBank, ulvl)));
                    cmdList->SetComputeRootDescriptorTable(2, GpuAt(PyrSrvRel(currBank_, ulvl)));
                    cmdList->SetComputeRootDescriptorTable(3, GpuAt(FlowFwdSrvRel(coarseLvl)));
                    cmdList->SetComputeRootDescriptorTable(4, GpuAt(kFlowTempUavRel));
                    cmdList->Dispatch((lvlW + 15u) / 16u, (lvlH + 15u) / 16u, 1);
                }
                Transition(cmdList, flowTemp_.Get(), flowTempState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Transition(cmdList, flowFwd_[ulvl].Get(), flowFwdState_[ulvl], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                {
                    const uint32_t fcb[8] = {lvlW, lvlH, 0u, 0u, 0u, 0u, 0u, 0u};
                    cmdList->SetPipelineState(filterPso_.Get());
                    cmdList->SetComputeRootSignature(filterRootSig_.Get());
                    cmdList->SetComputeRoot32BitConstants(0, 8, fcb, 0);
                    cmdList->SetComputeRootDescriptorTable(1, GpuAt(kFlowTempSrvRel));
                    cmdList->SetComputeRootDescriptorTable(2, GpuAt(PyrSrvRel(prevBank, ulvl)));
                    cmdList->SetComputeRootDescriptorTable(3, GpuAt(FlowFwdUavRel(ulvl)));
                    cmdList->Dispatch((lvlW + 15u) / 16u, (lvlH + 15u) / 16u, 1);
                }
                Transition(cmdList, flowFwd_[ulvl].Get(), flowFwdState_[ulvl], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

                // --- Backward Flow (currBank_ -> prevBank): Estimate into flowTemp_ -> Filter into flowBwd_[ulvl] ---
                Transition(cmdList, flowTemp_.Get(), flowTempState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                {
                    const uint32_t cb[8] = {
                        lvlW, lvlH,
                        hasCoarse ? pyrWidth_[coarseLvl] : 0u,
                        hasCoarse ? pyrHeight_[coarseLvl] : 0u,
                        kSearchRad[ulvl], hasCoarse ? 1u : 0u, 1u, 0u
                    };
                    cmdList->SetPipelineState(flowEstPso_.Get());
                    cmdList->SetComputeRootSignature(flowEstRootSig_.Get());
                    cmdList->SetComputeRoot32BitConstants(0, 8, cb, 0);
                    cmdList->SetComputeRootDescriptorTable(1, GpuAt(PyrSrvRel(currBank_, ulvl)));
                    cmdList->SetComputeRootDescriptorTable(2, GpuAt(PyrSrvRel(prevBank, ulvl)));
                    cmdList->SetComputeRootDescriptorTable(3, GpuAt(FlowBwdSrvRel(coarseLvl)));
                    cmdList->SetComputeRootDescriptorTable(4, GpuAt(kFlowTempUavRel));
                    cmdList->Dispatch((lvlW + 15u) / 16u, (lvlH + 15u) / 16u, 1);
                }
                Transition(cmdList, flowTemp_.Get(), flowTempState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Transition(cmdList, flowBwd_[ulvl].Get(), flowBwdState_[ulvl], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                {
                    const uint32_t fcb[8] = {lvlW, lvlH, 0u, 0u, 0u, 0u, 0u, 0u};
                    cmdList->SetPipelineState(filterPso_.Get());
                    cmdList->SetComputeRootSignature(filterRootSig_.Get());
                    cmdList->SetComputeRoot32BitConstants(0, 8, fcb, 0);
                    cmdList->SetComputeRootDescriptorTable(1, GpuAt(kFlowTempSrvRel));
                    cmdList->SetComputeRootDescriptorTable(2, GpuAt(PyrSrvRel(currBank_, ulvl)));
                    cmdList->SetComputeRootDescriptorTable(3, GpuAt(FlowBwdUavRel(ulvl)));
                    cmdList->Dispatch((lvlW + 15u) / 16u, (lvlH + 15u) / 16u, 1);
                }
                Transition(cmdList, flowBwd_[ulvl].Get(), flowBwdState_[ulvl], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
        }

        // 3. Sharp L0 (960x540) Disocclusion + Auto Static-HUD Masks
        Transition(cmdList, motionMaskTex_.Get(), motionMaskState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(cmdList, hudAccum_[currBank_].Get(), hudAccumState_[currBank_], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(cmdList, hudAccum_[prevBank].Get(), hudAccumState_[prevBank], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        {
            struct MaskCB {
                uint32_t flowW;
                uint32_t flowH;
                uint32_t sceneCut;
                uint32_t enableHudMask;
                float disocclusionBias;
                uint32_t hasPrevHistory;
                uint32_t pad0;
                uint32_t pad1;
            } mcb{
                pyrWidth_[0], pyrHeight_[0],
                isSceneCut ? 1u : 0u,
                settings.fgHudMask ? 1u : 0u,
                settings.fgDisocclusionBias,
                hadPrevHistory ? 1u : 0u,
                0u, 0u
            };
            cmdList->SetPipelineState(maskPso_.Get());
            cmdList->SetComputeRootSignature(maskRootSig_.Get());
            cmdList->SetComputeRoot32BitConstants(0, 8, &mcb, 0);
            cmdList->SetComputeRootDescriptorTable(1, GpuAt(FlowFwdSrvRel(0)));
            cmdList->SetComputeRootDescriptorTable(2, GpuAt(FlowBwdSrvRel(0)));
            cmdList->SetComputeRootDescriptorTable(3, GpuAt(PyrSrvRel(prevBank, 0)));
            cmdList->SetComputeRootDescriptorTable(4, GpuAt(PyrSrvRel(currBank_, 0)));
            cmdList->SetComputeRootDescriptorTable(5, GpuAt(HudSrvRel(prevBank)));
            cmdList->SetComputeRootDescriptorTable(6, GpuAt(kMaskUavRel));
            cmdList->SetComputeRootDescriptorTable(7, GpuAt(HudUavRel(currBank_)));
            cmdList->Dispatch((pyrWidth_[0] + 15u) / 16u, (pyrHeight_[0] + 15u) / 16u, 1);
        }
        Transition(cmdList, motionMaskTex_.Get(), motionMaskState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(cmdList, hudAccum_[currBank_].Get(), hudAccumState_[currBank_], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    if (queryHeap) {
        cmdList->EndQuery(queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, qOpticalFlowEnd);
    }

    // 4. Shared-Flow 2D Temporal Super-Resolution (1080p -> outWidth x outHeight linear R16G16B16A16F)
    Transition(cmdList, tsrHistory_[prevBank].Get(), tsrHistoryState_[prevBank], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cmdList, tsrHistory_[currBank_].Get(), tsrHistoryState_[currBank_], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    {
        const bool writeSdrDirectly = (settings.frameGenMode == FrameGenMode::Off);
        struct TsrCB {
            uint32_t srcW;
            uint32_t srcH;
            uint32_t dstW;
            uint32_t dstH;
            uint32_t flowW;
            uint32_t flowH;
            uint32_t upscaleMode;
            uint32_t hasHistory;
            uint32_t sceneCut;
            uint32_t enableCas;
            float casSharpness;
            float tsrStability;
            uint32_t writeSdr;
            uint32_t debugView;
            uint32_t frameIndex;
            uint32_t pad0;
        } tcb{
            srcWidth, srcHeight,
            outWidth, outHeight,
            pyrWidth_[0], pyrHeight_[0],
            static_cast<uint32_t>(settings.upscaleMode),
            hadPrevHistory ? 1u : 0u,
            isSceneCut ? 1u : 0u,
            settings.enableCas ? 1u : 0u,
            settings.casSharpness,
            settings.tsrStability,
            writeSdrDirectly ? 1u : 0u,
            static_cast<uint32_t>(settings.motionDebugView),
            frameIndex,
            0u
        };

        cmdList->SetPipelineState(tsrPso_.Get());
        cmdList->SetComputeRootSignature(tsrRootSig_.Get());
        cmdList->SetComputeRoot32BitConstants(0, 16, &tcb, 0);
        cmdList->SetComputeRootDescriptorTable(1, src1080SrvGpu);
        cmdList->SetComputeRootDescriptorTable(2, GpuAt(TsrSrvRel(prevBank)));
        cmdList->SetComputeRootDescriptorTable(3, GpuAt(FlowBwdSrvRel(0)));
        cmdList->SetComputeRootDescriptorTable(4, GpuAt(kMaskSrvRel));
        cmdList->SetComputeRootDescriptorTable(5, GpuAt(FlowFwdSrvRel(0)));
        cmdList->SetComputeRootDescriptorTable(6, GpuAt(TsrUavRel(currBank_)));
        cmdList->SetComputeRootDescriptorTable(7, scaledSdrUavGpu);
        cmdList->Dispatch((outWidth + 15u) / 16u, (outHeight + 15u) / 16u, 1);
    }
    Transition(cmdList, tsrHistory_[currBank_].Get(), tsrHistoryState_[currBank_], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    if (queryHeap) {
        cmdList->EndQuery(queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, qTsrEnd);
    }

    if (hadPrevHistory) {
        hasPair_ = true;
    }
    hasHistory_ = true;
}

void MotionEngine::RecordFrameGenSynthesize(
    ID3D12GraphicsCommandList* cmdList,
    D3D12_GPU_DESCRIPTOR_HANDLE scaledSdrUavGpu,
    uint32_t outWidth,
    uint32_t outHeight,
    float alpha,
    const RenderSettings& settings,
    bool isSceneCut,
    uint32_t frameIndex) {
    if (!initialized_ || !hasHistory_) return;

    const uint32_t bankB = currBank_;
    const uint32_t bankA = hasPair_ ? (1u - currBank_) : currBank_;

    Transition(cmdList, tsrHistory_[bankA].Get(), tsrHistoryState_[bankA], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cmdList, tsrHistory_[bankB].Get(), tsrHistoryState_[bankB], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cmdList, flowFwd_[0].Get(), flowFwdState_[0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cmdList, flowBwd_[0].Get(), flowBwdState_[0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cmdList, motionMaskTex_.Get(), motionMaskState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    struct FgCB {
        uint32_t dstW;
        uint32_t dstH;
        uint32_t flowW;
        uint32_t flowH;
        float alpha;
        uint32_t sceneCut;
        uint32_t enableCas;
        float casSharpness;
        uint32_t enableHudMask;
        uint32_t debugView;
        uint32_t frameIndex;
        uint32_t hasPrevHistory;
    } fgcb{
        outWidth,
        outHeight,
        pyrWidth_[0],
        pyrHeight_[0],
        alpha,
        isSceneCut ? 1u : 0u,
        settings.enableCas ? 1u : 0u,
        settings.casSharpness,
        settings.fgHudMask ? 1u : 0u,
        static_cast<uint32_t>(settings.motionDebugView),
        frameIndex,
        hasPair_ ? 1u : 0u,
    };

    cmdList->SetPipelineState(fgSynthPso_.Get());
    cmdList->SetComputeRootSignature(fgSynthRootSig_.Get());
    cmdList->SetComputeRoot32BitConstants(0, 12, &fgcb, 0);
    cmdList->SetComputeRootDescriptorTable(1, GpuAt(TsrSrvRel(bankA)));
    cmdList->SetComputeRootDescriptorTable(2, GpuAt(TsrSrvRel(bankB)));
    cmdList->SetComputeRootDescriptorTable(3, GpuAt(FlowFwdSrvRel(0)));
    cmdList->SetComputeRootDescriptorTable(4, GpuAt(FlowBwdSrvRel(0)));
    cmdList->SetComputeRootDescriptorTable(5, GpuAt(kMaskSrvRel));
    cmdList->SetComputeRootDescriptorTable(6, scaledSdrUavGpu);
    cmdList->Dispatch((outWidth + 15u) / 16u, (outHeight + 15u) / 16u, 1);
}

}  // namespace fb
