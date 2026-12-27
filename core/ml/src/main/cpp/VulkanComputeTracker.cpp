#include "VulkanComputeTracker.h"
#include "Log.h"
#include "tracking_lk_ncc_spv.h"
#include "tracking_luma_downsample_spv.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <numeric>

namespace vulkan_vision {

namespace {

struct DownsamplePushConstants {
    uint32_t dstW;
    uint32_t dstH;
    uint32_t isRgbaInput;
    uint32_t pad;
};

struct TrackPushConstants {
    int32_t l0W;
    int32_t l0H;
    int32_t l1W;
    int32_t l1H;
    int32_t l2W;
    int32_t l2H;
    int32_t levelCount;
    int32_t pad;
};

inline uint32_t divUp(uint32_t n, uint32_t d) {
    return (n + d - 1u) / d;
}

}  // namespace

VulkanComputeTracker& VulkanComputeTracker::instance() {
    static VulkanComputeTracker tracker;
    return tracker;
}

bool VulkanComputeTracker::initialize() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) return true;

    auto& vk = VulkanContext::instance();
    if (!vk.isReady()) {
        return false;
    }

    VkFormatProperties fmtProps{};
    vkGetPhysicalDeviceFormatProperties(vk.physicalDevice(), VK_FORMAT_R32_SFLOAT, &fmtProps);
    const VkFormatFeatureFlags required =
        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if ((fmtProps.optimalTilingFeatures & required) != required) {
        VV_LOGW("VulkanComputeTracker: VK_FORMAT_R32_SFLOAT lacks STORAGE|SAMPLED; falling back to CPU SIMD tracker");
        return false;
    }

    VkCommandPoolCreateInfo cmdPoolInfo{};
    cmdPoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cmdPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cmdPoolInfo.queueFamilyIndex = vk.queueFamilyIndex();
    if (vkCreateCommandPool(vk.device(), &cmdPoolInfo, nullptr, &commandPool_) != VK_SUCCESS) {
        VV_LOGE("VulkanComputeTracker: failed to create dedicated command pool");
        return false;
    }

    VkSamplerCreateInfo sampInfo{};
    sampInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampInfo.magFilter = VK_FILTER_NEAREST;
    sampInfo.minFilter = VK_FILTER_NEAREST;
    sampInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.maxLod = 0.0f;
    if (vkCreateSampler(vk.device(), &sampInfo, nullptr, &nearestSampler_) != VK_SUCCESS) {
        VV_LOGE("VulkanComputeTracker: failed to create nearest sampler");
        shutdown();
        return false;
    }

    VkDescriptorPoolSize poolSizes[3]{};
    // 3 slots * (3 downsample sets * 1 sampler + 1 track set * 6 samplers) = 27
    poolSizes[0] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32};
    // 3 slots * 3 downsample storage images = 9
    poolSizes[1] = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 12};
    // 3 slots * 2 SSBOs (track state + overlay) = 6
    poolSizes[2] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 12};

    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = kTrackerInFlightSlots * (kTrackerPyramidLevels + 1u);
    poolInfo.poolSizeCount = 3;
    poolInfo.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool(vk.device(), &poolInfo, nullptr, &descriptorPool_) != VK_SUCCESS) {
        VV_LOGE("VulkanComputeTracker: failed to create descriptor pool");
        shutdown();
        return false;
    }

    if (!ensurePipelines() || !ensureSlots()) {
        VV_LOGE("VulkanComputeTracker: failed to initialize pipelines/ring slots");
        shutdown();
        return false;
    }

    initialized_ = true;
    VV_LOGI("VulkanComputeTracker initialized (3-slot async fence ring, zero-copy overlay SSBO)");
    return true;
}

void VulkanComputeTracker::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();

    if (dev != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> qlock(vk.queueMutex());
        waitAllSlotsIdleLocked();
        vkDeviceWaitIdle(dev);
    }

    destroyPyramids();
    destroySlots();

    if (dev != VK_NULL_HANDLE) {
        if (downsamplePipeline_ != VK_NULL_HANDLE) vkDestroyPipeline(dev, downsamplePipeline_, nullptr);
        if (downsampleLayout_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, downsampleLayout_, nullptr);
        if (downsampleDsl_ != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, downsampleDsl_, nullptr);
        if (downsampleShader_ != VK_NULL_HANDLE) vkDestroyShaderModule(dev, downsampleShader_, nullptr);

        if (trackPipeline_ != VK_NULL_HANDLE) vkDestroyPipeline(dev, trackPipeline_, nullptr);
        if (trackLayout_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, trackLayout_, nullptr);
        if (trackDsl_ != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, trackDsl_, nullptr);
        if (trackShader_ != VK_NULL_HANDLE) vkDestroyShaderModule(dev, trackShader_, nullptr);

        if (descriptorPool_ != VK_NULL_HANDLE) vkDestroyDescriptorPool(dev, descriptorPool_, nullptr);
        if (nearestSampler_ != VK_NULL_HANDLE) vkDestroySampler(dev, nearestSampler_, nullptr);
        if (commandPool_ != VK_NULL_HANDLE) vkDestroyCommandPool(dev, commandPool_, nullptr);
    }

    downsamplePipeline_ = VK_NULL_HANDLE;
    downsampleLayout_ = VK_NULL_HANDLE;
    downsampleDsl_ = VK_NULL_HANDLE;
    downsampleShader_ = VK_NULL_HANDLE;
    trackPipeline_ = VK_NULL_HANDLE;
    trackLayout_ = VK_NULL_HANDLE;
    trackDsl_ = VK_NULL_HANDLE;
    trackShader_ = VK_NULL_HANDLE;
    descriptorPool_ = VK_NULL_HANDLE;
    nearestSampler_ = VK_NULL_HANDLE;
    commandPool_ = VK_NULL_HANDLE;

    clearTrackingStateLocked();
    lastSrcW_ = 0;
    lastSrcH_ = 0;
    nextSlot_ = 0;
    initialized_ = false;
}

bool VulkanComputeTracker::ensureSlots() {
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();
    const VkMemoryPropertyFlags hostProps =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    for (uint32_t i = 0; i < kTrackerInFlightSlots; ++i) {
        auto& slot = slots_[i];

        VkCommandBufferAllocateInfo cmdAi{};
        cmdAi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cmdAi.commandPool = commandPool_;
        cmdAi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmdAi.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(dev, &cmdAi, &slot.cmd) != VK_SUCCESS) {
            return false;
        }

        VkFenceCreateInfo fenceInfo{};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (vkCreateFence(dev, &fenceInfo, nullptr, &slot.fence) != VK_SUCCESS) {
            return false;
        }

        slot.queryPool = vk.createTimestampQueryPool(2);

        for (uint32_t lvl = 0; lvl < kTrackerPyramidLevels; ++lvl) {
            VkDescriptorSetAllocateInfo dsAi{
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr,
                descriptorPool_, 1, &downsampleDsl_};
            if (vkAllocateDescriptorSets(dev, &dsAi, &slot.dsSets[lvl]) != VK_SUCCESS) {
                return false;
            }
        }
        {
            VkDescriptorSetAllocateInfo trAi{
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr,
                descriptorPool_, 1, &trackDsl_};
            if (vkAllocateDescriptorSets(dev, &trAi, &slot.trackSet) != VK_SUCCESS) {
                return false;
            }
        }

        if (!vk.createBuffer(sizeof(GpuTrackStateSsbo),
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             hostProps, slot.trackStateBuffer, slot.trackStateMem)) {
            return false;
        }
        void* mapped = nullptr;
        if (vkMapMemory(dev, slot.trackStateMem, 0, sizeof(GpuTrackStateSsbo), 0, &mapped) != VK_SUCCESS) {
            return false;
        }
        slot.trackStateMapped = static_cast<GpuTrackStateSsbo*>(mapped);
        std::memset(slot.trackStateMapped, 0, sizeof(GpuTrackStateSsbo));

        if (!vk.createBuffer(sizeof(OverlaySsboData),
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             hostProps, slot.overlayBuffer, slot.overlayMem)) {
            return false;
        }
        mapped = nullptr;
        if (vkMapMemory(dev, slot.overlayMem, 0, sizeof(OverlaySsboData), 0, &mapped) != VK_SUCCESS) {
            return false;
        }
        slot.overlayMapped = static_cast<OverlaySsboData*>(mapped);
        std::memset(slot.overlayMapped, 0, sizeof(OverlaySsboData));
    }
    return true;
}

void VulkanComputeTracker::destroySlots() {
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();
    for (auto& slot : slots_) {
        if (slot.retainedSrcImg.ahwb != nullptr || slot.retainedSrcImg.image != VK_NULL_HANDLE) {
            vk.destroyImportedAhwbImage(slot.retainedSrcImg);
        }
        if (dev != VK_NULL_HANDLE) {
            if (slot.trackStateMapped != nullptr && slot.trackStateMem != VK_NULL_HANDLE) {
                vkUnmapMemory(dev, slot.trackStateMem);
            }
            if (slot.trackStateBuffer != VK_NULL_HANDLE) vkDestroyBuffer(dev, slot.trackStateBuffer, nullptr);
            if (slot.trackStateMem != VK_NULL_HANDLE) vkFreeMemory(dev, slot.trackStateMem, nullptr);

            if (slot.overlayMapped != nullptr && slot.overlayMem != VK_NULL_HANDLE) {
                vkUnmapMemory(dev, slot.overlayMem);
            }
            if (slot.overlayBuffer != VK_NULL_HANDLE) vkDestroyBuffer(dev, slot.overlayBuffer, nullptr);
            if (slot.overlayMem != VK_NULL_HANDLE) vkFreeMemory(dev, slot.overlayMem, nullptr);

            if (slot.queryPool != VK_NULL_HANDLE) vkDestroyQueryPool(dev, slot.queryPool, nullptr);
            if (slot.fence != VK_NULL_HANDLE) vkDestroyFence(dev, slot.fence, nullptr);
        }
        // Descriptor sets and command buffers are released when their pools are destroyed.
        slot = FrameSlot{};
    }
}

bool VulkanComputeTracker::ensurePipelines() {
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();

    // 1. Luma downsample pipeline
    downsampleShader_ = vk.createShaderModule(
        shaders::kTrackingLumaDownsampleSpv,
        shaders::kTrackingLumaDownsampleSpvSizeBytes);
    if (downsampleShader_ == VK_NULL_HANDLE) return false;

    VkDescriptorSetLayoutBinding dsBindings[2]{};
    dsBindings[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    dsBindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo dslInfo{};
    dslInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslInfo.bindingCount = 2;
    dslInfo.pBindings = dsBindings;
    if (vkCreateDescriptorSetLayout(dev, &dslInfo, nullptr, &downsampleDsl_) != VK_SUCCESS) {
        return false;
    }

    VkPushConstantRange dsPc{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(DownsamplePushConstants)};
    VkPipelineLayoutCreateInfo plInfo{};
    plInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plInfo.setLayoutCount = 1;
    plInfo.pSetLayouts = &downsampleDsl_;
    plInfo.pushConstantRangeCount = 1;
    plInfo.pPushConstantRanges = &dsPc;
    if (vkCreatePipelineLayout(dev, &plInfo, nullptr, &downsampleLayout_) != VK_SUCCESS) {
        return false;
    }

    VkComputePipelineCreateInfo cpInfo{};
    cpInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpInfo.stage.module = downsampleShader_;
    cpInfo.stage.pName = "main";
    cpInfo.layout = downsampleLayout_;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpInfo, nullptr, &downsamplePipeline_) != VK_SUCCESS) {
        return false;
    }

    // 2. Pyramidal LK + NCC tracker pipeline
    trackShader_ = vk.createShaderModule(
        shaders::kTrackingLkNccSpv,
        shaders::kTrackingLkNccSpvSizeBytes);
    if (trackShader_ == VK_NULL_HANDLE) return false;

    VkDescriptorSetLayoutBinding trBindings[8]{};
    for (uint32_t i = 0; i < 6; ++i) {
        trBindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    }
    trBindings[6] = {6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    trBindings[7] = {7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

    dslInfo.bindingCount = 8;
    dslInfo.pBindings = trBindings;
    if (vkCreateDescriptorSetLayout(dev, &dslInfo, nullptr, &trackDsl_) != VK_SUCCESS) {
        return false;
    }

    VkPushConstantRange trPc{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(TrackPushConstants)};
    plInfo.pSetLayouts = &trackDsl_;
    plInfo.pPushConstantRanges = &trPc;
    if (vkCreatePipelineLayout(dev, &plInfo, nullptr, &trackLayout_) != VK_SUCCESS) {
        return false;
    }

    cpInfo.stage.module = trackShader_;
    cpInfo.layout = trackLayout_;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpInfo, nullptr, &trackPipeline_) != VK_SUCCESS) {
        return false;
    }
    return true;
}

bool VulkanComputeTracker::ensurePyramids(uint32_t srcW, uint32_t srcH) {
    if (srcW == 0 || srcH == 0) return false;
    if (lastSrcW_ == srcW && lastSrcH_ == srcH &&
        slots_[0].pyramid[0].image != VK_NULL_HANDLE) {
        return true;
    }

    // Wait for all in-flight slots before destroying pyramid images.
    waitAllSlotsIdleLocked();
    destroyPyramids();

    auto& vk = VulkanContext::instance();
    const uint32_t factor = (srcW > kMaxTrackerWidth)
        ? std::max(2u, (srcW + kMaxTrackerWidth - 1u) / kMaxTrackerWidth)
        : 1u;
    const uint32_t l0W = std::max(16u, srcW / factor);
    const uint32_t l0H = std::max(16u, srcH / factor);

    for (auto& slot : slots_) {
        uint32_t w = l0W;
        uint32_t h = l0H;
        for (uint32_t lvl = 0; lvl < kTrackerPyramidLevels; ++lvl) {
            auto& node = slot.pyramid[lvl];
            node.width = w;
            node.height = h;
            node.layout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (!vk.createDeviceLocalImage(
                    w, h, VK_FORMAT_R32_SFLOAT,
                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    node.image, node.memory, node.view)) {
                destroyPyramids();
                return false;
            }
            w = std::max(8u, w / 2u);
            h = std::max(8u, h / 2u);
        }
    }

    lastSrcW_ = srcW;
    lastSrcH_ = srcH;
    clearTrackingStateLocked();
    return true;
}

void VulkanComputeTracker::destroyPyramids() {
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();
    for (auto& slot : slots_) {
        for (auto& node : slot.pyramid) {
            if (dev != VK_NULL_HANDLE) {
                if (node.view != VK_NULL_HANDLE) vkDestroyImageView(dev, node.view, nullptr);
                if (node.image != VK_NULL_HANDLE) vkDestroyImage(dev, node.image, nullptr);
                if (node.memory != VK_NULL_HANDLE) vkFreeMemory(dev, node.memory, nullptr);
            }
            node = LumaLevel{};
        }
    }
    lastSrcW_ = 0;
    lastSrcH_ = 0;
    hasPrevFrame_ = false;
}

void VulkanComputeTracker::clearTrackingStateLocked() {
    hasPrevFrame_ = false;
    gpuOverlayActive_ = false;
    activeFaceCount_ = 0;
    lastSubmittedSlot_ = -1;
    lastOverlaySlot_ = -1;
    lastResetSequence_ = nextSequence_++;
    latestResults_.clear();
}

void VulkanComputeTracker::waitAllSlotsIdleLocked() {
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();
    if (dev == VK_NULL_HANDLE) return;

    for (auto& slot : slots_) {
        if (slot.submitted && slot.fence != VK_NULL_HANDLE) {
            vkWaitForFences(dev, 1, &slot.fence, VK_TRUE, UINT64_MAX);
            vkResetFences(dev, 1, &slot.fence);
            slot.submitted = false;
        }
        if (slot.retainedSrcImg.ahwb != nullptr || slot.retainedSrcImg.image != VK_NULL_HANDLE) {
            vk.destroyImportedAhwbImage(slot.retainedSrcImg);
        }
    }
}

bool VulkanComputeTracker::completeSlotLocked(FrameSlot& slot, bool waitIfPending, bool& outLostTrack) {
    if (!slot.submitted) return true;

    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();
    if (waitIfPending) {
        VkResult wres = vkWaitForFences(dev, 1, &slot.fence, VK_TRUE, UINT64_MAX);
        if (wres != VK_SUCCESS) {
            VV_LOGE("VulkanComputeTracker: vkWaitForFences failed: %d", wres);
            return false;
        }
    } else {
        VkResult sres = vkGetFenceStatus(dev, slot.fence);
        if (sres == VK_NOT_READY) {
            return false;
        }
        if (sres != VK_SUCCESS) {
            VV_LOGE("VulkanComputeTracker: vkGetFenceStatus failed: %d", sres);
            return false;
        }
    }

    float gpuElapsedMs = -1.0f;
    if (slot.queryPool != VK_NULL_HANDLE) {
        gpuElapsedMs = vk.readGpuElapsedMs(slot.queryPool, 0, 1);
    }
    if (!slot.isSeed) {
        vk.recordStageSample(PipelineStage::POSTPROCESS, slot.submitCpuMs, gpuElapsedMs);
    }

    if (slot.sequence > lastResetSequence_ && !slot.isSeed &&
        slot.trackStateMapped != nullptr && slot.submittedFaceCount > 0) {
        const float imgW = static_cast<float>(slot.submittedSrcW);
        const float imgH = static_cast<float>(slot.submittedSrcH);
        std::vector<DetectionResult> parsed;
        parsed.reserve(slot.submittedFaceCount);
        for (uint32_t i = 0; i < slot.submittedFaceCount; ++i) {
            const auto& tr = slot.trackStateMapped->tracks[i];
            if (tr.meta[1] < 0.5f) {
                continue;
            }
            DetectionResult d{};
            d.left = tr.rectNorm[0] * imgW;
            d.top = tr.rectNorm[1] * imgH;
            d.right = tr.rectNorm[2] * imgW;
            d.bottom = tr.rectNorm[3] * imgH;
            d.confidence = tr.params[0];
            d.labelIndex = 0;
            d.landmarkCount = std::min(6, std::max(0, static_cast<int>(tr.params[3])));
            for (int k = 0; k < d.landmarkCount; ++k) {
                d.landmarks[k][0] = tr.landmarks[k][0] * imgW;
                d.landmarks[k][1] = tr.landmarks[k][1] * imgH;
            }
            parsed.push_back(d);
        }
        if (parsed.size() < slot.submittedFaceCount) {
            // Track lost or NCC < 0.40 on GPU; caller triggers immediate SCRFD re-detection.
            outLostTrack = true;
        } else {
            latestResults_ = std::move(parsed);
        }
    }

    if (slot.retainedSrcImg.ahwb != nullptr || slot.retainedSrcImg.image != VK_NULL_HANDLE) {
        vk.destroyImportedAhwbImage(slot.retainedSrcImg);
    }
    vkResetFences(dev, 1, &slot.fence);
    slot.submitted = false;
    return true;
}

bool VulkanComputeTracker::harvestCompletedSlotsLocked(bool& outLostTrack) {
    outLostTrack = false;
    std::array<uint32_t, kTrackerInFlightSlots> order{};
    std::iota(order.begin(), order.end(), 0u);
    std::sort(order.begin(), order.end(), [this](uint32_t a, uint32_t b) {
        return slots_[a].sequence < slots_[b].sequence;
    });
    for (uint32_t idx : order) {
        auto& slot = slots_[idx];
        if (!slot.submitted) continue;
        completeSlotLocked(slot, /*waitIfPending=*/false, outLostTrack);
    }
    return true;
}

bool VulkanComputeTracker::executePassLocked(
    AHardwareBuffer* rgbaAhwb,
    uint32_t mode,
    uint32_t faceCount,
    bool usePrevPyramid,
    uint32_t srcW,
    uint32_t srcH,
    const std::vector<GpuDetection>* seedBoxes) {
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();

    const uint32_t slotIdx = nextSlot_;
    auto& slot = slots_[slotIdx];

    // Only blocks if all kTrackerInFlightSlots (3) slots are still executing on the GPU.
    bool retiredLostTrack = false;
    if (slot.submitted) {
        if (!completeSlotLocked(slot, /*waitIfPending=*/true, retiredLostTrack)) {
            return false;
        }
        if (retiredLostTrack && mode == 1u) {
            clearTrackingStateLocked();
            return false;
        }
    }

    const int prevSlotIdx = lastSubmittedSlot_;
    if (usePrevPyramid && (prevSlotIdx < 0 || prevSlotIdx == static_cast<int>(slotIdx))) {
        return false;
    }

    VulkanContext::ImportedAhwbImage srcImg{};
    if (!vk.importAhwbImage(rgbaAhwb, VK_IMAGE_USAGE_SAMPLED_BIT, true, srcImg)) {
        return false;
    }

    // Write CPU header & seed payload safely now that slot.fence has completed.
    slot.trackStateMapped->count = faceCount;
    slot.trackStateMapped->mode = mode;
    slot.trackStateMapped->activeOutCount = faceCount;
    slot.trackStateMapped->pad = 0u;
    if (mode == 0u && seedBoxes != nullptr) {
        for (uint32_t i = 0; i < faceCount; ++i) {
            const auto& b = (*seedBoxes)[i];
            auto& tr = slot.trackStateMapped->tracks[i];
            std::memcpy(tr.rectNorm, b.rectNorm, sizeof(float) * 4);
            std::memcpy(tr.color, b.color, sizeof(float) * 4);
            std::memcpy(tr.params, b.params, sizeof(float) * 4);
            tr.meta[0] = 1.0f;
            tr.meta[1] = 1.0f;
            tr.meta[2] = 16.0f;
            tr.meta[3] = 0.0f;
            std::memcpy(tr.landmarks, b.landmarks, sizeof(tr.landmarks));
        }
    }

    if (vkResetCommandBuffer(slot.cmd, 0) != VK_SUCCESS) {
        vk.destroyImportedAhwbImage(srcImg);
        return false;
    }
    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(slot.cmd, &beginInfo) != VK_SUCCESS) {
        vk.destroyImportedAhwbImage(srcImg);
        return false;
    }

    if (slot.queryPool != VK_NULL_HANDLE) {
        vkCmdResetQueryPool(slot.cmd, slot.queryPool, 0, 2);
        vk.writeTimestamp(slot.cmd, slot.queryPool, 0);
    }

    auto& currPyr = slot.pyramid;
    auto& prevPyr = usePrevPyramid ? slots_[static_cast<size_t>(prevSlotIdx)].pyramid : currPyr;

    vk.recordImageBarrier(slot.cmd, srcImg.image,
                          srcImg.currentLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    for (uint32_t lvl = 0; lvl < kTrackerPyramidLevels; ++lvl) {
        auto& dst = currPyr[lvl];
        vk.recordImageBarrier(slot.cmd, dst.image,
                              dst.layout, VK_IMAGE_LAYOUT_GENERAL,
                              VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        dst.layout = VK_IMAGE_LAYOUT_GENERAL;

        VkSampler inSampler = (lvl == 0) ? srcImg.sampler : nearestSampler_;
        VkImageView inView = (lvl == 0) ? srcImg.view : currPyr[lvl - 1].view;
        VkDescriptorImageInfo srcInfo{inSampler, inView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo dstInfo{VK_NULL_HANDLE, dst.view, VK_IMAGE_LAYOUT_GENERAL};

        VkWriteDescriptorSet writes[2]{};
        writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, slot.dsSets[lvl], 0, 0, 1,
                     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &srcInfo, nullptr, nullptr};
        writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, slot.dsSets[lvl], 1, 0, 1,
                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dstInfo, nullptr, nullptr};
        vkUpdateDescriptorSets(dev, 2, writes, 0, nullptr);

        DownsamplePushConstants pc{dst.width, dst.height, (lvl == 0) ? 1u : 0u, 0u};
        vkCmdBindPipeline(slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, downsamplePipeline_);
        vkCmdBindDescriptorSets(slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, downsampleLayout_, 0, 1,
                                &slot.dsSets[lvl], 0, nullptr);
        vkCmdPushConstants(slot.cmd, downsampleLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(slot.cmd, divUp(dst.width, 16u), divUp(dst.height, 16u), 1);

        vk.recordImageBarrier(slot.cmd, dst.image,
                              VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        dst.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    // Carry GPU-updated GpuTrackState[] from the previous slot strictly on the GPU queue (no CPU wait).
    if (mode == 1u && usePrevPyramid) {
        auto& prevSlot = slots_[static_cast<size_t>(prevSlotIdx)];
        const VkDeviceSize tracksOffset = offsetof(GpuTrackStateSsbo, tracks);
        const VkDeviceSize copyBytes = static_cast<VkDeviceSize>(faceCount) * sizeof(GpuTrackState);

        vk.recordBufferBarrier(slot.cmd, prevSlot.trackStateBuffer, sizeof(GpuTrackStateSsbo),
                               VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferCopy region{tracksOffset, tracksOffset, copyBytes};
        vkCmdCopyBuffer(slot.cmd, prevSlot.trackStateBuffer, slot.trackStateBuffer, 1, &region);
        vk.recordBufferBarrier(slot.cmd, slot.trackStateBuffer, sizeof(GpuTrackStateSsbo),
                               VK_ACCESS_TRANSFER_WRITE_BIT,
                               VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    }

    VkDescriptorImageInfo imgInfos[6]{};
    for (uint32_t lvl = 0; lvl < kTrackerPyramidLevels; ++lvl) {
        imgInfos[lvl] = {nearestSampler_, prevPyr[lvl].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        imgInfos[lvl + 3] = {nearestSampler_, currPyr[lvl].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    VkDescriptorBufferInfo trackInfo{slot.trackStateBuffer, 0, sizeof(GpuTrackStateSsbo)};
    VkDescriptorBufferInfo overlayInfo{slot.overlayBuffer, 0, sizeof(OverlaySsboData)};
    VkWriteDescriptorSet trWrites[8]{};
    for (uint32_t i = 0; i < 6; ++i) {
        trWrites[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, slot.trackSet, i, 0, 1,
                       VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &imgInfos[i], nullptr, nullptr};
    }
    trWrites[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, slot.trackSet, 6, 0, 1,
                   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &trackInfo, nullptr};
    trWrites[7] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, slot.trackSet, 7, 0, 1,
                   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &overlayInfo, nullptr};
    vkUpdateDescriptorSets(dev, 8, trWrites, 0, nullptr);

    TrackPushConstants tpc{
        static_cast<int32_t>(currPyr[0].width), static_cast<int32_t>(currPyr[0].height),
        static_cast<int32_t>(currPyr[1].width), static_cast<int32_t>(currPyr[1].height),
        static_cast<int32_t>(currPyr[2].width), static_cast<int32_t>(currPyr[2].height),
        static_cast<int32_t>(kTrackerPyramidLevels), 0
    };
    vkCmdBindPipeline(slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, trackPipeline_);
    vkCmdBindDescriptorSets(slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, trackLayout_, 0, 1,
                            &slot.trackSet, 0, nullptr);
    vkCmdPushConstants(slot.cmd, trackLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(tpc), &tpc);
    vkCmdDispatch(slot.cmd, faceCount, 1, 1);

    // Ensure overlay SSBO is visible to VulkanCameraRenderer compute pass on the same queue,
    // and trackStateBuffer writes are visible to host once slot.fence signals.
    vk.recordBufferBarrier(slot.cmd, slot.overlayBuffer, sizeof(OverlaySsboData),
                           VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    vk.recordBufferBarrier(slot.cmd, slot.trackStateBuffer, sizeof(GpuTrackStateSsbo),
                           VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT);

    if (slot.queryPool != VK_NULL_HANDLE) {
        vk.writeTimestamp(slot.cmd, slot.queryPool, 1);
    }
    if (vkEndCommandBuffer(slot.cmd) != VK_SUCCESS) {
        vk.destroyImportedAhwbImage(srcImg);
        return false;
    }

    VkSubmitInfo submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &slot.cmd;

    VkResult subRes = VK_ERROR_INITIALIZATION_FAILED;
    {
        // Lock order: VulkanComputeTracker::mutex_ -> VulkanContext::queueMutex().
        std::lock_guard<std::mutex> qlock(vk.queueMutex());
        subRes = vkQueueSubmit(vk.queue(), 1, &submitInfo, slot.fence);
    }
    if (subRes != VK_SUCCESS) {
        VV_LOGE("VulkanComputeTracker: async vkQueueSubmit failed: %d", subRes);
        vk.destroyImportedAhwbImage(srcImg);
        return false;
    }

    slot.retainedSrcImg = srcImg;
    slot.submitted = true;
    slot.isSeed = (mode == 0u);
    slot.submittedFaceCount = faceCount;
    slot.submittedSrcW = srcW;
    slot.submittedSrcH = srcH;
    slot.sequence = nextSequence_++;

    lastSubmittedSlot_ = static_cast<int>(slotIdx);
    lastOverlaySlot_ = static_cast<int>(slotIdx);
    nextSlot_ = (slotIdx + 1u) % kTrackerInFlightSlots;
    return true;
}

bool VulkanComputeTracker::setDetectionsFromAhwb(
    AHardwareBuffer* rgbaAhwb,
    const std::vector<GpuDetection>& boxes,
    int64_t /*timestampNs*/) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !rgbaAhwb) return false;

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(rgbaAhwb, &desc);
    if (!ensurePyramids(desc.width, desc.height)) return false;

    bool ignoredLoss = false;
    harvestCompletedSlotsLocked(ignoredLoss);

    const uint32_t count = std::min<uint32_t>(static_cast<uint32_t>(boxes.size()), kMaxOverlayBoxes);
    if (count == 0) {
        clearTrackingStateLocked();
        return true;
    }

    // Invalidate earlier tracked generations so delayed completions cannot overwrite this new seed.
    lastResetSequence_ = nextSequence_++;

    if (!executePassLocked(rgbaAhwb, /*mode=*/0u, count, /*usePrevPyramid=*/false,
                           desc.width, desc.height, &boxes)) {
        clearTrackingStateLocked();
        return false;
    }

    // Seed CPU-side snapshot immediately so pipelined Kotlin callers receive fresh boxes on frame +1.
    const float imgW = static_cast<float>(desc.width);
    const float imgH = static_cast<float>(desc.height);
    latestResults_.clear();
    latestResults_.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const auto& b = boxes[i];
        DetectionResult d{};
        d.left = b.rectNorm[0] * imgW;
        d.top = b.rectNorm[1] * imgH;
        d.right = b.rectNorm[2] * imgW;
        d.bottom = b.rectNorm[3] * imgH;
        d.confidence = b.params[0];
        d.labelIndex = 0;
        d.landmarkCount = std::min(6, std::max(0, static_cast<int>(b.params[3])));
        for (int k = 0; k < d.landmarkCount; ++k) {
            d.landmarks[k][0] = b.landmarks[k][0] * imgW;
            d.landmarks[k][1] = b.landmarks[k][1] * imgH;
        }
        latestResults_.push_back(d);
    }

    hasPrevFrame_ = true;
    activeFaceCount_ = count;
    gpuOverlayActive_ = true;
    return true;
}

bool VulkanComputeTracker::trackFromAhwb(
    AHardwareBuffer* rgbaAhwb,
    int64_t /*timestampNs*/,
    std::vector<DetectionResult>& outResults) {
    std::lock_guard<std::mutex> lock(mutex_);
    outResults.clear();
    if (!initialized_ || !hasPrevFrame_ || activeFaceCount_ == 0 || !rgbaAhwb) {
        return false;
    }

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(rgbaAhwb, &desc);
    if (desc.width != lastSrcW_ || desc.height != lastSrcH_) {
        clearTrackingStateLocked();
        return false;
    }

    // Non-blocking harvest of previously completed async tracker fences.
    bool lostTrack = false;
    harvestCompletedSlotsLocked(lostTrack);
    if (lostTrack) {
        clearTrackingStateLocked();
        return false;
    }

    const uint32_t nextIdx = nextSlot_;
    const auto tStart = std::chrono::steady_clock::now();
    const bool submitted = executePassLocked(rgbaAhwb, /*mode=*/1u, activeFaceCount_,
                                             /*usePrevPyramid=*/true,
                                             desc.width, desc.height, nullptr);
    const float submitMs = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - tStart).count();
    if (submitted) {
        slots_[nextIdx].submitCpuMs = submitMs;
    } else {
        clearTrackingStateLocked();
        return false;
    }

    gpuOverlayActive_ = true;
    outResults = latestResults_;
    return !outResults.empty();
}

void VulkanComputeTracker::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    clearTrackingStateLocked();
}

VulkanComputeTracker::OverlayBufferBorrow VulkanComputeTracker::borrowLatestGpuOverlayBuffer() {
    OverlayBufferBorrow borrow{};
    borrow.lock = std::unique_lock<std::mutex>(mutex_);
    if (!initialized_ || !gpuOverlayActive_ || lastOverlaySlot_ < 0) {
        borrow.lock.unlock();
        return borrow;
    }
    const auto& slot = slots_[static_cast<size_t>(lastOverlaySlot_)];
    if (slot.overlayBuffer == VK_NULL_HANDLE) {
        borrow.lock.unlock();
        return borrow;
    }
    borrow.buffer = slot.overlayBuffer;
    borrow.size = sizeof(OverlaySsboData);
    return borrow;
}

bool VulkanComputeTracker::copyLatestGpuOverlay(OverlaySsboData& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !gpuOverlayActive_ || lastOverlaySlot_ < 0) {
        return false;
    }
    auto& slot = slots_[static_cast<size_t>(lastOverlaySlot_)];
    if (!slot.overlayMapped) {
        return false;
    }
    if (slot.submitted) {
        bool lost = false;
        if (!completeSlotLocked(slot, /*waitIfPending=*/true, lost)) {
            return false;
        }
        if (lost) {
            clearTrackingStateLocked();
            return false;
        }
    }
    std::memcpy(&out, slot.overlayMapped, sizeof(OverlaySsboData));
    return true;
}

}  // namespace vulkan_vision
