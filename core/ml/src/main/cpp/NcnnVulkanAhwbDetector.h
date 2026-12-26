#pragma once

#include "VulkanOverlayState.h"

#include <android/asset_manager.h>
#include <android/hardware_buffer.h>

#include <memory>
#include <vector>

namespace vulkan_vision {

class NcnnVulkanAhwbDetector {
public:
    NcnnVulkanAhwbDetector();
    ~NcnnVulkanAhwbDetector();

    bool loadFromAsset(AAssetManager* mgr, bool useVulkanGpu = true);
    void close();

    // Detects faces directly from an AHardwareBuffer using NCNN Vulkan AHB import (or locked CPU fallback).
    std::vector<DetectionResult> detectFromAhwb(
        AHardwareBuffer* rgbaAhwb,
        float probThreshold = 0.5f,
        float nmsThreshold = 0.45f);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace vulkan_vision
