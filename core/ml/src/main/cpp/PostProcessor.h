#pragma once

#include "VulkanOverlayState.h"

#include <cstddef>
#include <vector>

namespace vulkan_vision {

struct FloatTensorView {
    const float* data = nullptr;
    size_t size = 0;
    size_t rows = 0;
    size_t cols = 0;
};

class PostProcessor {
public:
    // Decodes SCRFD-500M-KPS / 2.5G-KPS TFLite multi-stride outputs (strides 8, 16, 32, 2 anchors/cell).
    // Maps output tensors dynamically by element count so onnx2tf output ordering cannot break decoding.
    static std::vector<DetectionResult> decodeScrfdTflite(
        const std::vector<FloatTensorView>& outputs,
        int inputWidth,
        int inputHeight,
        float imgWidth,
        float imgHeight,
        float scoreThreshold = 0.50f,
        float nmsThreshold = 0.40f);

    static std::vector<DetectionResult> decodeMobileNetSsd(
        const float* locations, size_t locSize,
        const float* classes, size_t classSize,
        const float* scores, size_t scoreSize,
        const float* numDetections, size_t numDetSize,
        float imgWidth, float imgHeight,
        float scoreThreshold = 0.50f);

    // Packs DetectionResult into 19 floats per detection:
    // [left, top, right, bottom, confidence, labelIndex, landmarkCount, x0, y0, ..., x5, y5]
    static std::vector<float> packDetections(const std::vector<DetectionResult>& dets);
};

}  // namespace vulkan_vision
