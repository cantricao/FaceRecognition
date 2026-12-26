#include "VulkanOverlayState.h"

#include <algorithm>
#include <cstring>

namespace vulkan_vision {

namespace {
constexpr float kPalette[8][4] = {
    {0.18f, 0.56f, 1.00f, 0.95f}, // blue
    {0.20f, 0.85f, 0.45f, 0.95f}, // green
    {1.00f, 0.65f, 0.15f, 0.95f}, // amber
    {0.95f, 0.28f, 0.36f, 0.95f}, // coral
    {0.15f, 0.85f, 0.92f, 0.95f}, // cyan
    {0.82f, 0.40f, 0.98f, 0.95f}, // violet
    {0.98f, 0.92f, 0.25f, 0.95f}, // yellow
    {0.95f, 0.95f, 0.95f, 0.95f}, // white
};
}  // namespace

VulkanOverlayState& VulkanOverlayState::instance() {
    static VulkanOverlayState state;
    return state;
}

void VulkanOverlayState::updateBoxes(const std::vector<GpuDetection>& boxes) {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t count = static_cast<uint32_t>(std::min<size_t>(boxes.size(), kMaxOverlayBoxes));
    data_.count = count;
    data_.pad0 = data_.pad1 = data_.pad2 = 0;
    for (uint32_t i = 0; i < count; ++i) {
        data_.boxes[i] = boxes[i];
    }
}

void VulkanOverlayState::updateFromDetections(
    const std::vector<DetectionResult>& detections, float imgW, float imgH) {
    if (imgW <= 0.0f || imgH <= 0.0f) {
        return;
    }
    std::vector<GpuDetection> gpuBoxes;
    const size_t n = std::min<size_t>(detections.size(), kMaxOverlayBoxes);
    gpuBoxes.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const auto& d = detections[i];
        GpuDetection g{};
        g.rectNorm[0] = std::clamp(d.left / imgW, 0.0f, 1.0f);
        g.rectNorm[1] = std::clamp(d.top / imgH, 0.0f, 1.0f);
        g.rectNorm[2] = std::clamp(d.right / imgW, 0.0f, 1.0f);
        g.rectNorm[3] = std::clamp(d.bottom / imgH, 0.0f, 1.0f);
        const float* c = kPalette[i % 8];
        std::memcpy(g.color, c, sizeof(g.color));
        const float conf = d.confidence > 1.0f ? (d.confidence / 100.0f) : d.confidence;
        const int lmCount = std::clamp(d.landmarkCount, 0, static_cast<int>(kMaxLandmarksPerBox));
        g.params[0] = std::clamp(conf, 0.0f, 1.0f);
        g.params[1] = 3.0f;
        g.params[2] = 14.0f;
        g.params[3] = static_cast<float>(lmCount);
        for (int l = 0; l < lmCount && l < 6; ++l) {
            g.landmarks[l][0] = std::clamp(d.landmarks[l][0] / imgW, 0.0f, 1.0f);
            g.landmarks[l][1] = std::clamp(d.landmarks[l][1] / imgH, 0.0f, 1.0f);
        }
        gpuBoxes.push_back(g);
    }
    updateBoxes(gpuBoxes);
}

OverlaySsboData VulkanOverlayState::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return data_;
}

}  // namespace vulkan_vision
