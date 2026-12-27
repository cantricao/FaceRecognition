/*
 * Arch-generic CPU SIMD kernels for pyramidal optical flow and NCC object tracking.
 *
 * Algorithms adapted from TensorFlow's Android demo object_tracking
 * (pillarpond/face-recognizer-android, Apache-2.0 License), replacing ARM-only
 * `arm_neon.h` intrinsics with Clang/GCC arch-generic 128-bit vector extensions
 * following android/ndk-samples/vectorization (`clang_vector.h` & `auto_vectorization.h`).
 *
 * Compiles to NEON on arm64-v8a, SSE2/AVX on x86_64, and vector ops on RISC-V
 * from a single portable C++20 implementation.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace simd_tracking {

// 128-bit arch-generic vector types (identical register footprint to NEON Q / XMM).
#if defined(__clang__) || defined(__GNUC__)
#define SIMD_TRACKING_HAS_VECTOR_EXT 1
using f32x4 = float __attribute__((__vector_size__(16)));
using i32x4 = int32_t __attribute__((__vector_size__(16)));
using u16x8 = uint16_t __attribute__((__vector_size__(16)));
using u8x16 = uint8_t __attribute__((__vector_size__(16)));
#else
#define SIMD_TRACKING_HAS_VECTOR_EXT 0
#endif

namespace detail {

template <typename VecT>
inline VecT loadUnaligned(const void* ptr) {
    VecT v{};
    std::memcpy(&v, ptr, sizeof(VecT));
    return v;
}

template <typename VecT>
inline void storeUnaligned(void* ptr, const VecT& v) {
    std::memcpy(ptr, &v, sizeof(VecT));
}

#if SIMD_TRACKING_HAS_VECTOR_EXT
inline float horizontalSum(f32x4 v) {
    float tmp[4];
    storeUnaligned(tmp, v);
    return (tmp[0] + tmp[1]) + (tmp[2] + tmp[3]);
}
#endif

}  // namespace detail

// ---------------------------------------------------------------------------
// Scalar / auto-vectorized reference kernels (mirrors auto_vectorization.h)
// ---------------------------------------------------------------------------
namespace scalar {

inline float computeMean(const float* values, int numVals) {
    if (numVals <= 0) return 0.0f;
    float sum = 0.0f;
    for (int i = 0; i < numVals; ++i) {
        sum += values[i];
    }
    return sum / static_cast<float>(numVals);
}

inline float computeStdDev(const float* values, int numVals, float mean) {
    if (numVals <= 0) return 0.0f;
    float sqSum = 0.0f;
    for (int i = 0; i < numVals; ++i) {
        const float d = values[i] - mean;
        sqSum += d * d;
    }
    return std::sqrt(sqSum / static_cast<float>(numVals));
}

inline float computeCrossCorrelation(const float* values1, const float* values2, int numVals) {
    if (numVals <= 0) return 0.0f;
    float sxy = 0.0f;
    for (int i = 0; i < numVals; ++i) {
        sxy += values1[i] * values2[i];
    }
    return sxy / static_cast<float>(numVals);
}

inline void calculateStructureTensorG(const float* valsX, const float* valsY,
                                      int numVals, float outG[4]) {
    float xx = 0.0f;
    float xy = 0.0f;
    float yy = 0.0f;
    for (int i = 0; i < numVals; ++i) {
        const float x = valsX[i];
        const float y = valsY[i];
        xx += x * x;
        xy += x * y;
        yy += y * y;
    }
    outG[0] += xx;
    outG[1] += xy;
    outG[2] = outG[1];
    outG[3] += yy;
}

inline void downsample2xAverage(const uint8_t* src, int srcW, int srcH, int srcStride,
                                uint8_t* dst, int dstStride) {
    const int dstW = srcW / 2;
    const int dstH = srcH / 2;
    for (int y = 0; y < dstH; ++y) {
        const uint8_t* r0 = src + (y * 2) * srcStride;
        const uint8_t* r1 = r0 + srcStride;
        uint8_t* out = dst + y * dstStride;
        for (int x = 0; x < dstW; ++x) {
            const int sx = x * 2;
            const uint32_t sum =
                static_cast<uint32_t>(r0[sx]) + r0[sx + 1] + r1[sx] + r1[sx + 1];
            out[x] = static_cast<uint8_t>((sum + 2u) >> 2);
        }
    }
}

inline void downsample4xAverage(const uint8_t* src, int srcW, int srcH, int srcStride,
                                uint8_t* dst, int dstStride) {
    const int dstW = srcW / 4;
    const int dstH = srcH / 4;
    for (int y = 0; y < dstH; ++y) {
        const uint8_t* base = src + (y * 4) * srcStride;
        uint8_t* out = dst + y * dstStride;
        for (int x = 0; x < dstW; ++x) {
            const int sx = x * 4;
            uint32_t sum = 0;
            for (int dy = 0; dy < 4; ++dy) {
                const uint8_t* row = base + dy * srcStride + sx;
                sum += static_cast<uint32_t>(row[0]) + row[1] + row[2] + row[3];
            }
            out[x] = static_cast<uint8_t>((sum + 8u) >> 4);
        }
    }
}

// Converts RGBA8888 to compact grayscale with integer downsampling factor >= 1.
inline void rgbaToGrayscaleDownsampled(const uint8_t* rgba, int srcW, int srcH, int srcStrideBytes,
                                       int factor, uint8_t* dst, int dstW, int dstH, int dstStride) {
    const int safeFactor = std::max(1, factor);
    for (int y = 0; y < dstH; ++y) {
        const int sy = std::min(srcH - 1, y * safeFactor);
        const uint8_t* row = rgba + sy * srcStrideBytes;
        uint8_t* out = dst + y * dstStride;
        for (int x = 0; x < dstW; ++x) {
            const int sx = std::min(srcW - 1, x * safeFactor) * 4;
            const uint32_t luma =
                (77u * row[sx + 0] + 150u * row[sx + 1] + 29u * row[sx + 2] + 128u) >> 8;
            out[x] = static_cast<uint8_t>(luma);
        }
    }
}

}  // namespace scalar

// ---------------------------------------------------------------------------
// Portable Clang/GCC 128-bit vector kernels (mirrors clang_vector.h)
// ---------------------------------------------------------------------------
namespace vec {

inline float computeMean(const float* values, int numVals) {
    if (numVals <= 0) return 0.0f;
#if SIMD_TRACKING_HAS_VECTOR_EXT
    f32x4 accum = {0.0f, 0.0f, 0.0f, 0.0f};
    int i = 0;
    for (; i + 4 <= numVals; i += 4) {
        accum += detail::loadUnaligned<f32x4>(values + i);
    }
    float sum = detail::horizontalSum(accum);
    for (; i < numVals; ++i) {
        sum += values[i];
    }
    return sum / static_cast<float>(numVals);
#else
    return scalar::computeMean(values, numVals);
#endif
}

inline float computeStdDev(const float* values, int numVals, float mean) {
    if (numVals <= 0) return 0.0f;
#if SIMD_TRACKING_HAS_VECTOR_EXT
    const f32x4 meanVec = {mean, mean, mean, mean};
    f32x4 accum = {0.0f, 0.0f, 0.0f, 0.0f};
    int i = 0;
    for (; i + 4 <= numVals; i += 4) {
        const f32x4 d = detail::loadUnaligned<f32x4>(values + i) - meanVec;
        accum += d * d;
    }
    float sqSum = detail::horizontalSum(accum);
    for (; i < numVals; ++i) {
        const float d = values[i] - mean;
        sqSum += d * d;
    }
    return std::sqrt(sqSum / static_cast<float>(numVals));
#else
    return scalar::computeStdDev(values, numVals, mean);
#endif
}

inline float computeCrossCorrelation(const float* values1, const float* values2, int numVals) {
    if (numVals <= 0) return 0.0f;
#if SIMD_TRACKING_HAS_VECTOR_EXT
    f32x4 accum = {0.0f, 0.0f, 0.0f, 0.0f};
    int i = 0;
    for (; i + 4 <= numVals; i += 4) {
        const f32x4 a = detail::loadUnaligned<f32x4>(values1 + i);
        const f32x4 b = detail::loadUnaligned<f32x4>(values2 + i);
        accum += a * b;
    }
    float sxy = detail::horizontalSum(accum);
    for (; i < numVals; ++i) {
        sxy += values1[i] * values2[i];
    }
    return sxy / static_cast<float>(numVals);
#else
    return scalar::computeCrossCorrelation(values1, values2, numVals);
#endif
}

inline void calculateStructureTensorG(const float* valsX, const float* valsY,
                                      int numVals, float outG[4]) {
#if SIMD_TRACKING_HAS_VECTOR_EXT
    f32x4 xx = {0.0f, 0.0f, 0.0f, 0.0f};
    f32x4 xy = {0.0f, 0.0f, 0.0f, 0.0f};
    f32x4 yy = {0.0f, 0.0f, 0.0f, 0.0f};
    int i = 0;
    for (; i + 4 <= numVals; i += 4) {
        const f32x4 x = detail::loadUnaligned<f32x4>(valsX + i);
        const f32x4 y = detail::loadUnaligned<f32x4>(valsY + i);
        xx += x * x;
        xy += x * y;
        yy += y * y;
    }
    float sxx = detail::horizontalSum(xx);
    float sxy = detail::horizontalSum(xy);
    float syy = detail::horizontalSum(yy);
    for (; i < numVals; ++i) {
        const float x = valsX[i];
        const float y = valsY[i];
        sxx += x * x;
        sxy += x * y;
        syy += y * y;
    }
    outG[0] += sxx;
    outG[1] += sxy;
    outG[2] = outG[1];
    outG[3] += syy;
#else
    scalar::calculateStructureTensorG(valsX, valsY, numVals, outG);
#endif
}

inline void downsample2xAverage(const uint8_t* src, int srcW, int srcH, int srcStride,
                                uint8_t* dst, int dstStride) {
    const int dstW = srcW / 2;
    const int dstH = srcH / 2;
#if SIMD_TRACKING_HAS_VECTOR_EXT
    for (int y = 0; y < dstH; ++y) {
        const uint8_t* r0 = src + (y * 2) * srcStride;
        const uint8_t* r1 = r0 + srcStride;
        uint8_t* out = dst + y * dstStride;
        int x = 0;
        // Process 8 output pixels (16 input bytes per row) per iteration using 128-bit u16x8.
        for (; x + 8 <= dstW; x += 8) {
            const int sx = x * 2;
            const u8x16 top = detail::loadUnaligned<u8x16>(r0 + sx);
            const u8x16 bot = detail::loadUnaligned<u8x16>(r1 + sx);
            const u16x8 topEven = {top[0], top[2], top[4], top[6], top[8], top[10], top[12], top[14]};
            const u16x8 topOdd  = {top[1], top[3], top[5], top[7], top[9], top[11], top[13], top[15]};
            const u16x8 botEven = {bot[0], bot[2], bot[4], bot[6], bot[8], bot[10], bot[12], bot[14]};
            const u16x8 botOdd  = {bot[1], bot[3], bot[5], bot[7], bot[9], bot[11], bot[13], bot[15]};
            const u16x8 avg = (topEven + topOdd + botEven + botOdd + u16x8{2, 2, 2, 2, 2, 2, 2, 2}) >> 2;
            uint8_t tmp[8] = {
                static_cast<uint8_t>(avg[0]), static_cast<uint8_t>(avg[1]),
                static_cast<uint8_t>(avg[2]), static_cast<uint8_t>(avg[3]),
                static_cast<uint8_t>(avg[4]), static_cast<uint8_t>(avg[5]),
                static_cast<uint8_t>(avg[6]), static_cast<uint8_t>(avg[7])
            };
            std::memcpy(out + x, tmp, 8);
        }
        for (; x < dstW; ++x) {
            const int sx = x * 2;
            const uint32_t sum =
                static_cast<uint32_t>(r0[sx]) + r0[sx + 1] + r1[sx] + r1[sx + 1];
            out[x] = static_cast<uint8_t>((sum + 2u) >> 2);
        }
    }
#else
    scalar::downsample2xAverage(src, srcW, srcH, srcStride, dst, dstStride);
#endif
}

inline void downsample4xAverage(const uint8_t* src, int srcW, int srcH, int srcStride,
                                uint8_t* dst, int dstStride) {
    const int dstW = srcW / 4;
    const int dstH = srcH / 4;
#if SIMD_TRACKING_HAS_VECTOR_EXT
    for (int y = 0; y < dstH; ++y) {
        const uint8_t* base = src + (y * 4) * srcStride;
        uint8_t* out = dst + y * dstStride;
        int x = 0;
        // Process 4 output pixels (16 input bytes per row x 4 rows) per iteration.
        for (; x + 4 <= dstW; x += 4) {
            const int sx = x * 4;
            i32x4 acc = {8, 8, 8, 8};
            for (int dy = 0; dy < 4; ++dy) {
                const u8x16 row = detail::loadUnaligned<u8x16>(base + dy * srcStride + sx);
                const i32x4 grp = {
                    row[0] + row[1] + row[2] + row[3],
                    row[4] + row[5] + row[6] + row[7],
                    row[8] + row[9] + row[10] + row[11],
                    row[12] + row[13] + row[14] + row[15]
                };
                acc += grp;
            }
            const i32x4 avg = acc >> 4;
            out[x + 0] = static_cast<uint8_t>(avg[0]);
            out[x + 1] = static_cast<uint8_t>(avg[1]);
            out[x + 2] = static_cast<uint8_t>(avg[2]);
            out[x + 3] = static_cast<uint8_t>(avg[3]);
        }
        for (; x < dstW; ++x) {
            const int sx = x * 4;
            uint32_t sum = 0;
            for (int dy = 0; dy < 4; ++dy) {
                const uint8_t* row = base + dy * srcStride + sx;
                sum += static_cast<uint32_t>(row[0]) + row[1] + row[2] + row[3];
            }
            out[x] = static_cast<uint8_t>((sum + 8u) >> 4);
        }
    }
#else
    scalar::downsample4xAverage(src, srcW, srcH, srcStride, dst, dstStride);
#endif
}

// Fast RGBA8888 -> compact grayscale using 128-bit vector lane arithmetic when factor == 1,
// or strided box-free subsampling when factor > 1 (single cache-line sweep).
inline void rgbaToGrayscaleDownsampled(const uint8_t* rgba, int srcW, int srcH, int srcStrideBytes,
                                       int factor, uint8_t* dst, int dstW, int dstH, int dstStride) {
#if SIMD_TRACKING_HAS_VECTOR_EXT
    const int safeFactor = std::max(1, factor);
    const i32x4 cR = {77, 77, 77, 77};
    const i32x4 cG = {150, 150, 150, 150};
    const i32x4 cB = {29, 29, 29, 29};
    const i32x4 bias = {128, 128, 128, 128};
    for (int y = 0; y < dstH; ++y) {
        const int sy = std::min(srcH - 1, y * safeFactor);
        const uint8_t* row = rgba + sy * srcStrideBytes;
        uint8_t* out = dst + y * dstStride;
        int x = 0;
        if (safeFactor == 1) {
            for (; x + 4 <= dstW && x + 4 <= srcW; x += 4) {
                const u8x16 px = detail::loadUnaligned<u8x16>(row + x * 4);
                const i32x4 r = {px[0], px[4], px[8], px[12]};
                const i32x4 g = {px[1], px[5], px[9], px[13]};
                const i32x4 b = {px[2], px[6], px[10], px[14]};
                const i32x4 luma = (r * cR + g * cG + b * cB + bias) >> 8;
                out[x + 0] = static_cast<uint8_t>(luma[0]);
                out[x + 1] = static_cast<uint8_t>(luma[1]);
                out[x + 2] = static_cast<uint8_t>(luma[2]);
                out[x + 3] = static_cast<uint8_t>(luma[3]);
            }
        } else {
            for (; x + 4 <= dstW && (x + 3) * safeFactor < srcW; x += 4) {
                const uint8_t* p0 = row + (x + 0) * safeFactor * 4;
                const uint8_t* p1 = row + (x + 1) * safeFactor * 4;
                const uint8_t* p2 = row + (x + 2) * safeFactor * 4;
                const uint8_t* p3 = row + (x + 3) * safeFactor * 4;
                const i32x4 r = {p0[0], p1[0], p2[0], p3[0]};
                const i32x4 g = {p0[1], p1[1], p2[1], p3[1]};
                const i32x4 b = {p0[2], p1[2], p2[2], p3[2]};
                const i32x4 luma = (r * cR + g * cG + b * cB + bias) >> 8;
                out[x + 0] = static_cast<uint8_t>(luma[0]);
                out[x + 1] = static_cast<uint8_t>(luma[1]);
                out[x + 2] = static_cast<uint8_t>(luma[2]);
                out[x + 3] = static_cast<uint8_t>(luma[3]);
            }
        }
        for (; x < dstW; ++x) {
            const int sx = std::min(srcW - 1, x * safeFactor) * 4;
            const uint32_t luma =
                (77u * row[sx + 0] + 150u * row[sx + 1] + 29u * row[sx + 2] + 128u) >> 8;
            out[x] = static_cast<uint8_t>(luma);
        }
    }
#else
    scalar::rgbaToGrayscaleDownsampled(rgba, srcW, srcH, srcStrideBytes, factor, dst, dstW, dstH, dstStride);
#endif
}

inline void normalizePatchInPlace(float* values, int numVals) {
    const float mean = computeMean(values, numVals);
    const float stdDev = computeStdDev(values, numVals, mean);
    const float invStd = (stdDev > 1e-4f) ? (1.0f / stdDev) : 0.0f;
#if SIMD_TRACKING_HAS_VECTOR_EXT
    const f32x4 meanVec = {mean, mean, mean, mean};
    const f32x4 invVec = {invStd, invStd, invStd, invStd};
    int i = 0;
    for (; i + 4 <= numVals; i += 4) {
        const f32x4 v = detail::loadUnaligned<f32x4>(values + i);
        detail::storeUnaligned(values + i, (v - meanVec) * invVec);
    }
    for (; i < numVals; ++i) {
        values[i] = (values[i] - mean) * invStd;
    }
#else
    for (int i = 0; i < numVals; ++i) {
        values[i] = (values[i] - mean) * invStd;
    }
#endif
}

}  // namespace vec

}  // namespace simd_tracking
