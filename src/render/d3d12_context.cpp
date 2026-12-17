#include "render/d3d12_context.h"

#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "imgui_impl_win32.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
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

// Simple allocator for ImGui DX12 SRV heap slots [16..63]
struct ImGuiSrvAllocator {
    ID3D12DescriptorHeap* heap = nullptr;
    uint32_t descSize = 0;
    uint64_t usedMask = 0xFFFFULL;  // reserve 0..15 for app compute/graphics descriptors
};
static ImGuiSrvAllocator g_srvAlloc{};

void ImGuiAllocSrv(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* outCpu, D3D12_GPU_DESCRIPTOR_HANDLE* outGpu) {
    for (uint32_t i = 16; i < 64; ++i) {
        if ((g_srvAlloc.usedMask & (1ULL << i)) == 0) {
            g_srvAlloc.usedMask |= (1ULL << i);
            auto cpu = g_srvAlloc.heap->GetCPUDescriptorHandleForHeapStart();
            auto gpu = g_srvAlloc.heap->GetGPUDescriptorHandleForHeapStart();
            cpu.ptr += static_cast<SIZE_T>(i) * g_srvAlloc.descSize;
            gpu.ptr += static_cast<UINT64>(i) * g_srvAlloc.descSize;
            *outCpu = cpu;
            *outGpu = gpu;
            return;
        }
    }
}

void ImGuiFreeSrv(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE) {
    const auto base = g_srvAlloc.heap->GetCPUDescriptorHandleForHeapStart().ptr;
    const uint32_t idx = static_cast<uint32_t>((cpu.ptr - base) / g_srvAlloc.descSize);
    if (idx >= 16 && idx < 64) {
        g_srvAlloc.usedMask &= ~(1ULL << idx);
    }
}

void TransitionResource(
    ID3D12GraphicsCommandList* cmd,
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
    cmd->ResourceBarrier(1, &b);
    curState = targetState;
}

}  // namespace

D3D12Context::~D3D12Context() {
    Shutdown();
}

bool D3D12Context::Initialize(HWND hwnd, uint32_t width, uint32_t height, const std::wstring& shaderDir, std::string* outError) {
    width_ = width;
    height_ = height;
    telemetry_.outputWidth = width;
    telemetry_.outputHeight = height;

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    qpcFreqMs_ = 1000.0 / static_cast<double>(freq.QuadPart);

    UINT factoryFlags = 0;
#ifdef _DEBUG
    ComPtr<ID3D12Debug> debugCtrl;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugCtrl)))) {
        debugCtrl->EnableDebugLayer();
        factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
    }
#endif

    HRESULT hr = CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&factory_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateDXGIFactory2", hr);
        return false;
    }

    // Explicitly pick High-Performance GPU (AMD Radeon RX 9070, bypassing Ryzen iGPU)
    ComPtr<IDXGIAdapter1> adapter;
    hr = factory_->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
    if (FAILED(hr) || !adapter) {
        if (outError) *outError = HrMsg("EnumAdapterByGpuPreference", hr);
        return false;
    }

    DXGI_ADAPTER_DESC1 desc{};
    adapter->GetDesc1(&desc);
    telemetry_.adapterName = WideToUtf8(desc.Description);

    hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("D3D12CreateDevice", hr);
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    hr = device_->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&cmdQueue_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateCommandQueue", hr);
        return false;
    }

    UINT64 tsFreq = 0;
    if (SUCCEEDED(cmdQueue_->GetTimestampFrequency(&tsFreq)) && tsFreq > 0) {
        gpuTickMs_ = 1000.0 / static_cast<double>(tsFreq);
    }

    BOOL allowTearing = FALSE;
    if (SUCCEEDED(factory_->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing)))) {
        telemetry_.tearingSupported = (allowTearing == TRUE);
    }

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.BufferCount = kFrameCount;
    scDesc.Width = width_;
    scDesc.Height = height_;
    scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scDesc.SampleDesc.Count = 1;
    scDesc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                   (telemetry_.tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);

    ComPtr<IDXGISwapChain1> sc1;
    hr = factory_->CreateSwapChainForHwnd(cmdQueue_.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1);
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateSwapChainForHwnd", hr);
        return false;
    }
    factory_->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    hr = sc1.As(&swapChain_);
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("QueryInterface IDXGISwapChain4", hr);
        return false;
    }
    swapChain_->SetMaximumFrameLatency(1);
    waitableObject_ = swapChain_->GetFrameLatencyWaitableObject();

    // Heaps: 5 RTVs (3 backbuffers + postFx1080Tex_ + reshadePingTex_), 64 SRV/UAVs
    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
    rtvHeapDesc.NumDescriptors = kFrameCount + 2;
    rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hr = device_->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateDescriptorHeap RTV", hr);
        return false;
    }
    rtvDescSize_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{};
    srvHeapDesc.NumDescriptors = 128;  // 0..15 app, 16..63 ImGui, 64..127 MotionEngine
    srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = device_->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvUavHeap_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateDescriptorHeap SRV/UAV", hr);
        return false;
    }
    srvUavDescSize_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    for (uint32_t i = 0; i < kFrameCount; ++i) {
        hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&cmdAllocators_[i]));
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("CreateCommandAllocator", hr);
            return false;
        }
    }
    hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, cmdAllocators_[0].Get(), nullptr, IID_PPV_ARGS(&cmdList_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateCommandList", hr);
        return false;
    }
    cmdList_->Close();

    hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateFence", hr);
        return false;
    }
    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    // Query heap for GPU pass timestamps (8 queries per frame * 3 frames = 24)
    D3D12_QUERY_HEAP_DESC qhDesc{};
    qhDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhDesc.Count = kFrameCount * kQueriesPerFrame;
    device_->CreateQueryHeap(&qhDesc, IID_PPV_ARGS(&queryHeap_));

    D3D12_HEAP_PROPERTIES rbProp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rbDesc{};
    rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbDesc.Width = kFrameCount * kQueriesPerFrame * sizeof(uint64_t);
    rbDesc.Height = 1;
    rbDesc.DepthOrArraySize = 1;
    rbDesc.MipLevels = 1;
    rbDesc.SampleDesc.Count = 1;
    rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    device_->CreateCommittedResource(&rbProp, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&queryReadback_));

    if (!CreateRenderTargets(outError)) return false;
    if (!CreatePipelineStates(shaderDir, outError)) return false;
    if (!InitImGui(hwnd, outError)) return false;

    return true;
}

bool D3D12Context::CreateRenderTargets(std::string* outError) {
    auto rtvCpu = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    for (uint32_t i = 0; i < kFrameCount; ++i) {
        HRESULT hr = swapChain_->GetBuffer(i, IID_PPV_ARGS(&backBuffers_[i]));
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("GetBuffer", hr);
            return false;
        }
        backBufferRtvs_[i] = rtvCpu;
        device_->CreateRenderTargetView(backBuffers_[i].Get(), nullptr, backBufferRtvs_[i]);
        rtvCpu.ptr += rtvDescSize_;
    }

    // 3-slot persistent upload buffer for capture frames
    D3D12_HEAP_PROPERTIES upProp{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC upDesc{};
    upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    upDesc.Width = static_cast<UINT64>(kSlotBytes) * kFrameCount;
    upDesc.Height = 1;
    upDesc.DepthOrArraySize = 1;
    upDesc.MipLevels = 1;
    upDesc.SampleDesc.Count = 1;
    upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    HRESULT hr = device_->CreateCommittedResource(
        &upProp, D3D12_HEAP_FLAG_NONE, &upDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&uploadRingBuffer_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateCommittedResource uploadRing", hr);
        return false;
    }
    hr = uploadRingBuffer_->Map(0, nullptr, reinterpret_cast<void**>(&mappedUploadPtr_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("Map uploadRing", hr);
        return false;
    }

    // ReShade per-pass CBV upload buffer (3 frames * 64 passes * 256 bytes = 48 KB)
    D3D12_RESOURCE_DESC rsCbDesc = upDesc;
    rsCbDesc.Width = static_cast<UINT64>(kFrameCount) * kMaxReShadePasses * kReShadeCbStride;
    hr = device_->CreateCommittedResource(
        &upProp, D3D12_HEAP_FLAG_NONE, &rsCbDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&reshadeCbBuffer_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateCommittedResource reshadeCbBuffer", hr);
        return false;
    }
    hr = reshadeCbBuffer_->Map(0, nullptr, reinterpret_cast<void**>(&mappedReShadeCbPtr_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("Map reshadeCbBuffer", hr);
        return false;
    }

    D3D12_HEAP_PROPERTIES defProp{D3D12_HEAP_TYPE_DEFAULT};

    // 1920x1080 linear RGBA16F intermediate textures
    D3D12_RESOURCE_DESC rgbaDesc{};
    rgbaDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rgbaDesc.Width = kMaxSrcWidth;
    rgbaDesc.Height = kMaxSrcHeight;
    rgbaDesc.DepthOrArraySize = 1;
    rgbaDesc.MipLevels = 1;
    rgbaDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    rgbaDesc.SampleDesc.Count = 1;
    rgbaDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    hr = device_->CreateCommittedResource(
        &defProp, D3D12_HEAP_FLAG_NONE, &rgbaDesc,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&rgba1080Tex_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateCommittedResource rgba1080", hr);
        return false;
    }

    D3D12_RESOURCE_DESC pfxDesc = rgbaDesc;
    pfxDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    hr = device_->CreateCommittedResource(
        &defProp, D3D12_HEAP_FLAG_NONE, &pfxDesc,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&postFx1080Tex_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateCommittedResource postFx1080", hr);
        return false;
    }

    hr = device_->CreateCommittedResource(
        &defProp, D3D12_HEAP_FLAG_NONE, &pfxDesc,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&reshadePingTex_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateCommittedResource reshadePing", hr);
        return false;
    }

    postFxRtv_ = rtvCpu;
    device_->CreateRenderTargetView(postFx1080Tex_.Get(), nullptr, postFxRtv_);
    rtvCpu.ptr += rtvDescSize_;

    reshadePingRtv_ = rtvCpu;
    device_->CreateRenderTargetView(reshadePingTex_.Get(), nullptr, reshadePingRtv_);

    // Centered 16:9 scaled output dimensions (2560x1440 on 3440x1440)
    const double targetAspect = 16.0 / 9.0;
    scaledTexHeight_ = height_;
    scaledTexWidth_ = static_cast<uint32_t>(static_cast<double>(height_) * targetAspect + 0.5);
    if (scaledTexWidth_ > width_) {
        scaledTexWidth_ = width_;
        scaledTexHeight_ = static_cast<uint32_t>(static_cast<double>(width_) / targetAspect + 0.5);
    }
    telemetry_.scaledWidth = scaledTexWidth_;
    telemetry_.scaledHeight = scaledTexHeight_;

    D3D12_RESOURCE_DESC casDesc = rgbaDesc;
    casDesc.Width = scaledTexWidth_;
    casDesc.Height = scaledTexHeight_;
    casDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    hr = device_->CreateCommittedResource(
        &defProp, D3D12_HEAP_FLAG_NONE, &casDesc,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&scaledSdrTex_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateCommittedResource scaledSdr", hr);
        return false;
    }

    // 1/4-res Acrylic backdrop blur textures (e.g. 860x360 on 3440x1440)
    acrylicWidth_ = (std::max)(1u, width_ / 4u);
    acrylicHeight_ = (std::max)(1u, height_ / 4u);
    D3D12_RESOURCE_DESC acDesc = casDesc;
    acDesc.Width = acrylicWidth_;
    acDesc.Height = acrylicHeight_;

    hr = device_->CreateCommittedResource(
        &defProp, D3D12_HEAP_FLAG_NONE, &acDesc,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&acrylicTempTex_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateCommittedResource acrylicTemp", hr);
        return false;
    }
    hr = device_->CreateCommittedResource(
        &defProp, D3D12_HEAP_FLAG_NONE, &acDesc,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&acrylicBlurTex_));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateCommittedResource acrylicBlur", hr);
        return false;
    }

    // Populate descriptors [0..11] in srvUavHeap_ (12 = iconAtlasTex_ uploaded separately)
    auto cpuAt = [&](uint32_t idx) {
        auto h = srvUavHeap_->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(idx) * srvUavDescSize_;
        return h;
    };

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav1080{};
    uav1080.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    uav1080.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device_->CreateUnorderedAccessView(rgba1080Tex_.Get(), nullptr, &uav1080, cpuAt(0));

    D3D12_SHADER_RESOURCE_VIEW_DESC srv1080{};
    srv1080.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    srv1080.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv1080.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv1080.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(rgba1080Tex_.Get(), &srv1080, cpuAt(1));

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavScaled{};
    uavScaled.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uavScaled.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device_->CreateUnorderedAccessView(scaledSdrTex_.Get(), nullptr, &uavScaled, cpuAt(2));

    D3D12_SHADER_RESOURCE_VIEW_DESC srvScaled{};
    srvScaled.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvScaled.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvScaled.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvScaled.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(scaledSdrTex_.Get(), &srvScaled, cpuAt(3));

    device_->CreateUnorderedAccessView(postFx1080Tex_.Get(), nullptr, &uav1080, cpuAt(5));
    device_->CreateShaderResourceView(postFx1080Tex_.Get(), &srv1080, cpuAt(6));
    device_->CreateShaderResourceView(reshadePingTex_.Get(), &srv1080, cpuAt(7));

    device_->CreateUnorderedAccessView(acrylicTempTex_.Get(), nullptr, &uavScaled, cpuAt(8));
    device_->CreateShaderResourceView(acrylicTempTex_.Get(), &srvScaled, cpuAt(9));
    device_->CreateUnorderedAccessView(acrylicBlurTex_.Get(), nullptr, &uavScaled, cpuAt(10));
    device_->CreateShaderResourceView(acrylicBlurTex_.Get(), &srvScaled, cpuAt(11));

    return true;
}

bool D3D12Context::CreatePipelineStates(const std::wstring& shaderDir, std::string* outError) {
    // Color root signature: b0 (6 constants), t0 (root SRV), u0 (table)
    {
        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 1;
        uavRange.BaseShaderRegister = 0;

        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 8;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].Descriptor.ShaderRegister = 0;

        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges = &uavRange;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 3;
        rsDesc.pParameters = params;

        ComPtr<ID3DBlob> sigBlob, errBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("Serialize colorRootSig", hr);
            return false;
        }
        hr = device_->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&colorRootSig_));
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("Create colorRootSig", hr);
            return false;
        }
    }

    // PostFX compute root signature: b0 (12 constants), t0 (table), u0 (table)
    {
        D3D12_DESCRIPTOR_RANGE srv0{};
        srv0.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv0.NumDescriptors = 1;
        srv0.BaseShaderRegister = 0;

        D3D12_DESCRIPTOR_RANGE uav0{};
        uav0.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uav0.NumDescriptors = 1;
        uav0.BaseShaderRegister = 0;

        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 12;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srv0;

        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges = &uav0;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 3;
        rsDesc.pParameters = params;

        ComPtr<ID3DBlob> sigBlob, errBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("Serialize postFxRootSig", hr);
            return false;
        }
        hr = device_->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&postFxRootSig_));
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("Create postFxRootSig", hr);
            return false;
        }
    }

    // CAS root signature: b0 (6 constants), t0 (table), u0 (table)
    {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0;

        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 1;
        uavRange.BaseShaderRegister = 0;

        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 8;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srvRange;

        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges = &uavRange;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 3;
        rsDesc.pParameters = params;

        ComPtr<ID3DBlob> sigBlob, errBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("Serialize casRootSig", hr);
            return false;
        }
        hr = device_->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&casRootSig_));
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("Create casRootSig", hr);
            return false;
        }
    }

    auto makeComputePso = [&](const std::wstring& csoName, ID3D12RootSignature* rs, ComPtr<ID3D12PipelineState>& outPso) -> bool {
        std::vector<uint8_t> bytecode;
        const std::wstring fullPath = shaderDir + L"\\" + csoName;
        if (!LoadBinaryFile(fullPath, bytecode)) {
            if (outError) *outError = "Failed to load shader bytecode: " + WideToUtf8(fullPath);
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = rs;
        psoDesc.CS = {bytecode.data(), bytecode.size()};
        HRESULT hr = device_->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&outPso));
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("CreateComputePipelineState", hr);
            return false;
        }
        return true;
    };

    // Acrylic blur compute root signature: b0 (12 constants), t0 (table), u0 (table), s0 (linear clamp)
    {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0;

        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 1;
        uavRange.BaseShaderRegister = 0;

        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 12;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srvRange;

        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges = &uavRange;

        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 3;
        rsDesc.pParameters = params;
        rsDesc.NumStaticSamplers = 1;
        rsDesc.pStaticSamplers = &sampler;

        ComPtr<ID3DBlob> sigBlob, errBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("Serialize acrylicRootSig", hr);
            return false;
        }
        hr = device_->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&acrylicRootSig_));
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("Create acrylicRootSig", hr);
            return false;
        }
    }

    if (!makeComputePso(L"yuy2_to_rgba.cso", colorRootSig_.Get(), yuy2Pso_)) return false;
    if (!makeComputePso(L"nv12_to_rgba.cso", colorRootSig_.Get(), nv12Pso_)) return false;
    if (!makeComputePso(L"postfx_grade.cso", postFxRootSig_.Get(), postFxPso_)) return false;
    if (!makeComputePso(L"cas_upscale.cso", casRootSig_.Get(), casPso_)) return false;
    if (!makeComputePso(L"acrylic_blur.cso", acrylicRootSig_.Get(), acrylicPso_)) return false;

    // Present graphics root signature: b0 (4 floats UV scale+offset), t0 (table), s0 (static point sampler)
    {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 4;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srvRange;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 2;
        rsDesc.pParameters = params;
        rsDesc.NumStaticSamplers = 1;
        rsDesc.pStaticSamplers = &sampler;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
                       D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                       D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

        ComPtr<ID3DBlob> sigBlob, errBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("Serialize presentRootSig", hr);
            return false;
        }
        hr = device_->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&presentRootSig_));
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("Create presentRootSig", hr);
            return false;
        }
    }

    // ReShade graphics root signature: b0 (CBV), t0 (table), s0 (static linear clamp sampler)
    {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor.ShaderRegister = 0;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srvRange;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 2;
        rsDesc.pParameters = params;
        rsDesc.NumStaticSamplers = 1;
        rsDesc.pStaticSamplers = &sampler;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
                       D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                       D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

        ComPtr<ID3DBlob> sigBlob, errBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("Serialize reshadeRootSig", hr);
            return false;
        }
        hr = device_->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&reshadeRootSig_));
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("Create reshadeRootSig", hr);
            return false;
        }
    }

    {
        std::vector<uint8_t> psBytes;
        const std::wstring vsPath = shaderDir + L"\\present_vs.cso";
        const std::wstring psPath = shaderDir + L"\\present_ps.cso";
        if (!LoadBinaryFile(vsPath, presentVsBytecode_)) {
            if (outError) *outError = "Failed to load shader bytecode: " + WideToUtf8(vsPath);
            return false;
        }
        if (!LoadBinaryFile(psPath, psBytes)) {
            if (outError) *outError = "Failed to load shader bytecode: " + WideToUtf8(psPath);
            return false;
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC gpso{};
        gpso.pRootSignature = presentRootSig_.Get();
        gpso.VS = {presentVsBytecode_.data(), presentVsBytecode_.size()};
        gpso.PS = {psBytes.data(), psBytes.size()};
        gpso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gpso.SampleMask = UINT_MAX;
        gpso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gpso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gpso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gpso.NumRenderTargets = 1;
        gpso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        gpso.SampleDesc.Count = 1;

        HRESULT hr = device_->CreateGraphicsPipelineState(&gpso, IID_PPV_ARGS(&presentPso_));
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("CreateGraphicsPipelineState presentPso", hr);
            return false;
        }
    }

    if (!motionEngine_.Initialize(
            device_.Get(), srvUavHeap_.Get(), srvUavDescSize_, 64,
            kMaxSrcWidth, kMaxSrcHeight, scaledTexWidth_, scaledTexHeight_,
            shaderDir, outError)) {
        return false;
    }
    telemetry_.motionEngineReady = motionEngine_.IsInitialized();

    const std::wstring exeDir = std::filesystem::path(shaderDir).parent_path().wstring();
    dmlNeuralFg_.Initialize(
        device_.Get(), cmdQueue_.Get(), srvUavHeap_.Get(), srvUavDescSize_,
        64 + MotionEngine::kDescriptorCount, exeDir, shaderDir, nullptr);
    telemetry_.dmlAvailable = dmlNeuralFg_.IsDirectMlReady();
    telemetry_.dmlModelReady = dmlNeuralFg_.IsModelReady();
    telemetry_.dmlStatus = dmlNeuralFg_.StatusMessage();

    return true;
}

bool D3D12Context::LoadCustomFxEffects(const std::wstring& fxDir, std::vector<FxEffectDesc>& outEffects) {
    WaitForGpu();
    reshadePsos_.clear();
    outEffects = DiscoverCustomFxEffects(fxDir);
    reshadePsos_.resize(outEffects.size());

    bool allOk = true;
    for (size_t e = 0; e < outEffects.size(); ++e) {
        auto& fx = outEffects[e];
        if (!fx.compileError.empty()) {
            allOk = false;
            continue;
        }
        reshadePsos_[e].resize(fx.passes.size());
        for (size_t p = 0; p < fx.passes.size(); ++p) {
            std::vector<uint8_t> psBytes;
            std::string compErr;
            bool isDxbc = false;
            if (!CompileCustomFxPass(fx, p, psBytes, &compErr, &isDxbc)) {
                fx.compileError = compErr;
                fx.enabled = false;
                allOk = false;
                break;
            }

            if (isDxbc && presentVsDxbcBytecode_.empty()) {
                std::string vsErr;
                if (!CompileFullscreenQuadVsDxbc(presentVsDxbcBytecode_, &vsErr)) {
                    fx.compileError = vsErr;
                    fx.enabled = false;
                    allOk = false;
                    break;
                }
            }
            const auto& vsBytes = isDxbc ? presentVsDxbcBytecode_ : presentVsBytecode_;

            D3D12_GRAPHICS_PIPELINE_STATE_DESC gpso{};
            gpso.pRootSignature = reshadeRootSig_.Get();
            gpso.VS = {vsBytes.data(), vsBytes.size()};
            gpso.PS = {psBytes.data(), psBytes.size()};
            gpso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            gpso.SampleMask = UINT_MAX;
            gpso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            gpso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            gpso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            gpso.NumRenderTargets = 1;
            gpso.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
            gpso.SampleDesc.Count = 1;

            HRESULT hr = device_->CreateGraphicsPipelineState(&gpso, IID_PPV_ARGS(&reshadePsos_[e][p]));
            if (FAILED(hr)) {
                fx.compileError = HrMsg("CreateGraphicsPipelineState CustomFx", hr);
                fx.enabled = false;
                allOk = false;
                break;
            }
        }
    }
    return allOk;
}

bool D3D12Context::VerifyCustomFxFxcPso(const FxEffectDesc& fx, std::string* outError) {
    if (!device_ || !reshadeRootSig_ || fx.passes.empty()) {
        if (outError) *outError = "Device or effect not ready";
        return false;
    }
    if (presentVsDxbcBytecode_.empty()) {
        if (!CompileFullscreenQuadVsDxbc(presentVsDxbcBytecode_, outError)) {
            return false;
        }
    }
    std::vector<uint8_t> psBytes;
    bool isDxbc = false;
    if (!CompileCustomFxPass(fx, 0, psBytes, outError, &isDxbc, true)) {
        return false;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gpso{};
    gpso.pRootSignature = reshadeRootSig_.Get();
    gpso.VS = {presentVsDxbcBytecode_.data(), presentVsDxbcBytecode_.size()};
    gpso.PS = {psBytes.data(), psBytes.size()};
    gpso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    gpso.SampleMask = UINT_MAX;
    gpso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    gpso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    gpso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gpso.NumRenderTargets = 1;
    gpso.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    gpso.SampleDesc.Count = 1;

    ComPtr<ID3D12PipelineState> testPso;
    HRESULT hr = device_->CreateGraphicsPipelineState(&gpso, IID_PPV_ARGS(&testPso));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateGraphicsPipelineState CustomFx (FXC)", hr);
        return false;
    }
    return true;
}

bool D3D12Context::ResizeSwapChain(uint32_t newWidth, uint32_t newHeight, std::string* outError) {
    if (!device_ || !swapChain_ || newWidth < 64 || newHeight < 64) {
        return false;
    }
    if (newWidth == width_ && newHeight == height_) {
        return true;
    }

    WaitForGpu();
    for (uint32_t i = 0; i < kFrameCount; ++i) {
        backBuffers_[i].Reset();
        frameFenceValues_[i] = 0;
    }

    const UINT flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                       (telemetry_.tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    HRESULT hr = swapChain_->ResizeBuffers(kFrameCount, newWidth, newHeight, DXGI_FORMAT_R8G8B8A8_UNORM, flags);
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("ResizeBuffers", hr);
        return false;
    }

    width_ = newWidth;
    height_ = newHeight;
    telemetry_.outputWidth = newWidth;
    telemetry_.outputHeight = newHeight;

    auto rtvCpu = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    for (uint32_t i = 0; i < kFrameCount; ++i) {
        hr = swapChain_->GetBuffer(i, IID_PPV_ARGS(&backBuffers_[i]));
        if (FAILED(hr)) {
            if (outError) *outError = HrMsg("GetBuffer after resize", hr);
            return false;
        }
        backBufferRtvs_[i] = rtvCpu;
        device_->CreateRenderTargetView(backBuffers_[i].Get(), nullptr, backBufferRtvs_[i]);
        rtvCpu.ptr += rtvDescSize_;
    }

    // Recreate 1/4-res Acrylic backdrop blur targets to match new window aspect cleanly
    acrylicTempTex_.Reset();
    acrylicBlurTex_.Reset();
    acrylicWidth_ = (std::max)(1u, width_ / 4u);
    acrylicHeight_ = (std::max)(1u, height_ / 4u);

    D3D12_HEAP_PROPERTIES defProp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC acDesc{};
    acDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    acDesc.Width = acrylicWidth_;
    acDesc.Height = acrylicHeight_;
    acDesc.DepthOrArraySize = 1;
    acDesc.MipLevels = 1;
    acDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    acDesc.SampleDesc.Count = 1;
    acDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if (FAILED(device_->CreateCommittedResource(&defProp, D3D12_HEAP_FLAG_NONE, &acDesc,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&acrylicTempTex_))) ||
        FAILED(device_->CreateCommittedResource(&defProp, D3D12_HEAP_FLAG_NONE, &acDesc,
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&acrylicBlurTex_)))) {
        if (outError) *outError = "Failed recreating Acrylic textures on resize";
        return false;
    }

    auto cpuAt = [&](uint32_t idx) {
        auto h = srvUavHeap_->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(idx) * srvUavDescSize_;
        return h;
    };
    D3D12_UNORDERED_ACCESS_VIEW_DESC uavScaled{};
    uavScaled.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uavScaled.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_SHADER_RESOURCE_VIEW_DESC srvScaled{};
    srvScaled.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvScaled.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvScaled.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvScaled.Texture2D.MipLevels = 1;

    device_->CreateUnorderedAccessView(acrylicTempTex_.Get(), nullptr, &uavScaled, cpuAt(8));
    device_->CreateShaderResourceView(acrylicTempTex_.Get(), &srvScaled, cpuAt(9));
    device_->CreateUnorderedAccessView(acrylicBlurTex_.Get(), nullptr, &uavScaled, cpuAt(10));
    device_->CreateShaderResourceView(acrylicBlurTex_.Get(), &srvScaled, cpuAt(11));

    motionEngine_.ResetHistory();
    return true;
}

bool D3D12Context::InitImGui(HWND hwnd, std::string* outError) {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;

    if (!ImGui_ImplWin32_Init(hwnd)) {
        if (outError) *outError = "ImGui_ImplWin32_Init failed";
        return false;
    }

    g_srvAlloc.heap = srvUavHeap_.Get();
    g_srvAlloc.descSize = srvUavDescSize_;
    g_srvAlloc.usedMask = 0xFFFFULL;

    ImGui_ImplDX12_InitInfo initInfo{};
    initInfo.Device = device_.Get();
    initInfo.CommandQueue = cmdQueue_.Get();
    initInfo.NumFramesInFlight = kFrameCount;
    initInfo.RTVFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    initInfo.DSVFormat = DXGI_FORMAT_UNKNOWN;
    initInfo.SrvDescriptorHeap = srvUavHeap_.Get();
    initInfo.SrvDescriptorAllocFn = ImGuiAllocSrv;
    initInfo.SrvDescriptorFreeFn = ImGuiFreeSrv;

    if (!ImGui_ImplDX12_Init(&initInfo)) {
        if (outError) *outError = "ImGui_ImplDX12_Init failed";
        return false;
    }
    imguiInitialized_ = true;
    return true;
}

bool D3D12Context::BeginFrame() {
    if (waitableObject_) {
        WaitForSingleObjectEx(waitableObject_, 1000, TRUE);
    }

    currentBackBuffer_ = swapChain_->GetCurrentBackBufferIndex();
    const uint64_t waitVal = frameFenceValues_[currentBackBuffer_];
    if (waitVal > 0 && fence_->GetCompletedValue() < waitVal) {
        fence_->SetEventOnCompletion(waitVal, fenceEvent_);
        WaitForSingleObject(fenceEvent_, INFINITE);
    }

    // Read GPU timestamps from this slot's previous completed frame
    if (waitVal > 0 && queryReadback_) {
        uint64_t* ts = nullptr;
        D3D12_RANGE range{currentBackBuffer_ * kQueriesPerFrame * sizeof(uint64_t),
                          (currentBackBuffer_ + 1) * kQueriesPerFrame * sizeof(uint64_t)};
        if (SUCCEEDED(queryReadback_->Map(0, &range, reinterpret_cast<void**>(&ts))) && ts) {
            const uint32_t base = currentBackBuffer_ * kQueriesPerFrame;
            if (ts[base + 1] >= ts[base] &&
                ts[base + 2] >= ts[base + 1] &&
                ts[base + 3] >= ts[base + 2] &&
                ts[base + 4] >= ts[base + 3] &&
                ts[base + 5] >= ts[base + 4] &&
                ts[base + 6] >= ts[base + 5] &&
                ts[base + 7] >= ts[base + 6]) {
                telemetry_.gpuColorPassMs = static_cast<double>(ts[base + 1] - ts[base]) * gpuTickMs_;
                telemetry_.gpuPostFxPassMs = static_cast<double>(ts[base + 2] - ts[base + 1]) * gpuTickMs_;
                telemetry_.gpuReShadePassMs = static_cast<double>(ts[base + 3] - ts[base + 2]) * gpuTickMs_;
                if (ts[base + 6] > ts[base + 4]) {
                    telemetry_.gpuOpticalFlowMs = static_cast<double>(ts[base + 5] - ts[base + 4]) * gpuTickMs_;
                    telemetry_.gpuTsrPassMs = static_cast<double>(ts[base + 6] - ts[base + 5]) * gpuTickMs_;
                } else if (telemetry_.rawPassthrough) {
                    telemetry_.gpuOpticalFlowMs = 0.0;
                    telemetry_.gpuTsrPassMs = 0.0;
                }
                const double tailMs = static_cast<double>(ts[base + 7] - ts[base + 6]) * gpuTickMs_;
                if (slotRanFg_[currentBackBuffer_]) {
                    telemetry_.gpuFrameGenMs = tailMs;
                } else {
                    telemetry_.gpuFrameGenMs = 0.0;
                }
                telemetry_.gpuCasPassMs = slotRanCas_[currentBackBuffer_] ? tailMs : 0.0;
            }
            D3D12_RANGE empty{0, 0};
            queryReadback_->Unmap(0, &empty);
        }
    }

    cmdAllocators_[currentBackBuffer_]->Reset();
    cmdList_->Reset(cmdAllocators_[currentBackBuffer_].Get(), nullptr);

    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    return true;
}

void D3D12Context::RenderVideoAndUi(
    const FrameSlot* incomingFrame,
    const RenderSettings& settings,
    const std::vector<FxEffectDesc>& reshadeEffects,
    float elapsedTimeSec,
    bool drawUi,
    float fgAlpha,
    bool isNewUniqueFrame,
    bool isSceneCut) {
    if (incomingFrame && !incomingFrame->data.empty()) {
        const size_t copyBytes = (std::min)(incomingFrame->data.size(), static_cast<size_t>(kSlotBytes));
        std::memcpy(mappedUploadPtr_ + static_cast<size_t>(currentBackBuffer_) * kSlotBytes, incomingFrame->data.data(), copyBytes);
        lastUploadedSlot_ = currentBackBuffer_;
        lastSrcWidth_ = incomingFrame->width;
        lastSrcHeight_ = incomingFrame->height;
        lastSrcStride_ = incomingFrame->stride;
        lastSrcFormat_ = incomingFrame->format;
        hasUploadedAnyFrame_ = true;
    }

    telemetry_.rawPassthrough = settings.rawPassthrough;
    telemetry_.inAppFgMultiplier = settings.rawPassthrough
        ? 1u
        : ((settings.frameGenMode == FrameGenMode::InApp4x) ? 4u
            : (settings.frameGenMode == FrameGenMode::InApp3x) ? 3u
            : (settings.frameGenMode == FrameGenMode::InApp2x) ? 2u : 1u);
    slotRanFg_[currentBackBuffer_] = false;
    slotRanCas_[currentBackBuffer_] = false;

    ID3D12DescriptorHeap* heaps[] = {srvUavHeap_.Get()};
    cmdList_->SetDescriptorHeaps(1, heaps);

    auto gpuAt = [&](uint32_t idx) {
        auto h = srvUavHeap_->GetGPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<UINT64>(idx) * srvUavDescSize_;
        return h;
    };

    const uint32_t qBase = currentBackBuffer_ * kQueriesPerFrame;
    if (queryHeap_) {
        cmdList_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 0);
    }

    D3D12_RESOURCE_STATES rgbaState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_RESOURCE_STATES postFxState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_RESOURCE_STATES pingState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    const bool hasVideo = hasUploadedAnyFrame_ || settings.testPattern;
    const bool runSourcePasses = hasVideo && (settings.rawPassthrough || isNewUniqueFrame || !motionEngine_.HasPreviousHistory());
    uint32_t activeSrvSlot = 1;  // rgba1080Tex_

    // Pass 1: YUY2 / NV12 -> linear 1080p RGBA16F
    if (runSourcePasses) {
        struct ColorCB {
            uint32_t srcWidth;
            uint32_t srcHeight;
            uint32_t srcStrideBytes;
            uint32_t limitedRange;
            uint32_t testPattern;
            float testTimeSec;
        } cb{
            lastSrcWidth_,
            lastSrcHeight_,
            lastSrcStride_,
            settings.limitedRange ? 1u : 0u,
            settings.testPattern ? 1u : 0u,
            elapsedTimeSec,
        };

        const bool useNv12 = (!settings.testPattern && lastSrcFormat_ == PixelFormat::NV12);
        cmdList_->SetPipelineState(useNv12 ? nv12Pso_.Get() : yuy2Pso_.Get());
        cmdList_->SetComputeRootSignature(colorRootSig_.Get());
        cmdList_->SetComputeRoot32BitConstants(0, 6, &cb, 0);
        cmdList_->SetComputeRootShaderResourceView(
            1, uploadRingBuffer_->GetGPUVirtualAddress() + static_cast<UINT64>(lastUploadedSlot_) * kSlotBytes);
        cmdList_->SetComputeRootDescriptorTable(2, gpuAt(0));

        if (useNv12) {
            cmdList_->Dispatch((cb.srcWidth + 15) / 16, (cb.srcHeight + 15) / 16, 1);
        } else {
            cmdList_->Dispatch((cb.srcWidth + 31) / 32, (cb.srcHeight + 15) / 16, 1);
        }

        TransitionResource(cmdList_.Get(), rgba1080Tex_.Get(), rgbaState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    if (queryHeap_) {
        cmdList_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 1);
    }

    const uint32_t frameCounter = postFxFrameIndex_++;

    // Pass 1.5: 1080p Post-Processing (Debanding + Lift/Gain + Gamma/Contrast/Vibrance/Saturation)
    if (!settings.rawPassthrough && runSourcePasses && settings.enablePostFx) {
        struct PostFxCB {
            uint32_t srcWidth;
            uint32_t srcHeight;
            uint32_t enableDeband;
            float debandThreshold;
            float gamma;
            float contrast;
            float vibrance;
            float saturation;
            uint32_t frameIndex;
            float lift;
            float gain;
            uint32_t pad2;
        } pfxCb{
            lastSrcWidth_,
            lastSrcHeight_,
            settings.enableDeband ? 1u : 0u,
            settings.debandThreshold,
            settings.gamma,
            settings.contrast,
            settings.vibrance,
            settings.saturation,
            frameCounter,
            settings.lift,
            settings.gain,
            0u,
        };

        cmdList_->SetPipelineState(postFxPso_.Get());
        cmdList_->SetComputeRootSignature(postFxRootSig_.Get());
        cmdList_->SetComputeRoot32BitConstants(0, 12, &pfxCb, 0);
        cmdList_->SetComputeRootDescriptorTable(1, gpuAt(1));
        cmdList_->SetComputeRootDescriptorTable(2, gpuAt(5));
        cmdList_->Dispatch((lastSrcWidth_ + 15) / 16, (lastSrcHeight_ + 15) / 16, 1);

        TransitionResource(cmdList_.Get(), postFx1080Tex_.Get(), postFxState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        activeSrvSlot = 6;  // postFx1080Tex_
    }

    if (queryHeap_) {
        cmdList_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 2);
    }

    // Pass 1.75: ReShade .fx Graphics RTV Ping-Pong Passes @ 1080p
    if (!settings.rawPassthrough && runSourcePasses && !reshadeEffects.empty()) {
        D3D12_VIEWPORT rsVp{0.0f, 0.0f, static_cast<float>(lastSrcWidth_), static_cast<float>(lastSrcHeight_), 0.0f, 1.0f};
        D3D12_RECT rsScissor{0, 0, static_cast<LONG>(lastSrcWidth_), static_cast<LONG>(lastSrcHeight_)};
        bool setupDone = false;
        uint32_t passSlotCounter = 0;

        for (size_t e = 0; e < reshadeEffects.size() && e < reshadePsos_.size(); ++e) {
            const auto& fx = reshadeEffects[e];
            if (!fx.enabled || !fx.compileError.empty()) continue;

            for (size_t p = 0; p < fx.passes.size() && p < reshadePsos_[e].size(); ++p) {
                if (!reshadePsos_[e][p] || passSlotCounter >= kMaxReShadePasses) continue;

                if (!setupDone) {
                    cmdList_->SetGraphicsRootSignature(reshadeRootSig_.Get());
                    cmdList_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    cmdList_->RSSetViewports(1, &rsVp);
                    cmdList_->RSSetScissorRects(1, &rsScissor);
                    setupDone = true;
                }

                // Transition current source SRV -> PIXEL_SHADER_RESOURCE
                if (activeSrvSlot == 1) {
                    TransitionResource(cmdList_.Get(), rgba1080Tex_.Get(), rgbaState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                } else if (activeSrvSlot == 6) {
                    TransitionResource(cmdList_.Get(), postFx1080Tex_.Get(), postFxState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                } else {
                    TransitionResource(cmdList_.Get(), reshadePingTex_.Get(), pingState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                }

                // Pick ping-pong destination RTV != activeSrvSlot
                const bool writeToPing = (activeSrvSlot == 6);
                D3D12_CPU_DESCRIPTOR_HANDLE dstRtv{};
                uint32_t nextSrvSlot = 6;
                if (writeToPing) {
                    TransitionResource(cmdList_.Get(), reshadePingTex_.Get(), pingState, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    dstRtv = reshadePingRtv_;
                    nextSrvSlot = 7;
                } else {
                    TransitionResource(cmdList_.Get(), postFx1080Tex_.Get(), postFxState, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    dstRtv = postFxRtv_;
                    nextSrvSlot = 6;
                }

                // Fill CBV slot
                const uint32_t cbOffset = (currentBackBuffer_ * kMaxReShadePasses + passSlotCounter) * kReShadeCbStride;
                uint8_t* dstCb = mappedReShadeCbPtr_ + cbOffset;
                std::memset(dstCb, 0, kReShadeCbStride);
                for (const auto& u : fx.uniforms) {
                    if (u.offsetFloats + u.countFloats > 64) continue;
                    if (u.type == FxUniformType::Int) {
                        const int32_t iv = static_cast<int32_t>(std::lround(u.currentVal[0]));
                        std::memcpy(dstCb + u.offsetFloats * 4, &iv, sizeof(int32_t));
                    } else if (u.type == FxUniformType::Bool) {
                        const uint32_t bv = (u.currentVal[0] >= 0.5f) ? 1u : 0u;
                        std::memcpy(dstCb + u.offsetFloats * 4, &bv, sizeof(uint32_t));
                    } else {
                        std::memcpy(dstCb + u.offsetFloats * 4, u.currentVal.data(), u.countFloats * sizeof(float));
                    }
                }

                cmdList_->OMSetRenderTargets(1, &dstRtv, FALSE, nullptr);
                cmdList_->SetPipelineState(reshadePsos_[e][p].Get());
                cmdList_->SetGraphicsRootConstantBufferView(0, reshadeCbBuffer_->GetGPUVirtualAddress() + cbOffset);
                cmdList_->SetGraphicsRootDescriptorTable(1, gpuAt(activeSrvSlot));
                cmdList_->DrawInstanced(3, 1, 0, 0);

                activeSrvSlot = nextSrvSlot;
                ++passSlotCounter;
            }
        }

        // Transition final ReShade output texture to NON_PIXEL_SHADER_RESOURCE for CAS compute
        if (activeSrvSlot == 6) {
            TransitionResource(cmdList_.Get(), postFx1080Tex_.Get(), postFxState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        } else if (activeSrvSlot == 7) {
            TransitionResource(cmdList_.Get(), reshadePingTex_.Get(), pingState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
    }

    if (queryHeap_) {
        cmdList_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 3);
    }

    // Pass 2: Shared Optical Flow + 2D-TSR + In-App Frame Gen (or CAS fallback)
    const bool useNative1x1 = (settings.aspectMode == AspectRatioMode::Native1x1);
    const uint32_t outW = useNative1x1 ? (std::min)(lastSrcWidth_, scaledTexWidth_) : scaledTexWidth_;
    const uint32_t outH = useNative1x1 ? (std::min)(lastSrcHeight_, scaledTexHeight_) : scaledTexHeight_;
    telemetry_.scaledWidth = outW;
    telemetry_.scaledHeight = outH;

    if (hasVideo && !settings.rawPassthrough && motionEngine_.IsInitialized()) {
        if (runSourcePasses) {
            ID3D12Resource* activeSrcRes = (activeSrvSlot == 1)
                ? rgba1080Tex_.Get()
                : ((activeSrvSlot == 6) ? postFx1080Tex_.Get() : reshadePingTex_.Get());

            motionEngine_.RecordMotionAndTsr(
                cmdList_.Get(),
                activeSrcRes,
                gpuAt(activeSrvSlot),
                gpuAt(2),
                lastSrcWidth_,
                lastSrcHeight_,
                outW,
                outH,
                settings,
                isSceneCut,
                frameCounter,
                queryHeap_.Get(),
                qBase + 4,
                qBase + 5,
                qBase + 6);

            // Restore 1080p source textures back to start-of-frame states
            TransitionResource(cmdList_.Get(), rgba1080Tex_.Get(), rgbaState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            TransitionResource(cmdList_.Get(), postFx1080Tex_.Get(), postFxState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            TransitionResource(cmdList_.Get(), reshadePingTex_.Get(), pingState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        } else if (queryHeap_) {
            cmdList_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 4);
            cmdList_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 5);
            cmdList_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 6);
        }

        if (settings.frameGenMode != FrameGenMode::Off) {
            bool usedDml = false;
            if (settings.fgBackend == FrameGenBackend::DirectMlNeural &&
                dmlNeuralFg_.IsModelReady() &&
                motionEngine_.HasPairHistory() &&
                !isSceneCut &&
                fgAlpha < 0.999f) {
                motionEngine_.PrepareInputsForExternalFg(cmdList_.Get());
                usedDml = dmlNeuralFg_.Execute(
                    currentBackBuffer_,
                    cmdList_.Get(),
                    cmdQueue_.Get(),
                    motionEngine_.TsrFrameASrvGpu(),
                    motionEngine_.TsrFrameBSrvGpu(),
                    motionEngine_.MotionMaskSrvGpu(),
                    gpuAt(2),
                    outW,
                    outH,
                    fgAlpha,
                    settings,
                    frameCounter);
                telemetry_.dmlStatus = dmlNeuralFg_.StatusMessage();
                telemetry_.dmlModelReady = dmlNeuralFg_.IsModelReady();
            }
            if (!usedDml) {
                motionEngine_.RecordFrameGenSynthesize(
                    cmdList_.Get(),
                    gpuAt(2),
                    outW,
                    outH,
                    fgAlpha,
                    settings,
                    isSceneCut,
                    frameCounter);
            }
            slotRanFg_[currentBackBuffer_] = true;
        }

        D3D12_RESOURCE_BARRIER scaledToPs{};
        scaledToPs.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        scaledToPs.Transition.pResource = scaledSdrTex_.Get();
        scaledToPs.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        scaledToPs.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        scaledToPs.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        cmdList_->ResourceBarrier(1, &scaledToPs);
    } else if (hasVideo) {
        if (queryHeap_) {
            cmdList_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 4);
            cmdList_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 5);
            cmdList_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 6);
        }
        struct CasCB {
            uint32_t srcWidth;
            uint32_t srcHeight;
            uint32_t dstWidth;
            uint32_t dstHeight;
            float sharpness;
            uint32_t enableCas;
            uint32_t edgeAdaptive;
            uint32_t frameIndex;
        } casCb{
            lastSrcWidth_,
            lastSrcHeight_,
            outW,
            outH,
            settings.casSharpness,
            (!settings.rawPassthrough && settings.enableCas) ? 1u : 0u,
            (!settings.rawPassthrough && settings.upscaleMode != UpscaleMode::Bilinear) ? 1u : 0u,
            frameCounter,
        };

        cmdList_->SetPipelineState(casPso_.Get());
        cmdList_->SetComputeRootSignature(casRootSig_.Get());
        cmdList_->SetComputeRoot32BitConstants(0, 8, &casCb, 0);
        cmdList_->SetComputeRootDescriptorTable(1, gpuAt(activeSrvSlot));
        cmdList_->SetComputeRootDescriptorTable(2, gpuAt(2));
        cmdList_->Dispatch((outW + 15) / 16, (outH + 15) / 16, 1);
        slotRanCas_[currentBackBuffer_] = true;

        TransitionResource(cmdList_.Get(), rgba1080Tex_.Get(), rgbaState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        TransitionResource(cmdList_.Get(), postFx1080Tex_.Get(), postFxState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        TransitionResource(cmdList_.Get(), reshadePingTex_.Get(), pingState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

        D3D12_RESOURCE_BARRIER scaledToPs{};
        scaledToPs.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        scaledToPs.Transition.pResource = scaledSdrTex_.Get();
        scaledToPs.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        scaledToPs.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        scaledToPs.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        cmdList_->ResourceBarrier(1, &scaledToPs);
    } else if (queryHeap_) {
        cmdList_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 4);
        cmdList_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 5);
        cmdList_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 6);
    }

    if (queryHeap_) {
        cmdList_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 7);
        if (queryReadback_) {
            cmdList_->ResolveQueryData(
                queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                qBase, kQueriesPerFrame, queryReadback_.Get(), qBase * sizeof(uint64_t));
        }
    }

    // Clear backbuffer black and draw video quad via Graphics PSO
    ID3D12Resource* bb = backBuffers_[currentBackBuffer_].Get();
    D3D12_RESOURCE_BARRIER bbToRtv{};
    bbToRtv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bbToRtv.Transition.pResource = bb;
    bbToRtv.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    bbToRtv.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    bbToRtv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmdList_->ResourceBarrier(1, &bbToRtv);

    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    cmdList_->ClearRenderTargetView(backBufferRtvs_[currentBackBuffer_], black, 0, nullptr);
    cmdList_->OMSetRenderTargets(1, &backBufferRtvs_[currentBackBuffer_], FALSE, nullptr);

    // Compute viewport + UV crop according to AspectRatioMode
    uint32_t vpX = 0, vpY = 0, vpW = outW, vpH = outH;
    float uvScale[2] = {
        static_cast<float>(outW) / static_cast<float>(scaledTexWidth_),
        static_cast<float>(outH) / static_cast<float>(scaledTexHeight_),
    };
    float uvOffset[2] = {0.0f, 0.0f};
    if (settings.aspectMode == AspectRatioMode::Fill21x9 && width_ > 0 && height_ > 0) {
        vpX = 0;
        vpY = 0;
        vpW = width_;
        vpH = height_;
        const float srcAspect = static_cast<float>(scaledTexWidth_) / static_cast<float>(scaledTexHeight_);
        const float dstAspect = static_cast<float>(width_) / static_cast<float>(height_);
        if (dstAspect > srcAspect) {
            uvScale[0] = 1.0f;
            uvScale[1] = srcAspect / dstAspect;
            uvOffset[1] = 0.5f * (1.0f - uvScale[1]);
        } else {
            uvScale[0] = dstAspect / srcAspect;
            uvScale[1] = 1.0f;
            uvOffset[0] = 0.5f * (1.0f - uvScale[0]);
        }
    } else if (width_ > 0 && height_ > 0) {
        if (vpW > width_ || vpH > height_) {
            const float scale = (std::min)(
                static_cast<float>(width_) / static_cast<float>((std::max)(outW, 1u)),
                static_cast<float>(height_) / static_cast<float>((std::max)(outH, 1u)));
            vpW = (std::max)(1u, static_cast<uint32_t>(std::lround(static_cast<float>(outW) * scale)));
            vpH = (std::max)(1u, static_cast<uint32_t>(std::lround(static_cast<float>(outH) * scale)));
        }
        vpX = (width_ > vpW) ? ((width_ - vpW) / 2) : 0;
        vpY = (height_ > vpH) ? ((height_ - vpH) / 2) : 0;
    }
    telemetry_.scaledWidth = vpW;
    telemetry_.scaledHeight = vpH;

    // Pass 2.5: 1/4-res Acrylic backdrop blur for floating Windows 11 Game Bar widgets
    if (drawUi && acrylicPso_) {
        struct AcrylicCB {
            uint32_t dstWidth;
            uint32_t dstHeight;
            uint32_t horizontal;
            uint32_t hasVideo;
            float rectX0;
            float rectY0;
            float rectX1;
            float rectY1;
            float uvScale[2];
            float uvOffset[2];
        } acCb{
            acrylicWidth_,
            acrylicHeight_,
            1u,
            hasVideo ? 1u : 0u,
            static_cast<float>(vpX) / static_cast<float>(width_),
            static_cast<float>(vpY) / static_cast<float>(height_),
            static_cast<float>(vpX + vpW) / static_cast<float>(width_),
            static_cast<float>(vpY + vpH) / static_cast<float>(height_),
            {uvScale[0], uvScale[1]},
            {uvOffset[0], uvOffset[1]},
        };

        cmdList_->SetPipelineState(acrylicPso_.Get());
        cmdList_->SetComputeRootSignature(acrylicRootSig_.Get());
        cmdList_->SetComputeRoot32BitConstants(0, 12, &acCb, 0);
        cmdList_->SetComputeRootDescriptorTable(1, gpuAt(3));  // scaledSdrTex_ (if !hasVideo, gHasVideo==0 ignores it)
        cmdList_->SetComputeRootDescriptorTable(2, gpuAt(8));  // acrylicTempTex_ UAV
        cmdList_->Dispatch((acrylicWidth_ + 15) / 16, (acrylicHeight_ + 15) / 16, 1);

        D3D12_RESOURCE_BARRIER b1[2]{};
        b1[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b1[0].Transition.pResource = acrylicTempTex_.Get();
        b1[0].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b1[0].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b1[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

        b1[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b1[1].Transition.pResource = acrylicBlurTex_.Get();
        b1[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b1[1].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b1[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        cmdList_->ResourceBarrier(2, b1);

        acCb.horizontal = 0u;
        cmdList_->SetComputeRoot32BitConstants(0, 12, &acCb, 0);
        cmdList_->SetComputeRootDescriptorTable(1, gpuAt(9));   // acrylicTempTex_ SRV
        cmdList_->SetComputeRootDescriptorTable(2, gpuAt(10));  // acrylicBlurTex_ UAV
        cmdList_->Dispatch((acrylicWidth_ + 15) / 16, (acrylicHeight_ + 15) / 16, 1);

        D3D12_RESOURCE_BARRIER b2[2]{};
        b2[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b2[0].Transition.pResource = acrylicTempTex_.Get();
        b2[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b2[0].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b2[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

        b2[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b2[1].Transition.pResource = acrylicBlurTex_.Get();
        b2[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b2[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b2[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        cmdList_->ResourceBarrier(2, b2);
    }

    if (hasVideo) {
        D3D12_VIEWPORT vp{
            static_cast<float>(vpX),
            static_cast<float>(vpY),
            static_cast<float>(vpW),
            static_cast<float>(vpH),
            0.0f, 1.0f
        };
        D3D12_RECT scissor{
            static_cast<LONG>(vpX),
            static_cast<LONG>(vpY),
            static_cast<LONG>(vpX + vpW),
            static_cast<LONG>(vpY + vpH)
        };
        cmdList_->RSSetViewports(1, &vp);
        cmdList_->RSSetScissorRects(1, &scissor);

        const float presentConsts[4] = {uvScale[0], uvScale[1], uvOffset[0], uvOffset[1]};
        cmdList_->SetPipelineState(presentPso_.Get());
        cmdList_->SetGraphicsRootSignature(presentRootSig_.Get());
        cmdList_->SetGraphicsRoot32BitConstants(0, 4, presentConsts, 0);
        cmdList_->SetGraphicsRootDescriptorTable(1, gpuAt(3));
        cmdList_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList_->DrawInstanced(3, 1, 0, 0);

        D3D12_RESOURCE_BARRIER postDraw{};
        postDraw.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        postDraw.Transition.pResource = scaledSdrTex_.Get();
        postDraw.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        postDraw.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        postDraw.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        cmdList_->ResourceBarrier(1, &postDraw);
    }

    if (drawUi) {
        D3D12_VIEWPORT fullVp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
        D3D12_RECT fullScissor{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};
        cmdList_->RSSetViewports(1, &fullVp);
        cmdList_->RSSetScissorRects(1, &fullScissor);
        ImGui::Render();
        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), cmdList_.Get());
    } else {
        ImGui::EndFrame();
    }

    D3D12_RESOURCE_BARRIER bbToPresent{};
    bbToPresent.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bbToPresent.Transition.pResource = bb;
    bbToPresent.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    bbToPresent.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    bbToPresent.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmdList_->ResourceBarrier(1, &bbToPresent);
}

bool D3D12Context::EndFrame(PresentSyncMode syncMode) {
    cmdList_->Close();
    ID3D12CommandList* lists[] = {cmdList_.Get()};
    cmdQueue_->ExecuteCommandLists(1, lists);

    UINT syncInterval = 0;
    UINT flags = 0;
    if (syncMode == PresentSyncMode::AllowTearing && telemetry_.tearingSupported) {
        flags = DXGI_PRESENT_ALLOW_TEARING;
    } else if (syncMode == PresentSyncMode::VSync) {
        syncInterval = 1;
    }
    const HRESULT hr = swapChain_->Present(syncInterval, flags);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        telemetry_.deviceRemovedReason = device_ ? static_cast<long>(device_->GetDeviceRemovedReason()) : static_cast<long>(hr);
        return false;
    }

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (lastPresentQpc_ != 0) {
        const double dt = static_cast<double>(now.QuadPart - lastPresentQpc_) * qpcFreqMs_;
        telemetry_.presentIntervalMs = dt;
        telemetry_.presentFps = (dt > 0.0) ? (1000.0 / dt) : 0.0;
        if (dt > 42.0) {
            ++telemetry_.presentSpikes;
        }
    }
    lastPresentQpc_ = static_cast<uint64_t>(now.QuadPart);

    const uint64_t fv = nextFenceValue_++;
    cmdQueue_->Signal(fence_.Get(), fv);
    frameFenceValues_[currentBackBuffer_] = fv;
    return true;
}

uint64_t D3D12Context::AcrylicBlurTextureId() const {
    if (!srvUavHeap_) return 0;
    auto h = srvUavHeap_->GetGPUDescriptorHandleForHeapStart();
    h.ptr += 11ULL * srvUavDescSize_;
    return h.ptr;
}

uint64_t D3D12Context::IconAtlasTextureId() const {
    if (!srvUavHeap_ || !hasIconAtlas_) return 0;
    auto h = srvUavHeap_->GetGPUDescriptorHandleForHeapStart();
    h.ptr += 12ULL * srvUavDescSize_;
    return h.ptr;
}

bool D3D12Context::UploadIconAtlas(const IconAtlasPixels& atlas, std::string* outError) {
    if (atlas.width == 0 || atlas.height == 0 || atlas.rgba.size() != static_cast<size_t>(atlas.width) * atlas.height * 4) {
        if (outError) *outError = "Invalid icon atlas dimensions";
        return false;
    }

    WaitForGpu();

    D3D12_RESOURCE_DESC texDesc{};
    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Width = atlas.width;
    texDesc.Height = atlas.height;
    texDesc.DepthOrArraySize = 1;
    texDesc.MipLevels = 1;
    texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texDesc.SampleDesc.Count = 1;

    D3D12_HEAP_PROPERTIES defProp{D3D12_HEAP_TYPE_DEFAULT};
    ComPtr<ID3D12Resource> newTex;
    HRESULT hr = device_->CreateCommittedResource(
        &defProp, D3D12_HEAP_FLAG_NONE, &texDesc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&newTex));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateCommittedResource iconAtlas", hr);
        return false;
    }

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT numRows = 0;
    UINT64 rowSizeBytes = 0;
    UINT64 totalBytes = 0;
    device_->GetCopyableFootprints(&texDesc, 0, 1, 0, &footprint, &numRows, &rowSizeBytes, &totalBytes);

    D3D12_HEAP_PROPERTIES upProp{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = totalBytes;
    bufDesc.Height = 1;
    bufDesc.DepthOrArraySize = 1;
    bufDesc.MipLevels = 1;
    bufDesc.SampleDesc.Count = 1;
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ComPtr<ID3D12Resource> staging;
    hr = device_->CreateCommittedResource(
        &upProp, D3D12_HEAP_FLAG_NONE, &bufDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staging));
    if (FAILED(hr)) {
        if (outError) *outError = HrMsg("CreateCommittedResource iconStaging", hr);
        return false;
    }

    uint8_t* mapped = nullptr;
    hr = staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
    if (FAILED(hr) || !mapped) {
        if (outError) *outError = HrMsg("Map iconStaging", hr);
        return false;
    }

    const size_t srcRowBytes = static_cast<size_t>(atlas.width) * 4;
    for (uint32_t y = 0; y < atlas.height; ++y) {
        std::memcpy(mapped + footprint.Offset + static_cast<size_t>(y) * footprint.Footprint.RowPitch,
                    atlas.rgba.data() + static_cast<size_t>(y) * srcRowBytes,
                    srcRowBytes);
    }
    staging->Unmap(0, nullptr);

    cmdAllocators_[0]->Reset();
    cmdList_->Reset(cmdAllocators_[0].Get(), nullptr);

    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
    dstLoc.pResource = newTex.Get();
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dstLoc.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
    srcLoc.pResource = staging.Get();
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    srcLoc.PlacedFootprint = footprint;

    cmdList_->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = newTex.Get();
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmdList_->ResourceBarrier(1, &barrier);

    cmdList_->Close();
    ID3D12CommandList* lists[] = {cmdList_.Get()};
    cmdQueue_->ExecuteCommandLists(1, lists);
    WaitForGpu();

    iconAtlasTex_ = std::move(newTex);
    hasIconAtlas_ = true;

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MipLevels = 1;

    auto cpu12 = srvUavHeap_->GetCPUDescriptorHandleForHeapStart();
    cpu12.ptr += 12ULL * srvUavDescSize_;
    device_->CreateShaderResourceView(iconAtlasTex_.Get(), &srvDesc, cpu12);

    return true;
}

bool D3D12Context::ReadbackScaledSdr(std::vector<uint8_t>& outRgba, uint32_t& outW, uint32_t& outH) {
    if (!device_ || !scaledSdrTex_ || !cmdQueue_) return false;
    WaitForGpu();

    outW = scaledTexWidth_;
    outH = scaledTexHeight_;
    const D3D12_RESOURCE_DESC texDesc = scaledSdrTex_->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT numRows = 0;
    UINT64 rowSizeBytes = 0;
    UINT64 totalBytes = 0;
    device_->GetCopyableFootprints(&texDesc, 0, 1, 0, &footprint, &numRows, &rowSizeBytes, &totalBytes);

    D3D12_HEAP_PROPERTIES rbProp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rbDesc{};
    rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbDesc.Width = totalBytes;
    rbDesc.Height = 1;
    rbDesc.DepthOrArraySize = 1;
    rbDesc.MipLevels = 1;
    rbDesc.SampleDesc.Count = 1;
    rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ComPtr<ID3D12Resource> readback;
    if (FAILED(device_->CreateCommittedResource(
            &rbProp, D3D12_HEAP_FLAG_NONE, &rbDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)))) {
        return false;
    }

    cmdAllocators_[0]->Reset();
    cmdList_->Reset(cmdAllocators_[0].Get(), nullptr);

    D3D12_RESOURCE_BARRIER bToCopy{};
    bToCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bToCopy.Transition.pResource = scaledSdrTex_.Get();
    bToCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    bToCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    bToCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmdList_->ResourceBarrier(1, &bToCopy);

    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
    dstLoc.pResource = readback.Get();
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dstLoc.PlacedFootprint = footprint;

    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
    srcLoc.pResource = scaledSdrTex_.Get();
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    srcLoc.SubresourceIndex = 0;

    cmdList_->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

    D3D12_RESOURCE_BARRIER bToUav = bToCopy;
    bToUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    bToUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    cmdList_->ResourceBarrier(1, &bToUav);

    cmdList_->Close();
    ID3D12CommandList* lists[] = {cmdList_.Get()};
    cmdQueue_->ExecuteCommandLists(1, lists);
    WaitForGpu();

    uint8_t* mapped = nullptr;
    D3D12_RANGE range{0, static_cast<SIZE_T>(totalBytes)};
    if (FAILED(readback->Map(0, &range, reinterpret_cast<void**>(&mapped))) || !mapped) {
        return false;
    }

    const size_t dstRowBytes = static_cast<size_t>(outW) * 4;
    outRgba.resize(dstRowBytes * outH);
    for (uint32_t y = 0; y < outH; ++y) {
        std::memcpy(outRgba.data() + static_cast<size_t>(y) * dstRowBytes,
                    mapped + footprint.Offset + static_cast<size_t>(y) * footprint.Footprint.RowPitch,
                    dstRowBytes);
    }
    D3D12_RANGE empty{0, 0};
    readback->Unmap(0, &empty);
    return true;
}

void D3D12Context::WaitForGpu() {
    if (!cmdQueue_ || !fence_) return;
    const uint64_t fv = nextFenceValue_++;
    cmdQueue_->Signal(fence_.Get(), fv);
    if (fence_->GetCompletedValue() < fv) {
        fence_->SetEventOnCompletion(fv, fenceEvent_);
        WaitForSingleObject(fenceEvent_, INFINITE);
    }
}

void D3D12Context::Shutdown() {
    WaitForGpu();
    dmlNeuralFg_.Shutdown();
    motionEngine_.Shutdown();

    if (imguiInitialized_) {
        ImGui_ImplDX12_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        imguiInitialized_ = false;
    }

    if (uploadRingBuffer_ && mappedUploadPtr_) {
        uploadRingBuffer_->Unmap(0, nullptr);
        mappedUploadPtr_ = nullptr;
    }
    if (reshadeCbBuffer_ && mappedReShadeCbPtr_) {
        reshadeCbBuffer_->Unmap(0, nullptr);
        mappedReShadeCbPtr_ = nullptr;
    }

    if (fenceEvent_) {
        CloseHandle(fenceEvent_);
        fenceEvent_ = nullptr;
    }
    if (waitableObject_) {
        CloseHandle(waitableObject_);
        waitableObject_ = nullptr;
    }
}

}  // namespace fb
