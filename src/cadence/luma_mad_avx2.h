#pragma once

#include <cstddef>
#include <cstdint>

namespace fb {

/// Computes Mean Absolute Difference (0.0 .. 255.0) over the Y (luma) bytes of two contiguous YUY2 buffers.
double ComputeYuy2LumaMadAvx2(const uint8_t* curr, const uint8_t* prev, size_t byteCount);

/// Stride-aware YUY2 luma MAD (handles capture buffers where row pitch > width * 2).
double ComputeYuy2LumaMadStridedAvx2(
    const uint8_t* curr, int32_t currPitch,
    const uint8_t* prev, int32_t prevPitch,
    uint32_t width, uint32_t height);

/// Scalar reference implementation for YUY2 luma MAD verification.
double ComputeYuy2LumaMadScalar(const uint8_t* curr, const uint8_t* prev, size_t byteCount);

/// Computes Mean Absolute Difference (0.0 .. 255.0) over the contiguous Y plane of NV12 buffers.
double ComputeNv12LumaMadAvx2(const uint8_t* currY, const uint8_t* prevY, size_t yByteCount);

/// Stride-aware NV12 Y-plane luma MAD.
double ComputeNv12LumaMadStridedAvx2(
    const uint8_t* currY, int32_t currPitch,
    const uint8_t* prevY, int32_t prevPitch,
    uint32_t width, uint32_t height);

}  // namespace fb
