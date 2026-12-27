/*
 * Pyramidal Lucas-Kanade optical flow + NCC object tracker powered by
 * arch-generic C++20 SIMD vector extensions (SimdKernels.h).
 *
 * Modeled after TensorFlow's Android demo object_tracking
 * (pillarpond/face-recognizer-android, Apache-2.0 License) without arm_neon.h,
 * so the exact same implementation executes natively on arm64-v8a and x86_64.
 */

#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#endif

namespace simd_tracking {

struct Point2f {
    float x = 0.0f;
    float y = 0.0f;
};

struct TrackedFaceBox {
    int id = 0;
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
    float confidence = 0.0f;
    float correlation = 1.0f;
    int labelIndex = 0;
    int landmarkCount = 0;
    std::array<Point2f, 6> landmarks{};
};

struct SimdBenchmarkResult {
    float clangVectorMs = 0.0f;
    float autoVecScalarMs = 0.0f;
    float maxAbsDiff = 0.0f;
    int vectorExtensionEnabled = 0;
};

class CpuSimdObjectTracker {
public:
    static constexpr int kMaxPyramidLevels = 4;
    static constexpr int kFlowIntegrationWindowSize = 3;  // 7x7 patch
    static constexpr int kFlowPatchSize = 2 * kFlowIntegrationWindowSize + 1;
    static constexpr int kFlowArraySize = kFlowPatchSize * kFlowPatchSize;  // 49
    static constexpr int kNumIterations = 3;
    static constexpr int kThumbnailSize = 11;  // 11x11 NCC validation patch
    static constexpr int kThumbnailArea = kThumbnailSize * kThumbnailSize;  // 121
    static constexpr float kTrackingAbortThreshold = 0.03f;
    static constexpr float kMaxForwardBackwardError = 1.5f;
    static constexpr float kMinCorrelationForTracking = 0.40f;
    static constexpr float kMinDeterminant = 1e-4f;
    static constexpr int kMaxTrackingWidth = 320;
    static constexpr int kKeypointGridPerAxis = 4;  // 4x4 keypoints per face box

    CpuSimdObjectTracker() = default;

    void reset();

    void setDetections(const std::vector<TrackedFaceBox>& boxes,
                       const uint8_t* luma, int width, int height, int stride,
                       int64_t timestampNs);

    std::vector<TrackedFaceBox> trackFrame(const uint8_t* luma, int width, int height, int stride,
                                           int64_t timestampNs);

#ifdef __ANDROID__
    void setDetectionsFromRgbaAhwb(const std::vector<TrackedFaceBox>& boxes,
                                   AHardwareBuffer* rgbaAhwb, int64_t timestampNs);

    std::vector<TrackedFaceBox> trackFromRgbaAhwb(AHardwareBuffer* rgbaAhwb, int64_t timestampNs);
#endif

    static SimdBenchmarkResult runSimdBenchmark(int iterations = 200);

private:
    struct GrayImage {
        int width = 0;
        int height = 0;
        std::vector<uint8_t> data;

        uint8_t at(int x, int y) const { return data[static_cast<size_t>(y * width + x)]; }
        float sampleBilinear(float x, float y) const;
    };

    struct GradImage {
        int width = 0;
        int height = 0;
        std::vector<float> gx;
        std::vector<float> gy;

        void sampleBilinear(float x, float y, float& outX, float& outY) const;
    };

    struct Pyramid {
        int levelCount = 0;
        std::array<GrayImage, kMaxPyramidLevels> levels{};
        std::array<GradImage, kMaxPyramidLevels> grads{};
    };

    struct InternalTrack {
        TrackedFaceBox box;
        std::array<float, kThumbnailArea> templateThumb{};
        std::vector<Point2f> keypoints;
        int consecutiveLowCorr = 0;
    };

    static void buildPyramid(const uint8_t* luma, int width, int height, int stride, Pyramid& out);
    static void computeGradients(const GrayImage& img, GradImage& grad);
    static void extractNormalizedThumbnail(const GrayImage& img,
                                           float left, float top, float right, float bottom,
                                           std::array<float, kThumbnailArea>& outThumb);
    static bool findFlowSingleLevel(const GrayImage& imgI, const GrayImage& imgJ,
                                    const GradImage& gradI,
                                    float px, float py,
                                    float& gx, float& gy);
    static bool findFlowPyramidal(const Pyramid& prev, const Pyramid& curr,
                                  float px, float py, float& outX, float& outY);
    static void seedKeypointsInPyramid(InternalTrack& track, int imgW, int imgH, float invFactor);
    static float median(std::vector<float>& vals);

    void updateTrackListLocked(const std::vector<TrackedFaceBox>& boxes, int srcW, int srcH,
                               int scaleFactor);
    std::vector<TrackedFaceBox> trackPyramidLocked(int srcW, int srcH, int factor,
                                                   int64_t timestampNs);

#ifdef __ANDROID__
    bool convertAhwbToCompactLuma(AHardwareBuffer* rgbaAhwb, int& outSrcW, int& outSrcH,
                                  int& outDstW, int& outDstH, int& outFactor);
#endif

    mutable std::mutex mutex_;
    Pyramid prevPyramid_{};
    Pyramid currPyramid_{};
    bool hasPrevFrame_ = false;
    int lastSrcWidth_ = 0;
    int lastSrcHeight_ = 0;
    int lastScaleFactor_ = 1;
    int64_t lastTimestampNs_ = 0;
    std::vector<InternalTrack> tracks_;
    std::vector<uint8_t> compactLumaScratch_;
};

}  // namespace simd_tracking
