#include "ui/icon_atlas.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d2d1_3.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>

using Microsoft::WRL::ComPtr;

namespace fb {

namespace {

constexpr uint32_t kIconSize = 64;

const wchar_t* IconFilename(IconId id) {
    switch (id) {
        case IconId::AppLogo: return L"app_logo.svg";
        case IconId::Capture: return L"capture.svg";
        case IconId::Cadence: return L"cadence.svg";
        case IconId::Picture: return L"picture.svg";
        case IconId::Shaders: return L"shaders.svg";
        case IconId::Telemetry: return L"telemetry.svg";
        case IconId::Pin: return L"pin.svg";
        case IconId::PinFilled: return L"pin_filled.svg";
        case IconId::Close: return L"close.svg";
        case IconId::ChevronRight: return L"chevron_right.svg";
        case IconId::Power: return L"power.svg";
        case IconId::Refresh: return L"refresh.svg";
        case IconId::Display: return L"display.svg";
        case IconId::Sparkle: return L"sparkle.svg";
        case IconId::Audio: return L"audio.svg";
        default: return L"";
    }
}

}  // namespace

bool BuildIconAtlasFromSvgDir(const std::wstring& iconDir, IconAtlasPixels& outAtlas, std::string* outError) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didCoInit = SUCCEEDED(hr);
    (void)didCoInit;

    ComPtr<IWICImagingFactory> wicFactory;
    hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wicFactory));
    if (FAILED(hr) || !wicFactory) {
        if (outError) *outError = "Failed to create WICImagingFactory";
        return false;
    }

    ComPtr<ID2D1Factory1> d2dFactory;
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr,
                           reinterpret_cast<void**>(d2dFactory.GetAddressOf()));
    if (FAILED(hr) || !d2dFactory) {
        if (outError) *outError = "Failed to create D2D1Factory1";
        return false;
    }

    constexpr uint32_t count = static_cast<uint32_t>(IconId::Count);
    outAtlas.iconSize = kIconSize;
    outAtlas.width = count * kIconSize;
    outAtlas.height = kIconSize;
    outAtlas.rgba.assign(static_cast<size_t>(outAtlas.width) * outAtlas.height * 4, 0);

    ComPtr<IWICBitmap> wicBmp;
    hr = wicFactory->CreateBitmap(kIconSize, kIconSize, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wicBmp);
    if (FAILED(hr) || !wicBmp) {
        if (outError) *outError = "WIC CreateBitmap failed";
        return false;
    }

    D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);

    ComPtr<ID2D1RenderTarget> rt;
    hr = d2dFactory->CreateWicBitmapRenderTarget(wicBmp.Get(), &rtProps, &rt);
    if (FAILED(hr) || !rt) {
        if (outError) *outError = "CreateWicBitmapRenderTarget failed";
        return false;
    }

    ComPtr<ID2D1DeviceContext5> dc5;
    hr = rt.As(&dc5);
    if (FAILED(hr) || !dc5) {
        if (outError) *outError = "ID2D1DeviceContext5 not available";
        return false;
    }

    std::vector<uint8_t> tile(kIconSize * kIconSize * 4);
    for (uint32_t i = 0; i < count; ++i) {
        const auto id = static_cast<IconId>(i);
        const std::wstring svgPath = (std::filesystem::path(iconDir) / IconFilename(id)).wstring();

        ComPtr<IStream> stream;
        hr = SHCreateStreamOnFileEx(svgPath.c_str(), STGM_READ | STGM_SHARE_DENY_WRITE, FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &stream);
        if (FAILED(hr) || !stream) {
            if (outError) {
                char buf[128]{};
                std::snprintf(buf, sizeof(buf), "Missing SVG icon index %u", i);
                *outError = buf;
            }
            return false;
        }

        ComPtr<ID2D1SvgDocument> svgDoc;
        hr = dc5->CreateSvgDocument(stream.Get(), D2D1::SizeF(24.0f, 24.0f), &svgDoc);
        if (FAILED(hr) || !svgDoc) {
            if (outError) *outError = "CreateSvgDocument failed";
            return false;
        }

        dc5->BeginDraw();
        dc5->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
        dc5->SetTransform(D2D1::Matrix3x2F::Scale(static_cast<float>(kIconSize) / 24.0f,
                                                  static_cast<float>(kIconSize) / 24.0f));
        dc5->DrawSvgDocument(svgDoc.Get());
        hr = dc5->EndDraw();
        if (FAILED(hr)) {
            if (outError) *outError = "D2D EndDraw failed";
            return false;
        }

        ComPtr<IWICBitmapLock> lock;
        WICRect rect{0, 0, static_cast<INT>(kIconSize), static_cast<INT>(kIconSize)};
        hr = wicBmp->Lock(&rect, WICBitmapLockRead, &lock);
        if (FAILED(hr) || !lock) {
            if (outError) *outError = "WICBitmapLock failed";
            return false;
        }

        UINT stride = 0;
        UINT bufSize = 0;
        BYTE* ptr = nullptr;
        lock->GetStride(&stride);
        lock->GetDataPointer(&bufSize, &ptr);

        // Convert PBGRA -> straight RGBA into horizontal atlas slot i
        for (uint32_t y = 0; y < kIconSize; ++y) {
            const uint8_t* srcRow = ptr + y * stride;
            uint8_t* dstRow = outAtlas.rgba.data() + (static_cast<size_t>(y) * outAtlas.width + i * kIconSize) * 4;
            for (uint32_t x = 0; x < kIconSize; ++x) {
                const uint8_t b = srcRow[x * 4 + 0];
                const uint8_t g = srcRow[x * 4 + 1];
                const uint8_t r = srcRow[x * 4 + 2];
                const uint8_t a = srcRow[x * 4 + 3];
                if (a > 0 && a < 255) {
                    dstRow[x * 4 + 0] = static_cast<uint8_t>((std::min)(255, (static_cast<int>(r) * 255) / a));
                    dstRow[x * 4 + 1] = static_cast<uint8_t>((std::min)(255, (static_cast<int>(g) * 255) / a));
                    dstRow[x * 4 + 2] = static_cast<uint8_t>((std::min)(255, (static_cast<int>(b) * 255) / a));
                } else {
                    dstRow[x * 4 + 0] = r;
                    dstRow[x * 4 + 1] = g;
                    dstRow[x * 4 + 2] = b;
                }
                dstRow[x * 4 + 3] = a;
            }
        }
    }

    return true;
}

}  // namespace fb
