#include "NcnnVulkanAhwbDetector.h"
#include "Log.h"

#include <allocator.h>
#include <command.h>
#include <cpu.h>
#include <gpu.h>
#include <layer.h>
#include <mat.h>
#include <net.h>
#include <paramdict.h>
#include <pipeline.h>

#include <algorithm>
#include <cmath>
#include <mutex>

namespace vulkan_vision {

struct NcnnVulkanAhwbDetector::Impl {
    std::mutex mutex;
    ncnn::Net net;
    bool loaded = false;
    bool usingVulkan = false;
#if NCNN_VULKAN
    ncnn::Layer* padLayer = nullptr;
    ncnn::Layer* subLayer = nullptr;
    ncnn::Layer* mulLayer = nullptr;
    int cachedWpad = -1;
    int cachedHpad = -1;
    bool preprocReady = false;
#endif
};

namespace {

struct ScrfdProposal {
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
    float prob = 0.0f;
    float kps[5][2]{};
};

ncnn::Mat generateAnchors(int baseSize, const float* scales, int numScales) {
    ncnn::Mat anchors;
    anchors.create(4, numScales);
    for (int j = 0; j < numScales; ++j) {
        const float rs = static_cast<float>(baseSize) * scales[j];
        float* row = anchors.row(j);
        row[0] = -rs * 0.5f;
        row[1] = -rs * 0.5f;
        row[2] = rs * 0.5f;
        row[3] = rs * 0.5f;
    }
    return anchors;
}

void generateProposals(
    const ncnn::Mat& anchors,
    int featStride,
    const ncnn::Mat& scoreBlob,
    const ncnn::Mat& bboxBlob,
    const ncnn::Mat& kpsBlob,
    float probThreshold,
    std::vector<ScrfdProposal>& out) {
    if (scoreBlob.empty() || bboxBlob.empty()) {
        return;
    }
    const int w = scoreBlob.w;
    const int h = scoreBlob.h;
    const int numAnchors = anchors.h;
    const bool hasKps = !kpsBlob.empty();

    for (int q = 0; q < numAnchors; ++q) {
        const float* anchor = anchors.row(q);
        const float anchorW = anchor[2] - anchor[0];
        const float anchorH = anchor[3] - anchor[1];
        const ncnn::Mat score = scoreBlob.channel(q);
        const ncnn::Mat bbox = bboxBlob.channel_range(q * 4, 4);
        float anchorY = anchor[1];
        for (int i = 0; i < h; ++i) {
            float anchorX = anchor[0];
            for (int j = 0; j < w; ++j) {
                const int idx = i * w + j;
                const float prob = score[idx];
                if (prob >= probThreshold) {
                    const float cx = anchorX + anchorW * 0.5f;
                    const float cy = anchorY + anchorH * 0.5f;
                    const float dx = bbox.channel(0)[idx] * featStride;
                    const float dy = bbox.channel(1)[idx] * featStride;
                    const float dw = bbox.channel(2)[idx] * featStride;
                    const float dh = bbox.channel(3)[idx] * featStride;

                    ScrfdProposal p{};
                    p.x0 = cx - dx;
                    p.y0 = cy - dy;
                    p.x1 = cx + dw;
                    p.y1 = cy + dh;
                    p.prob = prob;
                    if (hasKps) {
                        const ncnn::Mat kps = kpsBlob.channel_range(q * 10, 10);
                        for (int k = 0; k < 5; ++k) {
                            p.kps[k][0] = cx + kps.channel(2 * k)[idx] * featStride;
                            p.kps[k][1] = cy + kps.channel(2 * k + 1)[idx] * featStride;
                        }
                    }
                    out.push_back(p);
                }
                anchorX += featStride;
            }
            anchorY += featStride;
        }
    }
}

void nmsProposals(
    std::vector<ScrfdProposal>& proposals,
    float nmsThreshold,
    std::vector<int>& picked) {
    picked.clear();
    std::sort(proposals.begin(), proposals.end(), [](const ScrfdProposal& a, const ScrfdProposal& b) {
        return a.prob > b.prob;
    });
    const size_t n = proposals.size();
    std::vector<float> areas(n);
    for (size_t i = 0; i < n; ++i) {
        areas[i] = std::max(0.0f, proposals[i].x1 - proposals[i].x0) *
                   std::max(0.0f, proposals[i].y1 - proposals[i].y0);
    }
    for (size_t i = 0; i < n; ++i) {
        bool keep = true;
        const auto& a = proposals[i];
        for (int pIdx : picked) {
            const auto& b = proposals[pIdx];
            const float ix0 = std::max(a.x0, b.x0);
            const float iy0 = std::max(a.y0, b.y0);
            const float ix1 = std::min(a.x1, b.x1);
            const float iy1 = std::min(a.y1, b.y1);
            if (ix1 > ix0 && iy1 > iy0) {
                const float inter = (ix1 - ix0) * (iy1 - iy0);
                const float uni = areas[i] + areas[pIdx] - inter;
                if (uni > 0.0f && (inter / uni) > nmsThreshold) {
                    keep = false;
                    break;
                }
            }
        }
        if (keep) {
            picked.push_back(static_cast<int>(i));
        }
    }
}

}  // namespace

NcnnVulkanAhwbDetector::NcnnVulkanAhwbDetector() : impl_(std::make_unique<Impl>()) {}

NcnnVulkanAhwbDetector::~NcnnVulkanAhwbDetector() {
    close();
}

void NcnnVulkanAhwbDetector::close() {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
#if NCNN_VULKAN
    auto releaseLayer = [&](ncnn::Layer*& layer) {
        if (layer != nullptr) {
            layer->destroy_pipeline(impl_->net.opt);
            delete layer;
            layer = nullptr;
        }
    };
    releaseLayer(impl_->padLayer);
    releaseLayer(impl_->subLayer);
    releaseLayer(impl_->mulLayer);
    impl_->cachedWpad = -1;
    impl_->cachedHpad = -1;
    impl_->preprocReady = false;
#endif
    impl_->net.clear();
    impl_->loaded = false;
    impl_->usingVulkan = false;
}

bool NcnnVulkanAhwbDetector::loadFromAsset(AAssetManager* mgr, bool useVulkanGpu) {
    close();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!mgr) {
        return false;
    }

    ncnn::set_cpu_powersave(2);
    const int threads = std::max(1, ncnn::get_big_cpu_count());
    ncnn::set_omp_num_threads(threads);

    impl_->net.opt = ncnn::Option();
    impl_->net.opt.num_threads = threads;

    bool enableVk = false;
#if NCNN_VULKAN
    if (useVulkanGpu) {
        ncnn::create_gpu_instance();
        enableVk = (ncnn::get_gpu_count() > 0);
        impl_->net.opt.use_vulkan_compute = enableVk;
    }
#endif

    int paramRes = impl_->net.load_param(mgr, "scrfd_2.5g_kps-opt2.param");
    int modelRes = (paramRes == 0) ? impl_->net.load_model(mgr, "scrfd_2.5g_kps-opt2.bin") : -1;
    const char* loadedName = "SCRFD-2.5G-KPS";
    if (paramRes != 0 || modelRes != 0) {
        impl_->net.clear();
        paramRes = impl_->net.load_param(mgr, "scrfd_500m_kps-opt2.param");
        modelRes = (paramRes == 0) ? impl_->net.load_model(mgr, "scrfd_500m_kps-opt2.bin") : -1;
        loadedName = "SCRFD-500M-KPS";
    }
    if (paramRes != 0 || modelRes != 0) {
        VV_LOGE("NCNN SCRFD asset load failed (param=%d, model=%d)", paramRes, modelRes);
        impl_->net.clear();
        return false;
    }

    impl_->loaded = true;
    impl_->usingVulkan = enableVk;
    VV_LOGI("NcnnVulkanAhwbDetector loaded %s (vulkan=%d, threads=%d)",
            loadedName, impl_->usingVulkan ? 1 : 0, threads);
    return true;
}

std::vector<DetectionResult> NcnnVulkanAhwbDetector::detectFromAhwb(
    AHardwareBuffer* rgbaAhwb, float probThreshold, float nmsThreshold) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->loaded || !rgbaAhwb) {
        return {};
    }

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(rgbaAhwb, &desc);
    const int srcW = static_cast<int>(desc.width);
    const int srcH = static_cast<int>(desc.height);
    if (srcW <= 0 || srcH <= 0) {
        return {};
    }

    constexpr int kTargetSize = 320;
    float scale = 1.0f;
    int w = srcW;
    int h = srcH;
    if (w > h) {
        scale = static_cast<float>(kTargetSize) / static_cast<float>(w);
        w = kTargetSize;
        h = std::max(4, (static_cast<int>(static_cast<float>(srcH) * scale) + 3) & ~3);
    } else {
        scale = static_cast<float>(kTargetSize) / static_cast<float>(h);
        h = kTargetSize;
        w = std::max(4, (static_cast<int>(static_cast<float>(srcW) * scale) + 3) & ~3);
    }
    const int wpad = (w + 31) / 32 * 32 - w;
    const int hpad = (h + 31) / 32 * 32 - h;

    std::vector<ScrfdProposal> proposals;
    const float scales[2] = {1.0f, 2.0f};
    struct Level {
        const char* score;
        const char* bbox;
        const char* kps;
        int baseSize;
        int stride;
    };
    const Level levels[] = {
        {"score_8", "bbox_8", "kps_8", 16, 8},
        {"score_16", "bbox_16", "kps_16", 64, 16},
        {"score_32", "bbox_32", "kps_32", 256, 32},
    };

#if NCNN_VULKAN
    if (!impl_->usingVulkan || ncnn::get_gpu_count() <= 0) {
        VV_LOGW("NcnnVulkanAhwbDetector skipping AHWB frame: Vulkan unavailable (AHardwareBuffer_lock removed)");
        return {};
    }
    ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device();
    if (vkdev == nullptr) {
        return {};
    }

    ncnn::Option opt = impl_->net.opt;
    opt.use_vulkan_compute = true;

    // Lazily build/update GPU Padding + BinaryOp(SUB/MUL) layers for exact on-device normalization.
    if (!impl_->preprocReady || impl_->cachedWpad != wpad || impl_->cachedHpad != hpad) {
        auto resetLayer = [&](ncnn::Layer*& layer) {
            if (layer != nullptr) {
                layer->destroy_pipeline(opt);
                delete layer;
                layer = nullptr;
            }
        };
        resetLayer(impl_->padLayer);
        resetLayer(impl_->subLayer);
        resetLayer(impl_->mulLayer);

        impl_->padLayer = ncnn::create_layer_vulkan("Padding");
        impl_->subLayer = ncnn::create_layer_vulkan("BinaryOp");
        impl_->mulLayer = ncnn::create_layer_vulkan("BinaryOp");
        if (impl_->padLayer && impl_->subLayer && impl_->mulLayer) {
            impl_->padLayer->vkdev = vkdev;
            impl_->subLayer->vkdev = vkdev;
            impl_->mulLayer->vkdev = vkdev;

            ncnn::ParamDict padPd;
            padPd.set(0, hpad / 2);          // top
            padPd.set(1, hpad - hpad / 2);   // bottom
            padPd.set(2, wpad / 2);          // left
            padPd.set(3, wpad - wpad / 2);   // right
            padPd.set(4, 0);                 // BORDER_CONSTANT
            padPd.set(5, 127.5f);            // becomes 0.0f after (x - 127.5) / 128

            ncnn::ParamDict subPd;
            subPd.set(0, 1);                 // Operation_SUB
            subPd.set(1, 1);                 // with_scalar
            subPd.set(2, 127.5f);

            ncnn::ParamDict mulPd;
            mulPd.set(0, 2);                 // Operation_MUL
            mulPd.set(1, 1);                 // with_scalar
            mulPd.set(2, 1.0f / 128.0f);

            const bool ok =
                impl_->padLayer->load_param(padPd) == 0 && impl_->padLayer->create_pipeline(opt) == 0 &&
                impl_->subLayer->load_param(subPd) == 0 && impl_->subLayer->create_pipeline(opt) == 0 &&
                impl_->mulLayer->load_param(mulPd) == 0 && impl_->mulLayer->create_pipeline(opt) == 0;
            if (!ok) {
                resetLayer(impl_->padLayer);
                resetLayer(impl_->subLayer);
                resetLayer(impl_->mulLayer);
                VV_LOGE("NcnnVulkanAhwbDetector failed to initialize GPU preprocessing pipelines");
                return {};
            }
            impl_->cachedWpad = wpad;
            impl_->cachedHpad = hpad;
            impl_->preprocReady = true;
        } else {
            resetLayer(impl_->padLayer);
            resetLayer(impl_->subLayer);
            resetLayer(impl_->mulLayer);
            return {};
        }
    }

    ncnn::VkAndroidHardwareBufferImageAllocator ahbAlloc(vkdev, rgbaAhwb);
    if (ahbAlloc.init() != 0) {
        VV_LOGW("NcnnVulkanAhwbDetector VkAndroidHardwareBufferImageAllocator init failed");
        return {};
    }
    ncnn::VkImageMat vkSrc = ncnn::VkImageMat::from_android_hardware_buffer(&ahbAlloc);
    ncnn::ImportAndroidHardwareBufferPipeline importPipe(vkdev);
    if (importPipe.create(&ahbAlloc, ncnn::Mat::PIXEL_RGB, /*rotate_from=*/1, w, h, opt) != 0) {
        VV_LOGW("NcnnVulkanAhwbDetector ImportAndroidHardwareBufferPipeline create failed");
        return {};
    }

    ncnn::VkAllocator* blobAlloc = vkdev->acquire_blob_allocator();
    ncnn::VkAllocator* stagingAlloc = vkdev->acquire_staging_allocator();
    opt.blob_vkallocator = blobAlloc;
    opt.workspace_vkallocator = blobAlloc;
    opt.staging_vkallocator = stagingAlloc;

    const size_t elemSize =
        (vkdev->info.support_fp16_storage() && opt.use_fp16_storage) ? 2u : 4u;

    ncnn::VkMat vkRgb;
    vkRgb.create(w, h, 3, elemSize, /*elempack=*/1, blobAlloc);
    ncnn::VkMat vkPad;

    ncnn::VkCompute cmd(vkdev);
    cmd.record_import_android_hardware_buffer(&importPipe, vkSrc, vkRgb);
    if (impl_->padLayer->forward(vkRgb, vkPad, cmd, opt) != 0 ||
        impl_->subLayer->forward_inplace(vkPad, cmd, opt) != 0 ||
        impl_->mulLayer->forward_inplace(vkPad, cmd, opt) != 0) {
        importPipe.destroy();
        vkdev->reclaim_blob_allocator(blobAlloc);
        vkdev->reclaim_staging_allocator(stagingAlloc);
        return {};
    }

    // Zero-copy GPU-resident input: never downloads image pixels to CPU and never locks AHWB.
    ncnn::Extractor ex = impl_->net.create_extractor();
    ex.input("input.1", vkPad);

    ncnn::Mat scoreBlobs[3];
    ncnn::Mat bboxBlobs[3];
    ncnn::Mat kpsBlobs[3];
    for (int li = 0; li < 3; ++li) {
        ncnn::VkMat vkScore, vkBbox, vkKps;
        ex.extract(levels[li].score, vkScore, cmd);
        ex.extract(levels[li].bbox, vkBbox, cmd);
        ex.extract(levels[li].kps, vkKps, cmd);
        if (!vkScore.empty()) cmd.record_download(vkScore, scoreBlobs[li], opt);
        if (!vkBbox.empty()) cmd.record_download(vkBbox, bboxBlobs[li], opt);
        if (!vkKps.empty()) cmd.record_download(vkKps, kpsBlobs[li], opt);
    }

    const int submitRes = cmd.submit_and_wait();
    importPipe.destroy();
    vkdev->reclaim_blob_allocator(blobAlloc);
    vkdev->reclaim_staging_allocator(stagingAlloc);
    if (submitRes != 0) {
        VV_LOGW("NcnnVulkanAhwbDetector Vulkan submit_and_wait failed (%d)", submitRes);
        return {};
    }

    for (int li = 0; li < 3; ++li) {
        ncnn::Mat anchors = generateAnchors(levels[li].baseSize, scales, 2);
        generateProposals(anchors, levels[li].stride,
                          scoreBlobs[li], bboxBlobs[li], kpsBlobs[li], probThreshold, proposals);
    }
#else
    (void)probThreshold;
    (void)levels;
    (void)scales;
    VV_LOGW("NcnnVulkanAhwbDetector built without NCNN_VULKAN; AHardwareBuffer_lock path disabled");
    return {};
#endif

    std::vector<int> picked;
    nmsProposals(proposals, nmsThreshold, picked);

    std::vector<DetectionResult> out;
    out.reserve(picked.size());
    const float fW = static_cast<float>(srcW - 1);
    const float fH = static_cast<float>(srcH - 1);
    for (int idx : picked) {
        const auto& p = proposals[idx];
        DetectionResult d{};
        d.left = std::clamp((p.x0 - wpad * 0.5f) / scale, 0.0f, fW);
        d.top = std::clamp((p.y0 - hpad * 0.5f) / scale, 0.0f, fH);
        d.right = std::clamp((p.x1 - wpad * 0.5f) / scale, 0.0f, fW);
        d.bottom = std::clamp((p.y1 - hpad * 0.5f) / scale, 0.0f, fH);
        d.confidence = p.prob;
        d.labelIndex = 0;
        d.landmarkCount = 5;
        for (int k = 0; k < 5; ++k) {
            d.landmarks[k][0] = std::clamp((p.kps[k][0] - wpad * 0.5f) / scale, 0.0f, fW);
            d.landmarks[k][1] = std::clamp((p.kps[k][1] - hpad * 0.5f) / scale, 0.0f, fH);
        }
        out.push_back(d);
    }
    return out;
}

}  // namespace vulkan_vision
