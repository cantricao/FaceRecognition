#include "PostProcessor.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace vulkan_vision {

namespace {

constexpr std::array<int, 3> kScrfdStrides = {8, 16, 32};
constexpr int kScrfdNumAnchors = 2;
constexpr int kScrfdNumKeypoints = 5;

float overlapSimilarity(const DetectionResult& a, const DetectionResult& b) {
    const float ix0 = std::max(a.left, b.left);
    const float iy0 = std::max(a.top, b.top);
    const float ix1 = std::min(a.right, b.right);
    const float iy1 = std::min(a.bottom, b.bottom);
    if (ix1 <= ix0 || iy1 <= iy0) {
        return 0.0f;
    }
    const float inter = (ix1 - ix0) * (iy1 - iy0);
    const float areaA = std::max(0.0f, a.right - a.left) * std::max(0.0f, a.bottom - a.top);
    const float areaB = std::max(0.0f, b.right - b.left) * std::max(0.0f, b.bottom - b.top);
    const float uni = areaA + areaB - inter;
    return uni > 0.0f ? (inter / uni) : 0.0f;
}

std::vector<DetectionResult> greedyNms(
    const std::vector<DetectionResult>& detections, float nmsThreshold) {
    std::vector<int> indices(detections.size());
    for (size_t i = 0; i < detections.size(); ++i) {
        indices[i] = static_cast<int>(i);
    }
    std::sort(indices.begin(), indices.end(), [&](int a, int b) {
        return detections[a].confidence > detections[b].confidence;
    });

    std::vector<DetectionResult> kept;
    kept.reserve(std::min<size_t>(detections.size(), 32));
    for (int idx : indices) {
        const auto& candidate = detections[idx];
        bool suppressed = false;
        for (const auto& existing : kept) {
            if (overlapSimilarity(candidate, existing) > nmsThreshold) {
                suppressed = true;
                break;
            }
        }
        if (!suppressed) {
            kept.push_back(candidate);
        }
    }
    return kept;
}

}  // namespace

std::vector<DetectionResult> PostProcessor::decodeScrfdTflite(
    const std::vector<FloatTensorView>& outputs,
    int inputWidth,
    int inputHeight,
    float imgWidth,
    float imgHeight,
    float scoreThreshold,
    float nmsThreshold) {
    if (outputs.size() < 9 || inputWidth <= 0 || inputHeight <= 0 ||
        imgWidth <= 0.0f || imgHeight <= 0.0f) {
        return {};
    }

    const float scaleX = imgWidth / static_cast<float>(inputWidth);
    const float scaleY = imgHeight / static_cast<float>(inputHeight);

    std::vector<DetectionResult> raw;
    for (int stride : kScrfdStrides) {
        const int gridW = inputWidth / stride;
        const int gridH = inputHeight / stride;
        if (gridW <= 0 || gridH <= 0) {
            continue;
        }
        const size_t rows = static_cast<size_t>(gridW) * static_cast<size_t>(gridH) *
                            static_cast<size_t>(kScrfdNumAnchors);

        const float* scores = nullptr;
        const float* bboxes = nullptr;
        const float* kps = nullptr;
        for (const auto& t : outputs) {
            if (!t.data) continue;
            if (t.rows == rows && t.cols == 1 && !scores) {
                scores = t.data;
            } else if (t.rows == rows && t.cols == 4 && !bboxes) {
                bboxes = t.data;
            } else if (t.rows == rows && t.cols == 10 && !kps) {
                kps = t.data;
            }
        }
        if (!scores || !bboxes) {
            continue;
        }

        const float fStride = static_cast<float>(stride);
        size_t idx = 0;
        for (int gy = 0; gy < gridH; ++gy) {
            const float cy = static_cast<float>(gy) * fStride;
            for (int gx = 0; gx < gridW; ++gx) {
                const float cx = static_cast<float>(gx) * fStride;
                for (int a = 0; a < kScrfdNumAnchors; ++a, ++idx) {
                    const float score = scores[idx];
                    if (score < scoreThreshold) {
                        continue;
                    }
                    const float* b = bboxes + idx * 4;
                    DetectionResult det{};
                    det.left = (cx - b[0] * fStride) * scaleX;
                    det.top = (cy - b[1] * fStride) * scaleY;
                    det.right = (cx + b[2] * fStride) * scaleX;
                    det.bottom = (cy + b[3] * fStride) * scaleY;
                    det.confidence = score;
                    det.labelIndex = 0;
                    if (kps) {
                        const float* k = kps + idx * 10;
                        det.landmarkCount = kScrfdNumKeypoints;
                        for (int p = 0; p < kScrfdNumKeypoints; ++p) {
                            det.landmarks[p][0] = (cx + k[p * 2] * fStride) * scaleX;
                            det.landmarks[p][1] = (cy + k[p * 2 + 1] * fStride) * scaleY;
                        }
                    } else {
                        det.landmarkCount = 0;
                    }
                    raw.push_back(det);
                }
            }
        }
    }

    if (raw.empty()) {
        return {};
    }
    return greedyNms(raw, nmsThreshold);
}

std::vector<DetectionResult> PostProcessor::decodeMobileNetSsd(
    const float* locations, size_t locSize,
    const float* classes, size_t classSize,
    const float* scores, size_t scoreSize,
    const float* numDetections, size_t numDetSize,
    float imgWidth, float imgHeight, float scoreThreshold) {
    if (!locations || !classes || !scores || !numDetections || numDetSize == 0) {
        return {};
    }
    const int n = std::min({
        std::max(0, static_cast<int>(numDetections[0])),
        static_cast<int>(locSize / 4),
        static_cast<int>(classSize),
        static_cast<int>(scoreSize),
    });
    std::vector<DetectionResult> out;
    for (int i = 0; i < n; ++i) {
        const float conf = scores[i];
        if (conf < scoreThreshold) {
            continue;
        }
        DetectionResult det{};
        det.top = locations[4 * i + 0] * imgHeight;
        det.left = locations[4 * i + 1] * imgWidth;
        det.bottom = locations[4 * i + 2] * imgHeight;
        det.right = locations[4 * i + 3] * imgWidth;
        det.confidence = conf * 100.0f;
        det.labelIndex = static_cast<int32_t>(classes[i]);
        det.landmarkCount = 0;
        out.push_back(det);
    }
    return out;
}

std::vector<float> PostProcessor::packDetections(const std::vector<DetectionResult>& dets) {
    constexpr size_t kStride = 19;
    std::vector<float> packed;
    packed.reserve(dets.size() * kStride);
    for (const auto& d : dets) {
        packed.push_back(d.left);
        packed.push_back(d.top);
        packed.push_back(d.right);
        packed.push_back(d.bottom);
        packed.push_back(d.confidence);
        packed.push_back(static_cast<float>(d.labelIndex));
        packed.push_back(static_cast<float>(std::clamp(d.landmarkCount, 0, 6)));
        for (int k = 0; k < 6; ++k) {
            packed.push_back(d.landmarks[k][0]);
            packed.push_back(d.landmarks[k][1]);
        }
    }
    return packed;
}

}  // namespace vulkan_vision
