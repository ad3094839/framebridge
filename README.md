# FrameBridge

Ultra-low-latency DirectX 12 Windows capture and enhancement host for HDMI/UVC game consoles and video sources (`1080p60` over USB 3.0 UVC), featuring AVX2 duplicate-frame cadence gating, a **Unified Native D3D12 Compute Motion Engine** (**Shared 2D Optical Flow** + **2D Temporal Super-Resolution `1080p → 1440p`** + **In-App Multi-Rate `2× / 3× / 4×` Frame Generation**), optional **Async DirectML Neural RIFE** acceleration, `1080p` post-processing + built-in custom `.fx` shaders, and a locked Windows 11 Fluent/Acrylic overlay rendered post-interpolation.

---

## Features

- **Zero-CPU Color Conversion & Latest-Frame-Wins Mailbox:**
  - Captures uncompressed `YUY2` (and `NV12` fallback) via Windows Media Foundation (`IMFSourceReader` with `MF_LOW_LATENCY = TRUE`).
  - Runs a `<0.07 ms` CPU AVX2 luma-only Mean Absolute Difference (MAD) check *before* copying frames into a 3-slot persistent `D3D12_HEAP_TYPE_UPLOAD` ring-buffer.
  - Unpacks `YUY2 → linear R16G16B16A16_FLOAT` on the GPU (`60×68` thread groups) with ITU-R BT.709 Limited (`16–235`) / Full (`0–255`) range toggle and **4-tap Catmull-Rom cubic chroma upsampling** (`4:2:2 → 4:4:4`).
- **Multi-Rate Cadence Engine:**
  - **60 FPS (1:1):** Accepts 100% of frames.
  - **30 FPS Locked:** Drops duplicate odd frames for a rock-solid `30.00 Hz` cadence + phase-lock watchdog that snaps onto the lowest-latency copy if a USB packet drops.
  - **40 / 45 Adaptive:** Drops duplicates dynamically when `MAD < threshold`.
  - **Auto-Detect:** Tracks unique FPS over a 30-frame sliding window to switch automatically between `30`, `Adaptive`, and `60 FPS`.
  - **Optional Smooth Pacer:** High-resolution waitable timer + QPC spin-tail (`33.3 ms` / `25.0 ms` / `22.2 ms`) for external driver frame-generation smoothing when In-App FG is `Off`.
- **1080p Post-Processing + Built-In Custom `.fx` Engine:**
  - **Compute PostFX:** HDMI debanding (rotated 4-tap neighborhood + IGN dither), **Black Floor (Lift) / White Clip (Gain)**, Vibrance, Saturation, Gamma, and Contrast.
  - **Built-In `.fx` Shaders (`shaders/fx/`):** Self-contained `.fx` parser & runtime DXIL (`dxcompiler.dll`) / DXBC (`d3dcompiler_47.dll`) compiler with 5 bundled MIT-licensed effects (`Clarity`, `FilmicTonemap`, `FXAA_Fast`, `LumaSharpen`, `CinematicGlow`) and auto-generated sliders in the overlay.
- **Unified Native D3D12 Compute Motion Engine (Zero External Dependencies):**
  - **Shared 2D Optical Flow v2 (`of_pyramid.hlsl`, `of_estimate.hlsl`, `of_filter.hlsl`, `of_masks.hlsl`):** 5-level Perceptual Luma + `3×3` Census Transform pyramid (`960×540` L0 → `60×34` L4), coarse-to-fine bidirectional `8×6` `msad4` + Census Hamming block matching with 6-prior PatchMatch initialization, per-level `3×3` vector median + edge-aware joint bilateral flow filtering, `960×540` forward–backward disocclusion mask, and automatic Static-HUD detector.
  - **Shared-Flow 2D Temporal Super-Resolution (`tsr_resolve.hlsl`, `1080p → 2560×1440`):** 5-tap Catmull-Rom history reprojection, `3×3` YCoCg variance clipping, HUD preservation, and Contrast Adaptive Sharpening + 1-bit temporal IGN dither (`Bilinear` / `Edge 12-Tap` / `2D-TSR` selectable in Picture & FX widget).
  - **In-App Multi-Rate 2D Frame Generation (`fg_synthesize.hlsl`, `2× / 3× / 4×`) + Optional DirectML Neural FG:** Directional occlusion-selecting bidirectional synthesis (`30 → 60/90/120 FPS` or `60 → 120 FPS`) with flow-divergence halo suppression, jitter-free QPC sub-frame pacer (`FrameGenPacer`), per-slider reset buttons app-wide, scene-cut MAD detection, Static-HUD bypass, visual debug views (`Flow / Disocc / HUD`), and dedicated Async Compute `DirectML.dll` Neural RIFE backend with 12-tap edge-adaptive `1440p` + confidence-gated HF detail unpack.
- **`Raw Passthrough` Master Switch (`F2`) & Shipped `Default` Profile:** Instantaneous before/after comparison (`Raw (F2)` in Command Dock or Capture tab) bypassing PostFX, `.fx` shaders, TSR, CAS, and Frame Gen without altering saved settings; ships with `profiles\Default.ini` auto-loaded on first launch plus custom `.ini` profile save/load/delete.
- **Laptop-Friendly Capture & Power Management:**
  - Automatically prevents Windows display sleep / dimming while actively streaming HDMI video (`SetThreadExecutionState`), and throttles/pauses rendering when minimized or idle without signal.
  - Remembers the last-used capture card in `framebridge.ini` and deprioritizes built-in laptop webcams when auto-selecting a capture device.
  - Handles USB capture card and audio endpoint hot-plugging automatically via `WM_DEVICECHANGE`.
- **Low-Latency HDMI Audio Passthrough + Auto Lip-Sync Compensation (WASAPI):**
  - Event-driven shared WASAPI capture-to-render loopback (`IAudioClient3` low-latency engine periods when available + `AUTOCONVERTPCM` fallback) operating in canonical `48 kHz` stereo float32 without exclusive-mode lockouts.
  - Built-in `500 ms` stereo delay ring with ±0.5% PI clock-drift resampling, click-free volume/mute ramping (`F3`), live stereo peak meter, and automatic lip-sync delay estimation tied to active Frame Gen (`2× / 3× / 4×`), Smooth Pacer, GPU render latency, and `Raw Passthrough` (`F2`), plus `-50..+200 ms` manual trim.
- **Flexible Windowed / Borderless Display & Framing:**
  - Launch into borderless fullscreen or press **`Alt+Enter`** at any time to toggle between borderless fullscreen and resizable `1600×900` windowed mode.
  - Centered `16:9 Fit`, cropped ultrawide (`21:9 Fill`), or unscaled `1:1 Native` rendered via a standard DX12 graphics RTV draw pass (compatible with external driver frame generation when In-App FG is `Off`).
- **Windows 11 Fluent / Acrylic Tabbed Overlay:**
  - Single left-side tabbed dock (**Capture**, **Cadence**, **Picture**, **Stats**, **About**) with **1/4-res 2-pass separable Gaussian blur** (`acrylic_blur.hlsl`), luminosity grain, soft drop shadows, and `1 px` inner-glow borders.
  - **Crisp Native SVG Icons & Windows 11 Typography:** 15 custom vector `.svg` icons rasterized via Direct2D 1.3 + WIC at startup, paired with static `Segoe UI` and `Cascadia Mono` tabular telemetry fonts.
  - Auto-saves all settings, selected capture device, audio config, and `.fx` shader parameters to `framebridge.ini`.

---

## Requirements

- **OS:** Windows 11 (x64)
- **GPU:** DirectX 12 SM 6.0+ discrete GPU (explicitly prefers `DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE`)
- **Capture Card:** USB 3.0 UVC HDMI capture device exposing uncompressed `1920×1080 @ 60 Hz YUY2` or `NV12`
- **Build Tools:** Visual Studio 2022 / Build Tools (C++20 + Windows 11 SDK with `dxc.exe` / `dxcompiler.dll`), CMake, and Ninja

---

## Building from Source

Open a **Visual Studio 2022 x64 Developer Command Prompt** (or initialize `vcvars64.bat`) in the repository root:

```bat
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

### Build Outputs (`build\`)
- `framebridge.exe` — Main DirectX 12 capture, upscale & frame-generation host
- `framebridge_probe.exe` — Capture format enumerator & R1/R2 jitter/noise-floor benchmark CLI
- `framebridge_tests.exe` — Automated unit test suite (`ctest --test-dir build --output-on-failure`)

---

## Usage & Controls

1. Connect your console / HDMI source (`1080p @ 60 Hz`, Standard/Limited RGB recommended) to your USB 3.0 capture card.
2. Launch `.\build\framebridge.exe` (or `framebridge.exe` from a release bundle — `profiles\Default.ini`, `onnxruntime.dll`, and `models\rife.onnx` are pre-bundled in release archives).
3. **(Building from source with DirectML Neural RIFE):** To stage `onnxruntime.dll` and `rife.onnx` locally before building, run `.\scripts\fetch_rife_dml.ps1` and rebuild.

### Keyboard Shortcuts
| Key / Mouse | Action |
| :--- | :--- |
| **`F1`** or Left-Edge Pull Tab | Toggle Fluent Tabbed Overlay |
| **`F2`** or `Raw (F2)` | Toggle **Raw Passthrough** (bypass all PostFX, `.fx` shaders, TSR, CAS & Frame Gen) |
| **`F3`** or Audio Dock Button | Toggle **HDMI Audio Mute** |
| **`Alt + Enter`** | Toggle **Borderless Fullscreen** / **Windowed** (`1600×900` resizable) |
| **Mouse Move** | Reveals the Top Floating Command Bar for 3 seconds when overlay is dismissed |
| **`Shift + Esc`** | Exit application |

---

## Adding Custom `.fx` Shaders

Drop single-pass or multi-pass `.fx` files (supporting standard `FrameBridge::BackBuffer` or `ReShade::BackBuffer` / `tex2D` / `uniform` syntax) into `build\shaders\fx\` (or `shaders\fx\` before building), then click **`Reload .fx`** in the **Picture & FX** widget. Controls and enabled states appear automatically and persist in `framebridge.ini`.

---

## Diagnostics & Benchmarking

List all connected capture devices and native uncompressed formats:
```bat
.\build\framebridge_probe.exe --list
```

List active WASAPI audio input and output endpoints:
```bat
.\build\framebridge_probe.exe --list-audio
```

Run a 10-second capture jitter & HDMI noise-floor benchmark (R1/R2):
```bat
.\build\framebridge_probe.exe --benchmark-r1 --seconds 10
```

Run an offscreen D3D12 smoke test verifying all pipelines & `.fx` compilation:
```bat
.\build\framebridge.exe --smoke-test
```

Run the backend objective Frame Generation quality (PSNR / MAE) & pacing benchmark (writes `tests\fg_benchmark.log`):
```bat
.\build\framebridge.exe --benchmark-fg
```

---

## Troubleshooting

- **Black screen or no signal:** Open **Capture & Display**, click **Refresh Devices**, verify a `YUY2` or `NV12` uncompressed mode is selected (not `MJPG`), and verify HDCP is disabled on your console/source. You can also toggle **Test Pattern** in Capture & Display to verify GPU output independently.
- **Washed-out or crushed shadows:** Switch **Range** between `Console Standard HDMI (16-235)` and `Full RGB (0-255)`, or adjust **Black Floor (Lift)** and **White Clip (Gain)** under **Picture & FX**.
- **Graphics device removed (`DXGI_ERROR_DEVICE_REMOVED`):** FrameBridge displays the returned `HRESULT` reason cleanly and exits safely without hanging; update GPU drivers or reduce overclock/undervolt settings if triggered.

---

## Project Layout

```text
├── CMakeLists.txt
├── LICENSE                          # MIT License
├── THIRD_PARTY_LICENSES.txt         # Third-party license notices (Dear ImGui, ONNX Runtime, DirectML, Practical-RIFE)
├── README.md
├── .github/workflows/build.yml      # GitHub Actions Windows x64 CI build + artifact packaging
├── assets/
│   ├── framebridge.ico              # Multi-resolution Windows application icon (16, 32, 48, 256)
│   ├── framebridge.rc               # Windows icon & version metadata resource
│   ├── resource.h
│   └── icons/                       # 14 Fluent SVG icons rasterized at startup via Direct2D 1.3
├── scripts/
│   └── fetch_rife_dml.ps1           # Optional ONNX Runtime DirectML + RIFE model staging script
├── shaders/
│   ├── yuy2_to_rgba.hlsl            # BT.709 YUY2 -> linear RGBA16F (4-tap Catmull-Rom chroma)
│   ├── nv12_to_rgba.hlsl            # BT.709 NV12 -> linear RGBA16F compute pass
│   ├── postfx_grade.hlsl            # 1080p HDMI debanding, Lift/Gain & color grading compute pass
│   ├── cas_upscale.hlsl             # 12-tap Edge-Adaptive + Contrast Adaptive Sharpening + IGN dither
│   ├── of_pyramid.hlsl              # 5-level Perceptual Luma + 3x3 Census Transform pyramid
│   ├── of_estimate.hlsl             # Coarse-to-fine bidirectional msad4 + Census optical flow
│   ├── of_filter.hlsl               # Vector median + edge-aware joint bilateral flow filter
│   ├── of_masks.hlsl                # Forward-backward disocclusion & auto Static-HUD detector
│   ├── tsr_resolve.hlsl             # Shared-flow 2D Temporal Super-Resolution (1080p -> 1440p)
│   ├── fg_synthesize.hlsl           # Multi-rate occlusion-aware bidirectional 2D Frame Gen
│   ├── dml_tensor_io.hlsl           # DirectML tensor pack/unpack + 12-tap Edge-Adaptive + CAS resolve
│   ├── acrylic_blur.hlsl            # 1/4-res 2-pass Acrylic backdrop blur compute shader
│   ├── present_quad.hlsl            # Graphics RTV fullscreen-triangle draw pass (16:9 / 21:9 / 1:1)
│   └── fx/                          # Built-in .fx shaders (Clarity, FilmicTonemap, FXAA_Fast, LumaSharpen, CinematicGlow)
├── src/
│   ├── main.cpp
│   ├── audio/                       # WASAPI HDMI audio passthrough + 500 ms drift-compensating delay ring
│   ├── cadence/                     # AVX2 luma MAD + CadenceEngine + FrameGenPacer
│   ├── capture/                     # Async Media Foundation UVC capture + wait-free triple buffer
│   ├── config/                      # Render settings, framebridge.ini & user profiles manager
│   ├── postfx/                      # Zero-dependency custom .fx parser & DXC/D3DCompile compiler
│   ├── probe/                       # Capture device enumerator & R1/R2 CLI diagnostic probe
│   ├── render/                      # D3D12 context + MotionEngine + Async DirectML + FG benchmark + Acrylic UI
│   └── ui/                          # Locked Fluent/Acrylic overlay & D2D SVG icon atlas
└── tests/
    └── test_main.cpp                # AVX2 MAD, CadenceEngine, FrameGenPacer, Profiles, .fx & SVG tests
```

---

## License

FrameBridge is released under the [MIT License](LICENSE). See [THIRD_PARTY_LICENSES.txt](THIRD_PARTY_LICENSES.txt) for notices covering Dear ImGui (fetched automatically via CMake) and optional runtime components.
