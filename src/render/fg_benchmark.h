#pragma once

#include "render/d3d12_context.h"

#include <string>

namespace fb {

/// Backend-only quality (PSNR / MAE on full frame, moving region, and static HUD) +
/// GPU latency + FrameGenPacer timing jitter benchmark. Writes output to `tests/fg_benchmark.log`.
bool RunBackendFgBenchmark(
    D3D12Context& d3d,
    const std::wstring& logFilePath,
    std::string* outSummary = nullptr);

}  // namespace fb
