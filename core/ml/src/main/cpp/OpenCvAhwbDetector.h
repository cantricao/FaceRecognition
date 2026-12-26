#pragma once

#include "VulkanOverlayState.h"

#include <android/hardware_buffer.h>
#include <opencv2/objdetect.hpp>

#include <mutex>
#include <string>
#include <vector>

namespace vulkan_vision {

class OpenCvAhwbDetector {
public:
    OpenCvAhwbDetector() = default;
    ~OpenCvAhwbDetector() = default;

    bool init(const std::string& onnxModelPath, float scoreThreshold = 0.7f, float nmsThreshold = 0.3f);
    std::vector<DetectionResult> detectFromAhwb(AHardwareBuffer* rgbaAhwb);
    void close();

private:
    std::mutex mutex_;
    cv::Ptr<cv::FaceDetectorYN> detector_;
    int inputW_ = 320;
    int inputH_ = 320;
};

}  // namespace vulkan_vision
