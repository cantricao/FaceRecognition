#include "OpenCvAhwbDetector.h"
#include "Log.h"

#include <opencv2/core.hpp>
#include <opencv2/dnn.hpp>
#include <opencv2/imgproc.hpp>

namespace vulkan_vision {

bool OpenCvAhwbDetector::init(
    const std::string& onnxModelPath, float scoreThreshold, float nmsThreshold) {
    std::lock_guard<std::mutex> lock(mutex_);
    try {
        detector_ = cv::FaceDetectorYN::create(
            onnxModelPath, "", cv::Size(inputW_, inputH_),
            scoreThreshold, nmsThreshold, 5000,
            cv::dnn::DNN_BACKEND_OPENCV, cv::dnn::DNN_TARGET_CPU);
        VV_LOGI("OpenCvAhwbDetector initialized from %s", onnxModelPath.c_str());
        return !detector_.empty();
    } catch (const cv::Exception& ex) {
        VV_LOGE("OpenCvAhwbDetector init error: %s", ex.what());
        detector_.release();
        return false;
    }
}

std::vector<DetectionResult> OpenCvAhwbDetector::detectFromAhwb(AHardwareBuffer* rgbaAhwb) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (detector_.empty() || !rgbaAhwb) {
        return {};
    }

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(rgbaAhwb, &desc);
    if (desc.width == 0 || desc.height == 0 ||
        desc.format != AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM) {
        return {};
    }

    void* ptr = nullptr;
    if (AHardwareBuffer_lock(rgbaAhwb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &ptr) != 0 ||
        !ptr) {
        VV_LOGW("OpenCvAhwbDetector failed to lock AHardwareBuffer");
        return {};
    }

    std::vector<DetectionResult> out;
    try {
        // Zero-copy strided wrap around AHardwareBuffer memory (no Utils.bitmapToMat copy)
        cv::Mat rgba(static_cast<int>(desc.height), static_cast<int>(desc.width),
                     CV_8UC4, ptr, static_cast<size_t>(desc.stride) * 4u);
        cv::Mat resized;
        cv::resize(rgba, resized, cv::Size(inputW_, inputH_));
        cv::Mat bgr;
        cv::cvtColor(resized, bgr, cv::COLOR_RGBA2BGR);

        cv::Mat faces;
        detector_->detect(bgr, faces);

        const float sx = static_cast<float>(desc.width) / static_cast<float>(inputW_);
        const float sy = static_cast<float>(desc.height) / static_cast<float>(inputH_);
        for (int i = 0; i < faces.rows; ++i) {
            DetectionResult d{};
            const float x = faces.at<float>(i, 0);
            const float y = faces.at<float>(i, 1);
            const float w = faces.at<float>(i, 2);
            const float h = faces.at<float>(i, 3);
            d.left = x * sx;
            d.top = y * sy;
            d.right = (x + w) * sx;
            d.bottom = (y + h) * sy;
            d.confidence = faces.at<float>(i, 14);
            d.labelIndex = 0;
            d.landmarkCount = 5;
            for (int k = 0; k < 5; ++k) {
                d.landmarks[k][0] = faces.at<float>(i, 4 + 2 * k) * sx;
                d.landmarks[k][1] = faces.at<float>(i, 4 + 2 * k + 1) * sy;
            }
            out.push_back(d);
        }
    } catch (const cv::Exception& ex) {
        VV_LOGE("OpenCvAhwbDetector detect error: %s", ex.what());
    }

    AHardwareBuffer_unlock(rgbaAhwb, nullptr);
    return out;
}

void OpenCvAhwbDetector::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    detector_.release();
}

}  // namespace vulkan_vision
