#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

namespace vulkan_vision {

constexpr uint32_t kMaxOverlayBoxes = 32;
constexpr uint32_t kMaxLandmarksPerBox = 10;

// Mirrors std430 layout in camera_effect_tonemap_overlay.comp
struct alignas(16) GpuDetection {
    float rectNorm[4];                    // left, top, right, bottom in [0, 1]
    float color[4];                       // r, g, b, a in [0, 1]
    float params[4];                      // confidence [0..1], strokeWidthPx, cornerRadiusPx, landmarkCount
    float landmarks[kMaxLandmarksPerBox][2]; // normalized [0, 1]
};

struct alignas(16) OverlaySsboData {
    uint32_t count = 0;
    uint32_t pad0 = 0;
    uint32_t pad1 = 0;
    uint32_t pad2 = 0;
    GpuDetection boxes[kMaxOverlayBoxes]{};
};

struct DetectionResult {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
    float confidence = 0.0f;
    int32_t labelIndex = 0;
    int32_t landmarkCount = 0;
    float landmarks[6][2]{};
};

class VulkanOverlayState {
public:
    static VulkanOverlayState& instance();

    void updateBoxes(const std::vector<GpuDetection>& boxes);
    void updateFromDetections(const std::vector<DetectionResult>& detections, float imgW, float imgH);
    OverlaySsboData snapshot() const;

private:
    mutable std::mutex mutex_;
    OverlaySsboData data_{};
};

}  // namespace vulkan_vision
