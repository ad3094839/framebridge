#include "cadence/luma_mad_avx2.h"

#include <immintrin.h>
#include <algorithm>
#include <cmath>

namespace fb {

namespace {

inline uint64_t SumYuy2LumaRowAvx2(const uint8_t* curr, const uint8_t* prev, size_t byteCount, const __m256i& mask) {
    __m256i acc = _mm256_setzero_si256();
    size_t i = 0;

    for (; i + 64 <= byteCount; i += 64) {
        const __m256i c0 = _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(curr + i)), mask);
        const __m256i p0 = _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(prev + i)), mask);
        const __m256i c1 = _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(curr + i + 32)), mask);
        const __m256i p1 = _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(prev + i + 32)), mask);

        const __m256i sad0 = _mm256_sad_epu8(c0, p0);
        const __m256i sad1 = _mm256_sad_epu8(c1, p1);
        acc = _mm256_add_epi64(acc, _mm256_add_epi64(sad0, sad1));
    }

    for (; i + 32 <= byteCount; i += 32) {
        const __m256i c = _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(curr + i)), mask);
        const __m256i p = _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(prev + i)), mask);
        acc = _mm256_add_epi64(acc, _mm256_sad_epu8(c, p));
    }

    alignas(32) uint64_t lanes[4]{};
    _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), acc);
    uint64_t sum = lanes[0] + lanes[1] + lanes[2] + lanes[3];

    for (; i + 1 < byteCount; i += 2) {
        const int diff = static_cast<int>(curr[i]) - static_cast<int>(prev[i]);
        sum += static_cast<uint64_t>(diff < 0 ? -diff : diff);
    }

    return sum;
}

inline uint64_t SumNv12RowAvx2(const uint8_t* curr, const uint8_t* prev, size_t byteCount) {
    __m256i acc = _mm256_setzero_si256();
    size_t i = 0;

    for (; i + 64 <= byteCount; i += 64) {
        const __m256i c0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(curr + i));
        const __m256i p0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(prev + i));
        const __m256i c1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(curr + i + 32));
        const __m256i p1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(prev + i + 32));
        acc = _mm256_add_epi64(acc, _mm256_add_epi64(_mm256_sad_epu8(c0, p0), _mm256_sad_epu8(c1, p1)));
    }

    for (; i + 32 <= byteCount; i += 32) {
        const __m256i c = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(curr + i));
        const __m256i p = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(prev + i));
        acc = _mm256_add_epi64(acc, _mm256_sad_epu8(c, p));
    }

    alignas(32) uint64_t lanes[4]{};
    _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), acc);
    uint64_t sum = lanes[0] + lanes[1] + lanes[2] + lanes[3];

    for (; i < byteCount; ++i) {
        const int diff = static_cast<int>(curr[i]) - static_cast<int>(prev[i]);
        sum += static_cast<uint64_t>(diff < 0 ? -diff : diff);
    }

    return sum;
}

}  // namespace

double ComputeYuy2LumaMadAvx2(const uint8_t* curr, const uint8_t* prev, size_t byteCount) {
    if (!curr || !prev || byteCount < 2) {
        return 0.0;
    }
    const __m256i mask = _mm256_set1_epi16(0x00FF);
    const uint64_t sum = SumYuy2LumaRowAvx2(curr, prev, byteCount, mask);
    const size_t lumaCount = byteCount / 2;
    return static_cast<double>(sum) / static_cast<double>(lumaCount);
}

double ComputeYuy2LumaMadStridedAvx2(
    const uint8_t* curr, int32_t currPitch,
    const uint8_t* prev, int32_t prevPitch,
    uint32_t width, uint32_t height) {
    if (!curr || !prev || width == 0 || height == 0) {
        return 0.0;
    }

    const size_t rowBytes = static_cast<size_t>(width) * 2;
    if (currPitch == static_cast<int32_t>(rowBytes) && prevPitch == static_cast<int32_t>(rowBytes)) {
        return ComputeYuy2LumaMadAvx2(curr, prev, rowBytes * height);
    }

    const __m256i mask = _mm256_set1_epi16(0x00FF);
    uint64_t totalSum = 0;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* cRow = curr + static_cast<ptrdiff_t>(y) * currPitch;
        const uint8_t* pRow = prev + static_cast<ptrdiff_t>(y) * prevPitch;
        totalSum += SumYuy2LumaRowAvx2(cRow, pRow, rowBytes, mask);
    }

    const double totalPixels = static_cast<double>(width) * static_cast<double>(height);
    return static_cast<double>(totalSum) / totalPixels;
}

double ComputeYuy2LumaMadScalar(const uint8_t* curr, const uint8_t* prev, size_t byteCount) {
    if (!curr || !prev || byteCount < 2) {
        return 0.0;
    }
    uint64_t sum = 0;
    for (size_t i = 0; i + 1 < byteCount; i += 2) {
        const int diff = static_cast<int>(curr[i]) - static_cast<int>(prev[i]);
        sum += static_cast<uint64_t>(diff < 0 ? -diff : diff);
    }
    return static_cast<double>(sum) / static_cast<double>(byteCount / 2);
}

double ComputeNv12LumaMadAvx2(const uint8_t* currY, const uint8_t* prevY, size_t yByteCount) {
    if (!currY || !prevY || yByteCount == 0) {
        return 0.0;
    }
    const uint64_t sum = SumNv12RowAvx2(currY, prevY, yByteCount);
    return static_cast<double>(sum) / static_cast<double>(yByteCount);
}

double ComputeNv12LumaMadStridedAvx2(
    const uint8_t* currY, int32_t currPitch,
    const uint8_t* prevY, int32_t prevPitch,
    uint32_t width, uint32_t height) {
    if (!currY || !prevY || width == 0 || height == 0) {
        return 0.0;
    }

    if (currPitch == static_cast<int32_t>(width) && prevPitch == static_cast<int32_t>(width)) {
        return ComputeNv12LumaMadAvx2(currY, prevY, static_cast<size_t>(width) * height);
    }

    uint64_t totalSum = 0;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* cRow = currY + static_cast<ptrdiff_t>(y) * currPitch;
        const uint8_t* pRow = prevY + static_cast<ptrdiff_t>(y) * prevPitch;
        totalSum += SumNv12RowAvx2(cRow, pRow, width);
    }
    const double totalPixels = static_cast<double>(width) * static_cast<double>(height);
    return static_cast<double>(totalSum) / totalPixels;
}

}  // namespace fb
