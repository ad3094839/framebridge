#include "render/dml_neural_fg.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <vector>

#if defined(FB_HAS_ORT_HEADERS)
#include <onnxruntime_cxx_api.h>
#include <dml_provider_factory.h>
#endif

using Microsoft::WRL::ComPtr;

namespace fb {

namespace {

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

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

constexpr uint32_t kInAUavRel = 0u;
constexpr uint32_t kInASrvRel = 1u;
constexpr uint32_t kInBUavRel = 2u;
constexpr uint32_t kInBSrvRel = 3u;
constexpr uint32_t kOutUavRel = 4u;
constexpr uint32_t kOutSrvRel = 5u;

}  // namespace

struct DmlNeuralFg::OrtState {
#if defined(FB_HAS_ORT_HEADERS)
    const OrtApi* api = nullptr;
    const OrtDmlApi* dmlApi = nullptr;
    Ort::Env env{nullptr};
    Ort::Session session{nullptr};
    Ort::MemoryInfo memInfo{nullptr};
    void* gpuAllocInA = nullptr;
    void* gpuAllocInB = nullptr;
    void* gpuAllocOut = nullptr;
    bool dualInput = true;
    bool useFp16 = false;
    std::string inputName0 = "img0";
    std::string inputName1 = "img1";
    std::string outputName = "middle";
#else
    int unused = 0;
#endif
};

DmlNeuralFg::~DmlNeuralFg() {
    Shutdown();
}

bool DmlNeuralFg::Initialize(
    ID3D12Device* device,
    ID3D12CommandQueue* mainQueue,
    ID3D12DescriptorHeap* srvUavHeap,
    uint32_t srvUavDescSize,
    uint32_t descriptorBaseOffset,
    const std::wstring& exeDir,
    const std::wstring& shaderDir,
    std::string* outError) {
    Shutdown();

    srvUavHeap_ = srvUavHeap;
    srvUavDescSize_ = srvUavDescSize;
    descBase_ = descriptorBaseOffset;

    HRESULT hr = DMLCreateDevice(device, DML_CREATE_DEVICE_FLAG_NONE, IID_PPV_ARGS(&dmlDevice_));
    if (FAILED(hr)) {
        statusMsg_ = HrMsg("DMLCreateDevice", hr);
        if (outError) *outError = statusMsg_;
        return false;
    }

    // Dedicated Async Compute queue + persistent GPU-to-GPU sync fences
    D3D12_COMMAND_QUEUE_DESC cqDesc{};
    cqDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    cqDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    hr = device->CreateCommandQueue(&cqDesc, IID_PPV_ARGS(&dmlQueue_));
    if (FAILED(hr)) {
        dmlQueue_ = mainQueue;
    }

    hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&packDoneFence_));
    if (FAILED(hr)) {
        statusMsg_ = HrMsg("CreateFence packDone", hr);
        return false;
    }
    hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&dmlDoneFence_));
    if (FAILED(hr)) {
        statusMsg_ = HrMsg("CreateFence dmlDone", hr);
        return false;
    }
    queueIdleEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    for (uint32_t i = 0; i < 3; ++i) {
        hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&unpackAllocs_[i]));
        if (FAILED(hr)) {
            statusMsg_ = HrMsg("CreateCommandAllocator unpack", hr);
            return false;
        }
    }

    if (!CreateResourcesAndPipelines(device, shaderDir, outError)) {
        statusMsg_ = outError ? *outError : "Failed to initialize DML tensor resources";
        return false;
    }

    const std::filesystem::path modelPath = std::filesystem::path(exeDir) / L"models" / L"rife.onnx";
    const std::filesystem::path ortDllPath = std::filesystem::path(exeDir) / L"onnxruntime.dll";

#if defined(FB_HAS_ORT_HEADERS)
    if (std::filesystem::exists(modelPath) && std::filesystem::exists(ortDllPath)) {
        ort_ = new OrtState();
        try {
            ort_->api = OrtGetApiBase()->GetApi(ORT_API_VERSION);
            if (!ort_->api) {
                throw std::runtime_error("OrtGetApiBase returned null");
            }
            const void* epApiPtr = nullptr;
            Ort::ThrowOnError(ort_->api->GetExecutionProviderApi("DML", ORT_API_VERSION, &epApiPtr));
            ort_->dmlApi = reinterpret_cast<const OrtDmlApi*>(epApiPtr);
            if (!ort_->dmlApi) {
                throw std::runtime_error("OrtDmlApi unavailable");
            }

            ort_->env = Ort::Env(ORT_LOGGING_LEVEL_WARNING, "framebridge_dml");
            Ort::SessionOptions opts;
            opts.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
            opts.DisableMemPattern();
            opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
            Ort::ThrowOnError(ort_->dmlApi->SessionOptionsAppendExecutionProvider_DML1(opts, dmlDevice_.Get(), dmlQueue_.Get()));

            ort_->session = Ort::Session(ort_->env, modelPath.c_str(), opts);
            ort_->memInfo = Ort::MemoryInfo("DML", OrtAllocatorType::OrtDeviceAllocator, 0, OrtMemType::OrtMemTypeDefault);

            Ort::AllocatorWithDefaultOptions alloc;
            const size_t nIn = ort_->session.GetInputCount();
            const size_t nOut = ort_->session.GetOutputCount();

            if (nIn >= 2) {
                ort_->dualInput = true;
                ort_->inputName0 = ort_->session.GetInputNameAllocated(0, alloc).get();
                ort_->inputName1 = ort_->session.GetInputNameAllocated(1, alloc).get();
            } else if (nIn == 1) {
                ort_->dualInput = false;
                ort_->inputName0 = ort_->session.GetInputNameAllocated(0, alloc).get();
            }

            if (nIn > 0) {
                const auto dt = ort_->session.GetInputTypeInfo(0).GetTensorTypeAndShapeInfo().GetElementType();
                ort_->useFp16 = (dt == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16);
            }
            if (nOut > 0) {
                ort_->outputName = ort_->session.GetOutputNameAllocated(0, alloc).get();
            }

            Ort::ThrowOnError(ort_->dmlApi->CreateGPUAllocationFromD3DResource(inTensorBufA_.Get(), &ort_->gpuAllocInA));
            Ort::ThrowOnError(ort_->dmlApi->CreateGPUAllocationFromD3DResource(inTensorBufB_.Get(), &ort_->gpuAllocInB));
            Ort::ThrowOnError(ort_->dmlApi->CreateGPUAllocationFromD3DResource(outTensorBuf_.Get(), &ort_->gpuAllocOut));

            modelReady_ = true;
            statusMsg_ = ort_->useFp16
                ? "Active: Async DirectML 1.15 + RIFE FP16 + 1440p HF"
                : "Active: Async DirectML 1.15 + RIFE v4.25 + 1440p HF";
        } catch (const std::exception& ex) {
            modelReady_ = false;
            statusMsg_ = std::string("DML EP init fallback to HLSL Flow v2: ") + ex.what();
            delete ort_;
            ort_ = nullptr;
        }
    } else {
        (void)mainQueue;
        modelReady_ = false;
        statusMsg_ = "DirectML 1.15 ready; run scripts\\fetch_rife_dml.ps1 to enable RIFE (using HLSL Flow v2)";
    }
#else
    (void)mainQueue;
    (void)ortDllPath;
    modelReady_ = false;
    if (std::filesystem::exists(modelPath)) {
        statusMsg_ = "rife.onnx found; run scripts\\fetch_rife_dml.ps1 & rebuild for ORT DirectML (using HLSL Flow v2)";
    } else {
        statusMsg_ = "DirectML 1.15 ready; run scripts\\fetch_rife_dml.ps1 to enable RIFE (using HLSL Flow v2)";
    }
#endif

    return true;
}

void DmlNeuralFg::WaitForComputeQueue() {
    if (!dmlQueue_ || !dmlDoneFence_ || !queueIdleEvent_) return;
    const uint64_t fv = ++syncFenceVal_;
    dmlQueue_->Signal(dmlDoneFence_.Get(), fv);
    if (dmlDoneFence_->GetCompletedValue() < fv) {
        dmlDoneFence_->SetEventOnCompletion(fv, queueIdleEvent_);
        WaitForSingleObject(queueIdleEvent_, INFINITE);
    }
}

void DmlNeuralFg::Shutdown() {
    WaitForComputeQueue();
    modelReady_ = false;
    if (ort_) {
#if defined(FB_HAS_ORT_HEADERS)
        if (ort_->dmlApi) {
            if (ort_->gpuAllocInA) ort_->dmlApi->FreeGPUAllocation(ort_->gpuAllocInA);
            if (ort_->gpuAllocInB) ort_->dmlApi->FreeGPUAllocation(ort_->gpuAllocInB);
            if (ort_->gpuAllocOut) ort_->dmlApi->FreeGPUAllocation(ort_->gpuAllocOut);
        }
#endif
        delete ort_;
        ort_ = nullptr;
    }

    for (auto& alloc : unpackAllocs_) alloc.Reset();
    ioPso_.Reset();
    ioRootSig_.Reset();
    outTensorBuf_.Reset();
    inTensorBufB_.Reset();
    inTensorBufA_.Reset();
    packDoneFence_.Reset();
    dmlDoneFence_.Reset();
    dmlQueue_.Reset();
    dmlDevice_.Reset();

    if (queueIdleEvent_) {
        CloseHandle(queueIdleEvent_);
        queueIdleEvent_ = nullptr;
    }
}

bool DmlNeuralFg::CreateResourcesAndPipelines(
    ID3D12Device* device,
    const std::wstring& shaderDir,
    std::string* outError) {
    const uint64_t inABytes = 1ULL * 7ULL * kTensorHeight * kTensorWidth * 4ULL;
    const uint64_t inBBytes = 1ULL * 3ULL * kTensorHeight * kTensorWidth * 4ULL;
    const uint64_t outBytes = 1ULL * 3ULL * kTensorHeight * kTensorWidth * 4ULL;

    D3D12_HEAP_PROPERTIES defProp{D3D12_HEAP_TYPE_DEFAULT};
    auto makeBuf = [&](uint64_t bytes, ComPtr<ID3D12Resource>& outBuf, const char* name) -> bool {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = (bytes + 255ULL) & ~255ULL;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        HRESULT hr = device->CreateCommittedResource(
            &defProp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&outBuf));
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg(name, hr);
            return false;
        }
        return true;
    };

    if (!makeBuf(inABytes, inTensorBufA_, "dmlInTensorBufA")) return false;
    if (!makeBuf(inBBytes, inTensorBufB_, "dmlInTensorBufB")) return false;
    if (!makeBuf(outBytes, outTensorBuf_, "dmlOutTensorBuf")) return false;
    inBufAState_ = D3D12_RESOURCE_STATE_COMMON;
    inBufBState_ = D3D12_RESOURCE_STATE_COMMON;
    outBufState_ = D3D12_RESOURCE_STATE_COMMON;

    auto cpuAt = [&](uint32_t relIdx) {
        auto h = srvUavHeap_->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(descBase_ + relIdx) * srvUavDescSize_;
        return h;
    };

    auto makeRawBufViews = [&](ID3D12Resource* res, uint64_t bytes, uint32_t uavRel, uint32_t srvRel) {
        const UINT numUint32 = static_cast<UINT>((bytes + 3ULL) / 4ULL);
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = numUint32;
        ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(res, nullptr, &ud, cpuAt(uavRel));

        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_TYPELESS;
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.NumElements = numUint32;
        sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(res, &sd, cpuAt(srvRel));
    };

    makeRawBufViews(inTensorBufA_.Get(), inABytes, kInAUavRel, kInASrvRel);
    makeRawBufViews(inTensorBufB_.Get(), inBBytes, kInBUavRel, kInBSrvRel);
    makeRawBufViews(outTensorBuf_.Get(), outBytes, kOutUavRel, kOutSrvRel);

    D3D12_DESCRIPTOR_RANGE ranges[7]{};
    D3D12_ROOT_PARAMETER params[8]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.Num32BitValues = 16;

    for (uint32_t i = 0; i < 4; ++i) {
        ranges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[i].NumDescriptors = 1;
        ranges[i].BaseShaderRegister = i;
        params[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1 + i].DescriptorTable.NumDescriptorRanges = 1;
        params[1 + i].DescriptorTable.pDescriptorRanges = &ranges[i];
    }
    for (uint32_t i = 0; i < 3; ++i) {
        const uint32_t r = 4u + i;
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
    rsDesc.NumParameters = 8;
    rsDesc.pParameters = params;
    rsDesc.NumStaticSamplers = 1;
    rsDesc.pStaticSamplers = &sampler;

    ComPtr<ID3DBlob> sigBlob, errBlob;
    HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("Serialize dmlIoRootSig", hr);
        return false;
    }
    hr = device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&ioRootSig_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("Create dmlIoRootSig", hr);
        return false;
    }

    std::vector<uint8_t> bytes;
    const std::wstring csoPath = shaderDir + L"\\dml_tensor_io.cso";
    if (!LoadBinaryFile(csoPath, bytes)) {
        if (outError) *outError = "Failed to load dml_tensor_io.cso: " + WideToUtf8(csoPath);
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = ioRootSig_.Get();
    psoDesc.CS = {bytes.data(), bytes.size()};
    hr = device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&ioPso_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateComputePipelineState dml_tensor_io", hr);
        return false;
    }
    return true;
}

void DmlNeuralFg::TransitionBuf(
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

D3D12_GPU_DESCRIPTOR_HANDLE DmlNeuralFg::GpuAt(uint32_t relIdx) const {
    auto h = srvUavHeap_->GetGPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<UINT64>(descBase_ + relIdx) * srvUavDescSize_;
    return h;
}

bool DmlNeuralFg::Execute(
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
    uint32_t frameIndex) {
#if defined(FB_HAS_ORT_HEADERS)
    if (!modelReady_ || !ort_) return false;
    if (ort_->dualInput && std::abs(alpha - 0.5f) > 0.15f) {
        return false;
    }

    const uint32_t tensorFmt = (ort_->dualInput && !ort_->useFp16) ? 0u : 1u;

    // 1. Pack Frame A & Frame B into GPU tensor buffer(s) on mainCmdList
    TransitionBuf(mainCmdList, inTensorBufA_.Get(), inBufAState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    TransitionBuf(mainCmdList, inTensorBufB_.Get(), inBufBState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    TransitionBuf(mainCmdList, outTensorBuf_.Get(), outBufState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    struct IoCB {
        uint32_t tensorW;
        uint32_t tensorH;
        uint32_t activeW;
        uint32_t activeH;
        uint32_t dstW;
        uint32_t dstH;
        float alpha;
        uint32_t passMode;
        uint32_t tensorFormat;
        uint32_t enableHudMask;
        uint32_t enableCas;
        float casSharpness;
        uint32_t frameIndex;
        uint32_t pad0;
        uint32_t pad1;
        uint32_t pad2;
    } cb{
        kTensorWidth, kTensorHeight,
        kActiveWidth, kActiveHeight,
        outWidth, outHeight,
        alpha, 0u, tensorFmt,
        settings.fgHudMask ? 1u : 0u,
        settings.enableCas ? 1u : 0u,
        settings.casSharpness,
        frameIndex,
        0u, 0u, 0u
    };

    mainCmdList->SetPipelineState(ioPso_.Get());
    mainCmdList->SetComputeRootSignature(ioRootSig_.Get());
    mainCmdList->SetComputeRoot32BitConstants(0, 16, &cb, 0);
    mainCmdList->SetComputeRootDescriptorTable(1, tsrFrameASrvGpu);
    mainCmdList->SetComputeRootDescriptorTable(2, tsrFrameBSrvGpu);
    mainCmdList->SetComputeRootDescriptorTable(3, motionMaskSrvGpu);
    mainCmdList->SetComputeRootDescriptorTable(4, GpuAt(kOutSrvRel));
    mainCmdList->SetComputeRootDescriptorTable(5, GpuAt(kInAUavRel));
    mainCmdList->SetComputeRootDescriptorTable(6, GpuAt(kInBUavRel));
    mainCmdList->SetComputeRootDescriptorTable(7, scaledSdrUavGpu);
    const uint32_t gx = (tensorFmt == 0u) ? ((kTensorWidth + 15u) / 16u) : (((kTensorWidth / 2u) + 15u) / 16u);
    mainCmdList->Dispatch(gx, (kTensorHeight + 15u) / 16u, 1);

    // Shared resources must be COMMON before cross-queue Async Compute access
    TransitionBuf(mainCmdList, inTensorBufA_.Get(), inBufAState_, D3D12_RESOURCE_STATE_COMMON);
    TransitionBuf(mainCmdList, inTensorBufB_.Get(), inBufBState_, D3D12_RESOURCE_STATE_COMMON);
    TransitionBuf(mainCmdList, outTensorBuf_.Get(), outBufState_, D3D12_RESOURCE_STATE_COMMON);

    mainCmdList->Close();
    ID3D12CommandList* packLists[] = {mainCmdList};
    mainQueue->ExecuteCommandLists(1, packLists);

    // GPU-to-GPU fence handoff (zero CPU WaitForSingleObject stall!)
    const uint64_t fVal = ++syncFenceVal_;
    mainQueue->Signal(packDoneFence_.Get(), fVal);
    dmlQueue_->Wait(packDoneFence_.Get(), fVal);

    bool runOk = true;
    try {
        const auto elemType = ort_->useFp16 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16 : ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
        const size_t elemSize = ort_->useFp16 ? 2ULL : 4ULL;
        const std::array<int64_t, 4> shape3ch{1, 3, kTensorHeight, kTensorWidth};
        const std::array<int64_t, 4> shape7ch{1, 7, kTensorHeight, kTensorWidth};
        const size_t bytes3ch = 3ULL * kTensorHeight * kTensorWidth * elemSize;
        const size_t bytes7ch = 7ULL * kTensorHeight * kTensorWidth * elemSize;

        Ort::Value outTensor = Ort::Value::CreateTensor(
            ort_->memInfo, ort_->gpuAllocOut, bytes3ch, shape3ch.data(), shape3ch.size(), elemType);
        Ort::IoBinding binding(ort_->session);

        if (ort_->dualInput) {
            Ort::Value inA = Ort::Value::CreateTensor(
                ort_->memInfo, ort_->gpuAllocInA, bytes3ch, shape3ch.data(), shape3ch.size(), elemType);
            Ort::Value inB = Ort::Value::CreateTensor(
                ort_->memInfo, ort_->gpuAllocInB, bytes3ch, shape3ch.data(), shape3ch.size(), elemType);
            binding.BindInput(ort_->inputName0.c_str(), inA);
            binding.BindInput(ort_->inputName1.c_str(), inB);
            binding.BindOutput(ort_->outputName.c_str(), outTensor);
            ort_->session.Run(Ort::RunOptions{nullptr}, binding);
        } else {
            Ort::Value in7 = Ort::Value::CreateTensor(
                ort_->memInfo, ort_->gpuAllocInA, bytes7ch, shape7ch.data(), shape7ch.size(), elemType);
            binding.BindInput(ort_->inputName0.c_str(), in7);
            binding.BindOutput(ort_->outputName.c_str(), outTensor);
            ort_->session.Run(Ort::RunOptions{nullptr}, binding);
        }
    } catch (const std::exception& ex) {
        statusMsg_ = std::string("DML inference fallback to HLSL Flow v2: ") + ex.what();
        modelReady_ = false;
        runOk = false;
    }

    dmlQueue_->Signal(dmlDoneFence_.Get(), fVal);
    mainQueue->Wait(dmlDoneFence_.Get(), fVal);

    // Re-open mainCmdList using per-slot unpack allocator (caller's primary cmdAlloc remains untouched & safe)
    auto* unpackAlloc = unpackAllocs_[slotIdx % 3u].Get();
    unpackAlloc->Reset();
    mainCmdList->Reset(unpackAlloc, nullptr);
    ID3D12DescriptorHeap* heaps[] = {srvUavHeap_};
    mainCmdList->SetDescriptorHeaps(1, heaps);

    if (!runOk) {
        return false;
    }

    // 2. Unpack [1, 3, H, W] -> 1440p Edge-Adaptive + HF Detail Injection + CAS + HUD + IGN dither
    TransitionBuf(mainCmdList, outTensorBuf_.Get(), outBufState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    cb.passMode = 1u;
    mainCmdList->SetPipelineState(ioPso_.Get());
    mainCmdList->SetComputeRootSignature(ioRootSig_.Get());
    mainCmdList->SetComputeRoot32BitConstants(0, 16, &cb, 0);
    mainCmdList->SetComputeRootDescriptorTable(1, tsrFrameASrvGpu);
    mainCmdList->SetComputeRootDescriptorTable(2, tsrFrameBSrvGpu);
    mainCmdList->SetComputeRootDescriptorTable(3, motionMaskSrvGpu);
    mainCmdList->SetComputeRootDescriptorTable(4, GpuAt(kOutSrvRel));
    mainCmdList->SetComputeRootDescriptorTable(5, GpuAt(kInAUavRel));
    mainCmdList->SetComputeRootDescriptorTable(6, GpuAt(kInBUavRel));
    mainCmdList->SetComputeRootDescriptorTable(7, scaledSdrUavGpu);
    mainCmdList->Dispatch((outWidth + 15u) / 16u, (outHeight + 15u) / 16u, 1);
    return true;
#else
    (void)slotIdx; (void)mainCmdList; (void)mainQueue;
    (void)tsrFrameASrvGpu; (void)tsrFrameBSrvGpu; (void)motionMaskSrvGpu; (void)scaledSdrUavGpu;
    (void)outWidth; (void)outHeight; (void)alpha; (void)settings; (void)frameIndex;
    return false;
#endif
}

}  // namespace fb
