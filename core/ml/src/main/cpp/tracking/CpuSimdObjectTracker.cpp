/*
 * Pyramidal Lucas-Kanade optical flow + NCC object tracker implementation.
 * Uses arch-generic 128-bit vector extensions (SimdKernels.h) instead of arm_neon.h.
 */

#include "CpuSimdObjectTracker.h"
#include "SimdKernels.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>

namespace simd_tracking {

namespace {

inline float clampFloat(float v, float lo, float hi) {
    return std::max(lo, std::min(v, hi));
}

inline bool invert2x2(const float G[4], float inv[4], float minDet) {
    const float det = G[0] * G[3] - G[1] * G[2];
    if (std::fabs(det) < minDet) {
        return false;
    }
    const float invDet = 1.0f / det;
    inv[0] = G[3] * invDet;
    inv[1] = -G[1] * invDet;
    inv[2] = -G[2] * invDet;
    inv[3] = G[0] * invDet;
    return true;
}

}  // namespace

float CpuSimdObjectTracker::GrayImage::sampleBilinear(float x, float y) const {
    if (width <= 0 || height <= 0) return 0.0f;
    const float cx = clampFloat(x, 0.0f, static_cast<float>(width - 1));
    const float cy = clampFloat(y, 0.0f, static_cast<float>(height - 1));
    const int x0 = static_cast<int>(cx);
    const int y0 = static_cast<int>(cy);
    const int x1 = std::min(x0 + 1, width - 1);
    const int y1 = std::min(y0 + 1, height - 1);
    const float fx = cx - static_cast<float>(x0);
    const float fy = cy - static_cast<float>(y0);

    const float v00 = static_cast<float>(data[static_cast<size_t>(y0 * width + x0)]);
    const float v10 = static_cast<float>(data[static_cast<size_t>(y0 * width + x1)]);
    const float v01 = static_cast<float>(data[static_cast<size_t>(y1 * width + x0)]);
    const float v11 = static_cast<float>(data[static_cast<size_t>(y1 * width + x1)]);

    const float top = v00 + (v10 - v00) * fx;
    const float bot = v01 + (v11 - v01) * fx;
    return top + (bot - top) * fy;
}

void CpuSimdObjectTracker::GradImage::sampleBilinear(float x, float y,
                                                     float& outX, float& outY) const {
    if (width <= 0 || height <= 0) {
        outX = 0.0f;
        outY = 0.0f;
        return;
    }
    const float cx = clampFloat(x, 0.0f, static_cast<float>(width - 1));
    const float cy = clampFloat(y, 0.0f, static_cast<float>(height - 1));
    const int x0 = static_cast<int>(cx);
    const int y0 = static_cast<int>(cy);
    const int x1 = std::min(x0 + 1, width - 1);
    const int y1 = std::min(y0 + 1, height - 1);
    const float fx = cx - static_cast<float>(x0);
    const float fy = cy - static_cast<float>(y0);

    const size_t i00 = static_cast<size_t>(y0 * width + x0);
    const size_t i10 = static_cast<size_t>(y0 * width + x1);
    const size_t i01 = static_cast<size_t>(y1 * width + x0);
    const size_t i11 = static_cast<size_t>(y1 * width + x1);

    const float gxTop = gx[i00] + (gx[i10] - gx[i00]) * fx;
    const float gxBot = gx[i01] + (gx[i11] - gx[i01]) * fx;
    outX = gxTop + (gxBot - gxTop) * fy;

    const float gyTop = gy[i00] + (gy[i10] - gy[i00]) * fx;
    const float gyBot = gy[i01] + (gy[i11] - gy[i01]) * fx;
    outY = gyTop + (gyBot - gyTop) * fy;
}

void CpuSimdObjectTracker::computeGradients(const GrayImage& img, GradImage& grad) {
    grad.width = img.width;
    grad.height = img.height;
    const size_t total = static_cast<size_t>(img.width * img.height);
    grad.gx.assign(total, 0.0f);
    grad.gy.assign(total, 0.0f);
    if (img.width < 3 || img.height < 3) return;

    for (int y = 1; y < img.height - 1; ++y) {
        const uint8_t* rowUp = img.data.data() + (y - 1) * img.width;
        const uint8_t* rowMid = img.data.data() + y * img.width;
        const uint8_t* rowDn = img.data.data() + (y + 1) * img.width;
        float* gxRow = grad.gx.data() + y * img.width;
        float* gyRow = grad.gy.data() + y * img.width;
        for (int x = 1; x < img.width - 1; ++x) {
            gxRow[x] = 0.5f * (static_cast<float>(rowMid[x + 1]) - static_cast<float>(rowMid[x - 1]));
            gyRow[x] = 0.5f * (static_cast<float>(rowDn[x]) - static_cast<float>(rowUp[x]));
        }
    }
}

void CpuSimdObjectTracker::buildPyramid(const uint8_t* luma, int width, int height, int stride,
                                        Pyramid& out) {
    if (!luma || width <= 0 || height <= 0 || stride < width) {
        out.levelCount = 0;
        return;
    }

    // Level 0 copy (contiguous stride == width)
    auto& lvl0 = out.levels[0];
    lvl0.width = width;
    lvl0.height = height;
    lvl0.data.resize(static_cast<size_t>(width * height));
    for (int y = 0; y < height; ++y) {
        std::memcpy(lvl0.data.data() + y * width, luma + y * stride, static_cast<size_t>(width));
    }
    computeGradients(lvl0, out.grads[0]);
    out.levelCount = 1;

    for (int level = 1; level < kMaxPyramidLevels; ++level) {
        const auto& prev = out.levels[level - 1];
        const int nextW = prev.width / 2;
        const int nextH = prev.height / 2;
        if (nextW < kFlowPatchSize + 2 || nextH < kFlowPatchSize + 2) {
            break;
        }
        auto& curr = out.levels[level];
        curr.width = nextW;
        curr.height = nextH;
        curr.data.resize(static_cast<size_t>(nextW * nextH));
        vec::downsample2xAverage(prev.data.data(), prev.width, prev.height, prev.width,
                                 curr.data.data(), nextW);
        computeGradients(curr, out.grads[level]);
        out.levelCount = level + 1;
    }
}

void CpuSimdObjectTracker::extractNormalizedThumbnail(
    const GrayImage& img, float left, float top, float right, float bottom,
    std::array<float, kThumbnailArea>& outThumb) {
    const float w = std::max(1.0f, right - left);
    const float h = std::max(1.0f, bottom - top);
    int idx = 0;
    for (int y = 0; y < kThumbnailSize; ++y) {
        const float sy = top + (static_cast<float>(y) + 0.5f) * (h / static_cast<float>(kThumbnailSize));
        for (int x = 0; x < kThumbnailSize; ++x) {
            const float sx = left + (static_cast<float>(x) + 0.5f) * (w / static_cast<float>(kThumbnailSize));
            outThumb[static_cast<size_t>(idx++)] = img.sampleBilinear(sx, sy);
        }
    }
    vec::normalizePatchInPlace(outThumb.data(), kThumbnailArea);
}

bool CpuSimdObjectTracker::findFlowSingleLevel(const GrayImage& imgI, const GrayImage& imgJ,
                                               const GradImage& gradI,
                                               float px, float py,
                                               float& gx, float& gy) {
    if (px < 0.0f || py < 0.0f ||
        px >= static_cast<float>(imgI.width - 1) || py >= static_cast<float>(imgI.height - 1)) {
        return false;
    }

    alignas(16) float valsI[kFlowArraySize];
    alignas(16) float valsIx[kFlowArraySize];
    alignas(16) float valsIy[kFlowArraySize];

    const float wFloat = static_cast<float>(kFlowIntegrationWindowSize);
    int idx = 0;
    for (int wy = 0; wy < kFlowPatchSize; ++wy) {
        const float sy = py - wFloat + static_cast<float>(wy);
        for (int wx = 0; wx < kFlowPatchSize; ++wx) {
            const float sx = px - wFloat + static_cast<float>(wx);
            valsI[idx] = imgI.sampleBilinear(sx, sy);
            gradI.sampleBilinear(sx, sy, valsIx[idx], valsIy[idx]);
            ++idx;
        }
    }

    float G[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    vec::calculateStructureTensorG(valsIx, valsIy, kFlowArraySize, G);
    float invG[4];
    if (!invert2x2(G, invG, kMinDeterminant)) {
        return false;
    }

    const float meanI = vec::computeMean(valsI, kFlowArraySize);
    const float stdDevI = vec::computeStdDev(valsI, kFlowArraySize, meanI);
    if (stdDevI < 1.0f) {
        return false;  // Flat textureless patch
    }

    alignas(16) float valsJ[kFlowArraySize];
    for (int iter = 0; iter < kNumIterations; ++iter) {
        const float dstX = px + gx;
        const float dstY = py + gy;
        if (dstX < 0.0f || dstY < 0.0f ||
            dstX >= static_cast<float>(imgJ.width - 1) || dstY >= static_cast<float>(imgJ.height - 1)) {
            return false;
        }

        int jIdx = 0;
        for (int wy = 0; wy < kFlowPatchSize; ++wy) {
            const float sy = dstY - wFloat + static_cast<float>(wy);
            for (int wx = 0; wx < kFlowPatchSize; ++wx) {
                const float sx = dstX - wFloat + static_cast<float>(wx);
                valsJ[jIdx++] = imgJ.sampleBilinear(sx, sy);
            }
        }

        const float meanJ = vec::computeMean(valsJ, kFlowArraySize);
        const float stdDevJ = vec::computeStdDev(valsJ, kFlowArraySize, meanJ);
        const float ratio = (stdDevJ > 1e-4f) ? (stdDevI / stdDevJ) : 1.0f;

        float bx = 0.0f;
        float by = 0.0f;
        for (int k = 0; k < kFlowArraySize; ++k) {
            const float dI = (valsI[k] - meanI) - (valsJ[k] - meanJ) * ratio;
            bx += dI * valsIx[k];
            by += dI * valsIy[k];
        }

        const float nx = invG[0] * bx + invG[1] * by;
        const float ny = invG[2] * bx + invG[3] * by;
        if (!std::isfinite(nx) || !std::isfinite(ny)) {
            return false;
        }
        gx += nx;
        gy += ny;

        if (nx * nx + ny * ny < kTrackingAbortThreshold * kTrackingAbortThreshold) {
            break;
        }
    }
    return true;
}

bool CpuSimdObjectTracker::findFlowPyramidal(const Pyramid& prev, const Pyramid& curr,
                                             float px, float py, float& outX, float& outY) {
    const int levels = std::min(prev.levelCount, curr.levelCount);
    if (levels <= 0) return false;

    float gx = 0.0f;
    float gy = 0.0f;
    for (int level = levels - 1; level >= 0; --level) {
        const float scale = static_cast<float>(1 << level);
        if (level < levels - 1) {
            gx *= 2.0f;
            gy *= 2.0f;
        }
        if (!findFlowSingleLevel(prev.levels[level], curr.levels[level], prev.grads[level],
                                 px / scale, py / scale, gx, gy)) {
            return false;
        }
    }

    const float fx = px + gx;
    const float fy = py + gy;

    // Forward-backward consistency check (matches tf_tracking kMaxForwardBackwardErrorAllowed spirit).
    float bx = -gx;
    float by = -gy;
    for (int level = std::min(1, levels - 1); level >= 0; --level) {
        const float scale = static_cast<float>(1 << level);
        if (!findFlowSingleLevel(curr.levels[level], prev.levels[level], curr.grads[level],
                                 fx / scale, fy / scale, bx, by)) {
            return false;
        }
        if (level > 0) {
            bx *= 2.0f;
            by *= 2.0f;
        }
    }
    const float errX = (fx + bx) - px;
    const float errY = (fy + by) - py;
    if (std::sqrt(errX * errX + errY * errY) > kMaxForwardBackwardError) {
        return false;
    }

    outX = fx;
    outY = fy;
    return true;
}

void CpuSimdObjectTracker::seedKeypointsInPyramid(InternalTrack& track, int imgW, int imgH,
                                                  float invFactor) {
    track.keypoints.clear();
    const float l = clampFloat(track.box.left * invFactor, 0.0f, static_cast<float>(imgW - 1));
    const float t = clampFloat(track.box.top * invFactor, 0.0f, static_cast<float>(imgH - 1));
    const float r = clampFloat(track.box.right * invFactor, 0.0f, static_cast<float>(imgW - 1));
    const float b = clampFloat(track.box.bottom * invFactor, 0.0f, static_cast<float>(imgH - 1));
    const float w = r - l;
    const float h = b - t;
    if (w < 4.0f || h < 4.0f) return;

    track.keypoints.reserve(kKeypointGridPerAxis * kKeypointGridPerAxis);
    for (int gy = 0; gy < kKeypointGridPerAxis; ++gy) {
        const float fy = (static_cast<float>(gy) + 0.5f) / static_cast<float>(kKeypointGridPerAxis);
        for (int gx = 0; gx < kKeypointGridPerAxis; ++gx) {
            const float fx = (static_cast<float>(gx) + 0.5f) / static_cast<float>(kKeypointGridPerAxis);
            track.keypoints.push_back(Point2f{
                clampFloat(l + w * (0.15f + 0.70f * fx), 1.0f, static_cast<float>(imgW - 2)),
                clampFloat(t + h * (0.15f + 0.70f * fy), 1.0f, static_cast<float>(imgH - 2))
            });
        }
    }
}

float CpuSimdObjectTracker::median(std::vector<float>& vals) {
    if (vals.empty()) return 0.0f;
    const size_t mid = vals.size() / 2;
    std::nth_element(vals.begin(), vals.begin() + static_cast<ptrdiff_t>(mid), vals.end());
    float m = vals[mid];
    if (vals.size() % 2 == 0) {
        const float lower = *std::max_element(vals.begin(), vals.begin() + static_cast<ptrdiff_t>(mid));
        m = 0.5f * (m + lower);
    }
    return m;
}

void CpuSimdObjectTracker::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    hasPrevFrame_ = false;
    tracks_.clear();
    prevPyramid_.levelCount = 0;
    currPyramid_.levelCount = 0;
    lastTimestampNs_ = 0;
}

void CpuSimdObjectTracker::updateTrackListLocked(const std::vector<TrackedFaceBox>& boxes,
                                                 int srcW, int srcH, int scaleFactor) {
    tracks_.clear();
    if (currPyramid_.levelCount == 0 || boxes.empty()) return;

    const float invFactor = 1.0f / static_cast<float>(std::max(1, scaleFactor));
    const auto& lvl0 = currPyramid_.levels[0];
    tracks_.reserve(boxes.size());
    for (size_t i = 0; i < boxes.size(); ++i) {
        InternalTrack tr{};
        tr.box = boxes[i];
        if (tr.box.id == 0) {
            tr.box.id = static_cast<int>(i + 1);
        }
        tr.box.correlation = 1.0f;
        extractNormalizedThumbnail(lvl0,
                                   tr.box.left * invFactor, tr.box.top * invFactor,
                                   tr.box.right * invFactor, tr.box.bottom * invFactor,
                                   tr.templateThumb);
        seedKeypointsInPyramid(tr, lvl0.width, lvl0.height, invFactor);
        tracks_.push_back(std::move(tr));
    }
    lastSrcWidth_ = srcW;
    lastSrcHeight_ = srcH;
    lastScaleFactor_ = std::max(1, scaleFactor);
}

void CpuSimdObjectTracker::setDetections(const std::vector<TrackedFaceBox>& boxes,
                                         const uint8_t* luma, int width, int height, int stride,
                                         int64_t timestampNs) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!luma || width <= 0 || height <= 0 || stride < width) {
        tracks_.clear();
        hasPrevFrame_ = false;
        return;
    }

    int factor = 1;
    const uint8_t* pyrSrc = luma;
    int pyrW = width;
    int pyrH = height;
    int pyrStride = stride;

    if (width > kMaxTrackingWidth) {
        factor = std::max(2, (width + kMaxTrackingWidth - 1) / kMaxTrackingWidth);
        pyrW = width / factor;
        pyrH = height / factor;
        compactLumaScratch_.resize(static_cast<size_t>(pyrW * pyrH));
        if (factor == 2) {
            vec::downsample2xAverage(luma, width, height, stride, compactLumaScratch_.data(), pyrW);
        } else if (factor == 4) {
            vec::downsample4xAverage(luma, width, height, stride, compactLumaScratch_.data(), pyrW);
        } else {
            for (int y = 0; y < pyrH; ++y) {
                const uint8_t* row = luma + (y * factor) * stride;
                uint8_t* out = compactLumaScratch_.data() + y * pyrW;
                for (int x = 0; x < pyrW; ++x) {
                    out[x] = row[x * factor];
                }
            }
        }
        pyrSrc = compactLumaScratch_.data();
        pyrStride = pyrW;
    }

    buildPyramid(pyrSrc, pyrW, pyrH, pyrStride, currPyramid_);
    updateTrackListLocked(boxes, width, height, factor);
    std::swap(prevPyramid_, currPyramid_);
    hasPrevFrame_ = (prevPyramid_.levelCount > 0);
    lastTimestampNs_ = timestampNs;
}

std::vector<TrackedFaceBox> CpuSimdObjectTracker::trackFrame(
    const uint8_t* luma, int width, int height, int stride, int64_t timestampNs) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!hasPrevFrame_ || tracks_.empty() || !luma || width <= 0 || height <= 0 || stride < width) {
        return {};
    }

    const int factor = lastScaleFactor_;
    const uint8_t* pyrSrc = luma;
    int pyrW = width;
    int pyrH = height;
    int pyrStride = stride;

    if (factor > 1) {
        pyrW = width / factor;
        pyrH = height / factor;
        compactLumaScratch_.resize(static_cast<size_t>(pyrW * pyrH));
        if (factor == 2) {
            vec::downsample2xAverage(luma, width, height, stride, compactLumaScratch_.data(), pyrW);
        } else if (factor == 4) {
            vec::downsample4xAverage(luma, width, height, stride, compactLumaScratch_.data(), pyrW);
        } else {
            for (int y = 0; y < pyrH; ++y) {
                const uint8_t* row = luma + (y * factor) * stride;
                uint8_t* out = compactLumaScratch_.data() + y * pyrW;
                for (int x = 0; x < pyrW; ++x) {
                    out[x] = row[x * factor];
                }
            }
        }
        pyrSrc = compactLumaScratch_.data();
        pyrStride = pyrW;
    }

    if (pyrW != prevPyramid_.levels[0].width || pyrH != prevPyramid_.levels[0].height) {
        tracks_.clear();
        hasPrevFrame_ = false;
        return {};
    }

    buildPyramid(pyrSrc, pyrW, pyrH, pyrStride, currPyramid_);
    return trackPyramidLocked(width, height, factor, timestampNs);
}

std::vector<TrackedFaceBox> CpuSimdObjectTracker::trackPyramidLocked(
    int srcW, int srcH, int factor, int64_t timestampNs) {
    if (currPyramid_.levelCount == 0) {
        return {};
    }

    const float scaleF = static_cast<float>(factor);
    const float invFactor = 1.0f / scaleF;
    const auto& currLvl0 = currPyramid_.levels[0];

    std::vector<TrackedFaceBox> outputs;
    std::vector<InternalTrack> survivors;
    outputs.reserve(tracks_.size());
    survivors.reserve(tracks_.size());

    for (auto& tr : tracks_) {
        std::vector<float> dxs;
        std::vector<float> dys;
        std::vector<Point2f> nextPts;
        std::vector<Point2f> prevPts;
        dxs.reserve(tr.keypoints.size());
        dys.reserve(tr.keypoints.size());
        nextPts.reserve(tr.keypoints.size());
        prevPts.reserve(tr.keypoints.size());

        for (const auto& pt : tr.keypoints) {
            float nx = 0.0f;
            float ny = 0.0f;
            if (findFlowPyramidal(prevPyramid_, currPyramid_, pt.x, pt.y, nx, ny)) {
                prevPts.push_back(pt);
                nextPts.push_back(Point2f{nx, ny});
                dxs.push_back(nx - pt.x);
                dys.push_back(ny - pt.y);
            }
        }

        if (dxs.size() < 3) {
            tr.box.correlation = 0.0f;
            continue;  // Lost track; caller triggers fresh detector pass
        }

        const float medDx = median(dxs);
        const float medDy = median(dys);

        float scaleRatio = 1.0f;
        std::vector<float> ratios;
        ratios.reserve(prevPts.size());
        float cx0 = 0.0f, cy0 = 0.0f, cx1 = 0.0f, cy1 = 0.0f;
        for (size_t i = 0; i < prevPts.size(); ++i) {
            cx0 += prevPts[i].x;
            cy0 += prevPts[i].y;
            cx1 += nextPts[i].x;
            cy1 += nextPts[i].y;
        }
        const float invN = 1.0f / static_cast<float>(prevPts.size());
        cx0 *= invN; cy0 *= invN; cx1 *= invN; cy1 *= invN;
        for (size_t i = 0; i < prevPts.size(); ++i) {
            const float d0 = std::hypot(prevPts[i].x - cx0, prevPts[i].y - cy0);
            const float d1 = std::hypot(nextPts[i].x - cx1, nextPts[i].y - cy1);
            if (d0 > 2.0f && d1 > 1.0f) {
                ratios.push_back(clampFloat(d1 / d0, 0.80f, 1.25f));
            }
        }
        if (ratios.size() >= 3) {
            scaleRatio = median(ratios);
        }

        const float oldW = tr.box.right - tr.box.left;
        const float oldH = tr.box.bottom - tr.box.top;
        const float oldCx = 0.5f * (tr.box.left + tr.box.right) + medDx * scaleF;
        const float oldCy = 0.5f * (tr.box.top + tr.box.bottom) + medDy * scaleF;
        const float newHalfW = 0.5f * oldW * scaleRatio;
        const float newHalfH = 0.5f * oldH * scaleRatio;

        tr.box.left = clampFloat(oldCx - newHalfW, 0.0f, static_cast<float>(srcW - 1));
        tr.box.top = clampFloat(oldCy - newHalfH, 0.0f, static_cast<float>(srcH - 1));
        tr.box.right = clampFloat(oldCx + newHalfW, tr.box.left + 1.0f, static_cast<float>(srcW));
        tr.box.bottom = clampFloat(oldCy + newHalfH, tr.box.top + 1.0f, static_cast<float>(srcH));

        for (int k = 0; k < tr.box.landmarkCount && k < 6; ++k) {
            tr.box.landmarks[k].x = clampFloat(
                tr.box.landmarks[k].x + medDx * scaleF, 0.0f, static_cast<float>(srcW));
            tr.box.landmarks[k].y = clampFloat(
                tr.box.landmarks[k].y + medDy * scaleF, 0.0f, static_cast<float>(srcH));
        }

        std::array<float, kThumbnailArea> currThumb{};
        extractNormalizedThumbnail(currLvl0,
                                   tr.box.left * invFactor, tr.box.top * invFactor,
                                   tr.box.right * invFactor, tr.box.bottom * invFactor,
                                   currThumb);
        const float corr = clampFloat(
            vec::computeCrossCorrelation(tr.templateThumb.data(), currThumb.data(), kThumbnailArea),
            -1.0f, 1.0f);
        tr.box.correlation = corr;

        if (corr < kMinCorrelationForTracking) {
            ++tr.consecutiveLowCorr;
            continue;
        }
        tr.consecutiveLowCorr = 0;
        seedKeypointsInPyramid(tr, currLvl0.width, currLvl0.height, invFactor);
        outputs.push_back(tr.box);
        survivors.push_back(std::move(tr));
    }

    tracks_ = std::move(survivors);
    std::swap(prevPyramid_, currPyramid_);
    lastTimestampNs_ = timestampNs;
    return outputs;
}

#ifdef __ANDROID__
bool CpuSimdObjectTracker::convertAhwbToCompactLuma(AHardwareBuffer* rgbaAhwb,
                                                    int& outSrcW, int& outSrcH,
                                                    int& outDstW, int& outDstH,
                                                    int& outFactor) {
    if (!rgbaAhwb) return false;
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(rgbaAhwb, &desc);
    if (desc.width == 0 || desc.height == 0) return false;

    void* ptr = nullptr;
    if (AHardwareBuffer_lock(rgbaAhwb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &ptr) != 0 ||
        !ptr) {
        return false;
    }

    outSrcW = static_cast<int>(desc.width);
    outSrcH = static_cast<int>(desc.height);
    outFactor = (outSrcW > kMaxTrackingWidth)
        ? std::max(2, (outSrcW + kMaxTrackingWidth - 1) / kMaxTrackingWidth)
        : 1;
    outDstW = std::max(1, outSrcW / outFactor);
    outDstH = std::max(1, outSrcH / outFactor);
    compactLumaScratch_.resize(static_cast<size_t>(outDstW * outDstH));

    vec::rgbaToGrayscaleDownsampled(
        static_cast<const uint8_t*>(ptr),
        outSrcW, outSrcH, static_cast<int>(desc.stride * 4),
        outFactor, compactLumaScratch_.data(), outDstW, outDstH, outDstW);

    AHardwareBuffer_unlock(rgbaAhwb, nullptr);
    return true;
}

void CpuSimdObjectTracker::setDetectionsFromRgbaAhwb(const std::vector<TrackedFaceBox>& boxes,
                                                     AHardwareBuffer* rgbaAhwb,
                                                     int64_t timestampNs) {
    std::lock_guard<std::mutex> lock(mutex_);
    int srcW = 0, srcH = 0, dstW = 0, dstH = 0, factor = 1;
    if (!convertAhwbToCompactLuma(rgbaAhwb, srcW, srcH, dstW, dstH, factor)) {
        tracks_.clear();
        hasPrevFrame_ = false;
        return;
    }
    buildPyramid(compactLumaScratch_.data(), dstW, dstH, dstW, currPyramid_);
    updateTrackListLocked(boxes, srcW, srcH, factor);
    std::swap(prevPyramid_, currPyramid_);
    hasPrevFrame_ = (prevPyramid_.levelCount > 0);
    lastTimestampNs_ = timestampNs;
}

std::vector<TrackedFaceBox> CpuSimdObjectTracker::trackFromRgbaAhwb(
    AHardwareBuffer* rgbaAhwb, int64_t timestampNs) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!hasPrevFrame_ || tracks_.empty() || !rgbaAhwb) {
        return {};
    }
    int srcW = 0, srcH = 0, dstW = 0, dstH = 0, factor = 1;
    if (!convertAhwbToCompactLuma(rgbaAhwb, srcW, srcH, dstW, dstH, factor)) {
        return {};
    }
    if (dstW != prevPyramid_.levels[0].width || dstH != prevPyramid_.levels[0].height ||
        factor != lastScaleFactor_) {
        tracks_.clear();
        hasPrevFrame_ = false;
        return {};
    }
    buildPyramid(compactLumaScratch_.data(), dstW, dstH, dstW, currPyramid_);
    return trackPyramidLocked(srcW, srcH, factor, timestampNs);
}
#endif

SimdBenchmarkResult CpuSimdObjectTracker::runSimdBenchmark(int iterations) {
    constexpr int kLen = 1024;
    alignas(16) std::array<float, kLen> a{};
    alignas(16) std::array<float, kLen> b{};
    for (int i = 0; i < kLen; ++i) {
        a[static_cast<size_t>(i)] = std::sin(static_cast<float>(i) * 0.13f) * 12.0f;
        b[static_cast<size_t>(i)] = std::cos(static_cast<float>(i) * 0.07f) * 9.0f;
    }

    const int safeIters = std::max(1, iterations);
    float vecAcc = 0.0f;
    float scalarAcc = 0.0f;
    float gv[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float gs[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    const auto t0 = std::chrono::steady_clock::now();
    for (int it = 0; it < safeIters; ++it) {
        const float m = vec::computeMean(a.data(), kLen);
        vecAcc += vec::computeStdDev(a.data(), kLen, m);
        vecAcc += vec::computeCrossCorrelation(a.data(), b.data(), kLen);
        gv[0] = gv[1] = gv[2] = gv[3] = 0.0f;
        vec::calculateStructureTensorG(a.data(), b.data(), kLen, gv);
        vecAcc += gv[0] * 1e-4f;
    }
    const auto t1 = std::chrono::steady_clock::now();
    for (int it = 0; it < safeIters; ++it) {
        const float m = scalar::computeMean(a.data(), kLen);
        scalarAcc += scalar::computeStdDev(a.data(), kLen, m);
        scalarAcc += scalar::computeCrossCorrelation(a.data(), b.data(), kLen);
        gs[0] = gs[1] = gs[2] = gs[3] = 0.0f;
        scalar::calculateStructureTensorG(a.data(), b.data(), kLen, gs);
        scalarAcc += gs[0] * 1e-4f;
    }
    const auto t2 = std::chrono::steady_clock::now();

    SimdBenchmarkResult res{};
    res.clangVectorMs = std::chrono::duration<float, std::milli>(t1 - t0).count();
    res.autoVecScalarMs = std::chrono::duration<float, std::milli>(t2 - t1).count();
    res.maxAbsDiff = std::fabs(vecAcc - scalarAcc) / static_cast<float>(safeIters);
    res.vectorExtensionEnabled = SIMD_TRACKING_HAS_VECTOR_EXT;
    return res;
}

}  // namespace simd_tracking
