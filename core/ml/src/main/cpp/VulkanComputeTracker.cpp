#include "VulkanComputeTracker.h"
#include "Log.h"
#include "tracking_lk_ncc_spv.h"
#include "tracking_luma_downsample_spv.h"

#include <algorithm>
#include <chrono>
#include <cstring>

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
        return false;
    }

    VkDescriptorPoolSize poolSizes[3]{};
    poolSizes[0] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16};
    poolSizes[1] = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8};
    poolSizes[2] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8};

    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = 16;
    poolInfo.poolSizeCount = 3;
    poolInfo.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool(vk.device(), &poolInfo, nullptr, &descriptorPool_) != VK_SUCCESS) {
        VV_LOGE("VulkanComputeTracker: failed to create descriptor pool");
        shutdown();
        return false;
    }

    if (!ensureBuffers() || !ensurePipelines()) {
        VV_LOGE("VulkanComputeTracker: failed to initialize buffers/pipelines");
        shutdown();
        return false;
    }

    initialized_ = true;
    VV_LOGI("VulkanComputeTracker initialized (zero-AHardwareBuffer_lock GPU LK+NCC -> overlay SSBO)");
    return true;
}

void VulkanComputeTracker::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();

    destroyPyramids();
    destroyBuffers();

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

    hasPrevFrame_ = false;
    gpuOverlayActive_ = false;
    activeFaceCount_ = 0;
    lastSrcW_ = 0;
    lastSrcH_ = 0;
    initialized_ = false;
}

bool VulkanComputeTracker::ensureBuffers() {
    auto& vk = VulkanContext::instance();
    const VkMemoryPropertyFlags hostProps =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    if (trackStateBuffer_ == VK_NULL_HANDLE) {
        if (!vk.createBuffer(sizeof(GpuTrackStateSsbo), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             hostProps, trackStateBuffer_, trackStateMem_)) {
            return false;
        }
        void* mapped = nullptr;
        if (vkMapMemory(vk.device(), trackStateMem_, 0, sizeof(GpuTrackStateSsbo), 0, &mapped) != VK_SUCCESS) {
            return false;
        }
        trackStateMapped_ = static_cast<GpuTrackStateSsbo*>(mapped);
        std::memset(trackStateMapped_, 0, sizeof(GpuTrackStateSsbo));
    }

    if (overlayBuffer_ == VK_NULL_HANDLE) {
        if (!vk.createBuffer(sizeof(OverlaySsboData), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             hostProps, overlayBuffer_, overlayMem_)) {
            return false;
        }
        void* mapped = nullptr;
        if (vkMapMemory(vk.device(), overlayMem_, 0, sizeof(OverlaySsboData), 0, &mapped) != VK_SUCCESS) {
            return false;
        }
        overlayMapped_ = static_cast<OverlaySsboData*>(mapped);
        std::memset(overlayMapped_, 0, sizeof(OverlaySsboData));
    }

    return true;
}

void VulkanComputeTracker::destroyBuffers() {
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();
    if (dev != VK_NULL_HANDLE) {
        if (trackStateMapped_ != nullptr && trackStateMem_ != VK_NULL_HANDLE) {
            vkUnmapMemory(dev, trackStateMem_);
        }
        if (trackStateBuffer_ != VK_NULL_HANDLE) vkDestroyBuffer(dev, trackStateBuffer_, nullptr);
        if (trackStateMem_ != VK_NULL_HANDLE) vkFreeMemory(dev, trackStateMem_, nullptr);

        if (overlayMapped_ != nullptr && overlayMem_ != VK_NULL_HANDLE) {
            vkUnmapMemory(dev, overlayMem_);
        }
        if (overlayBuffer_ != VK_NULL_HANDLE) vkDestroyBuffer(dev, overlayBuffer_, nullptr);
        if (overlayMem_ != VK_NULL_HANDLE) vkFreeMemory(dev, overlayMem_, nullptr);
    }
    trackStateMapped_ = nullptr;
    trackStateBuffer_ = VK_NULL_HANDLE;
    trackStateMem_ = VK_NULL_HANDLE;
    overlayMapped_ = nullptr;
    overlayBuffer_ = VK_NULL_HANDLE;
    overlayMem_ = VK_NULL_HANDLE;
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
        pyramids_[0][0].image != VK_NULL_HANDLE && pyramids_[1][0].image != VK_NULL_HANDLE) {
        return true;
    }

    destroyPyramids();
    auto& vk = VulkanContext::instance();

    const uint32_t factor = (srcW > kMaxTrackerWidth)
        ? std::max(2u, (srcW + kMaxTrackerWidth - 1u) / kMaxTrackerWidth)
        : 1u;
    const uint32_t l0W = std::max(16u, srcW / factor);
    const uint32_t l0H = std::max(16u, srcH / factor);

    for (int p = 0; p < 2; ++p) {
        uint32_t w = l0W;
        uint32_t h = l0H;
        for (uint32_t lvl = 0; lvl < kTrackerPyramidLevels; ++lvl) {
            auto& node = pyramids_[static_cast<size_t>(p)][lvl];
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
    hasPrevFrame_ = false;
    return true;
}

void VulkanComputeTracker::destroyPyramids() {
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();
    for (auto& pyr : pyramids_) {
        for (auto& node : pyr) {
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

bool VulkanComputeTracker::executePassLocked(
    AHardwareBuffer* rgbaAhwb, uint32_t mode, uint32_t faceCount, bool usePrevPyramid) {
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();

    VulkanContext::ImportedAhwbImage srcImg{};
    if (!vk.importAhwbImage(rgbaAhwb, VK_IMAGE_USAGE_SAMPLED_BIT, true, srcImg)) {
        return false;
    }

    std::array<VkDescriptorSet, kTrackerPyramidLevels> dsSets{};
    VkDescriptorSet trackSet = VK_NULL_HANDLE;
    auto freeSets = [&]() {
        for (auto s : dsSets) {
            if (s != VK_NULL_HANDLE) vkFreeDescriptorSets(dev, descriptorPool_, 1, &s);
        }
        if (trackSet != VK_NULL_HANDLE) vkFreeDescriptorSets(dev, descriptorPool_, 1, &trackSet);
    };

    for (uint32_t lvl = 0; lvl < kTrackerPyramidLevels; ++lvl) {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr,
                                        descriptorPool_, 1, &downsampleDsl_};
        if (vkAllocateDescriptorSets(dev, &ai, &dsSets[lvl]) != VK_SUCCESS) {
            freeSets();
            vk.destroyImportedAhwbImage(srcImg);
            return false;
        }
    }
    {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr,
                                        descriptorPool_, 1, &trackDsl_};
        if (vkAllocateDescriptorSets(dev, &ai, &trackSet) != VK_SUCCESS) {
            freeSets();
            vk.destroyImportedAhwbImage(srcImg);
            return false;
        }
    }

    VkCommandBuffer cmd = vk.beginSingleTimeCommand();
    if (cmd == VK_NULL_HANDLE) {
        freeSets();
        vk.destroyImportedAhwbImage(srcImg);
        return false;
    }

    auto& currPyr = pyramids_[static_cast<size_t>(currIdx_)];
    auto& prevPyr = usePrevPyramid ? pyramids_[static_cast<size_t>(prevIdx_)] : currPyr;

    vk.recordImageBarrier(cmd, srcImg.image,
                          srcImg.currentLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    for (uint32_t lvl = 0; lvl < kTrackerPyramidLevels; ++lvl) {
        auto& dst = currPyr[lvl];
        vk.recordImageBarrier(cmd, dst.image,
                              dst.layout, VK_IMAGE_LAYOUT_GENERAL,
                              VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        dst.layout = VK_IMAGE_LAYOUT_GENERAL;

        VkSampler inSampler = (lvl == 0) ? srcImg.sampler : nearestSampler_;
        VkImageView inView = (lvl == 0) ? srcImg.view : currPyr[lvl - 1].view;
        VkDescriptorImageInfo srcInfo{inSampler, inView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo dstInfo{VK_NULL_HANDLE, dst.view, VK_IMAGE_LAYOUT_GENERAL};

        VkWriteDescriptorSet writes[2]{};
        writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dsSets[lvl], 0, 0, 1,
                     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &srcInfo, nullptr, nullptr};
        writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dsSets[lvl], 1, 0, 1,
                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dstInfo, nullptr, nullptr};
        vkUpdateDescriptorSets(dev, 2, writes, 0, nullptr);

        DownsamplePushConstants pc{dst.width, dst.height, (lvl == 0) ? 1u : 0u, 0u};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, downsamplePipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, downsampleLayout_, 0, 1, &dsSets[lvl], 0, nullptr);
        vkCmdPushConstants(cmd, downsampleLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, divUp(dst.width, 16u), divUp(dst.height, 16u), 1);

        vk.recordImageBarrier(cmd, dst.image,
                              VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        dst.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    VkDescriptorImageInfo imgInfos[6]{};
    for (uint32_t lvl = 0; lvl < kTrackerPyramidLevels; ++lvl) {
        imgInfos[lvl] = {nearestSampler_, prevPyr[lvl].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        imgInfos[lvl + 3] = {nearestSampler_, currPyr[lvl].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    VkDescriptorBufferInfo trackInfo{trackStateBuffer_, 0, sizeof(GpuTrackStateSsbo)};
    VkDescriptorBufferInfo overlayInfo{overlayBuffer_, 0, sizeof(OverlaySsboData)};
    VkWriteDescriptorSet trWrites[8]{};
    for (uint32_t i = 0; i < 6; ++i) {
        trWrites[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, trackSet, i, 0, 1,
                       VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &imgInfos[i], nullptr, nullptr};
    }
    trWrites[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, trackSet, 6, 0, 1,
                   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &trackInfo, nullptr};
    trWrites[7] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, trackSet, 7, 0, 1,
                   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &overlayInfo, nullptr};
    vkUpdateDescriptorSets(dev, 8, trWrites, 0, nullptr);

    trackStateMapped_->count = faceCount;
    trackStateMapped_->mode = mode;

    TrackPushConstants tpc{
        static_cast<int32_t>(currPyr[0].width), static_cast<int32_t>(currPyr[0].height),
        static_cast<int32_t>(currPyr[1].width), static_cast<int32_t>(currPyr[1].height),
        static_cast<int32_t>(currPyr[2].width), static_cast<int32_t>(currPyr[2].height),
        static_cast<int32_t>(kTrackerPyramidLevels), 0
    };
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, trackPipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, trackLayout_, 0, 1, &trackSet, 0, nullptr);
    vkCmdPushConstants(cmd, trackLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(tpc), &tpc);
    vkCmdDispatch(cmd, faceCount, 1, 1);

    const bool submitted = vk.endAndSubmitSingleTimeCommand(cmd, nullptr);
    freeSets();
    vk.destroyImportedAhwbImage(srcImg);
    return submitted;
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

    const uint32_t count = std::min<uint32_t>(static_cast<uint32_t>(boxes.size()), kMaxOverlayBoxes);
    if (count == 0) {
        activeFaceCount_ = 0;
        gpuOverlayActive_ = false;
        hasPrevFrame_ = false;
        if (overlayMapped_) {
            std::memset(overlayMapped_, 0, sizeof(OverlaySsboData));
        }
        return true;
    }

    trackStateMapped_->activeOutCount = count;
    trackStateMapped_->pad = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        auto& tr = trackStateMapped_->tracks[i];
        std::memcpy(tr.rectNorm, boxes[i].rectNorm, sizeof(float) * 4);
        std::memcpy(tr.color, boxes[i].color, sizeof(float) * 4);
        std::memcpy(tr.params, boxes[i].params, sizeof(float) * 4);
        tr.meta[0] = 1.0f;
        tr.meta[1] = 1.0f;
        tr.meta[2] = 16.0f;
        tr.meta[3] = 0.0f;
        std::memcpy(tr.landmarks, boxes[i].landmarks, sizeof(tr.landmarks));
    }

    if (!executePassLocked(rgbaAhwb, /*mode=*/0u, count, /*usePrevPyramid=*/false)) {
        hasPrevFrame_ = false;
        gpuOverlayActive_ = false;
        return false;
    }

    std::swap(prevIdx_, currIdx_);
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
        hasPrevFrame_ = false;
        gpuOverlayActive_ = false;
        activeFaceCount_ = 0;
        return false;
    }

    const auto tStart = std::chrono::steady_clock::now();
    const bool submitted = executePassLocked(rgbaAhwb, /*mode=*/1u, activeFaceCount_, /*usePrevPyramid=*/true);
    const float elapsedMs = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - tStart).count();
    VulkanContext::instance().recordStageSample(PipelineStage::POSTPROCESS, elapsedMs);

    if (!submitted) {
        hasPrevFrame_ = false;
        gpuOverlayActive_ = false;
        activeFaceCount_ = 0;
        return false;
    }

    const float imgW = static_cast<float>(desc.width);
    const float imgH = static_cast<float>(desc.height);
    uint32_t aliveCount = 0;
    outResults.reserve(activeFaceCount_);
    for (uint32_t i = 0; i < activeFaceCount_; ++i) {
        const auto& tr = trackStateMapped_->tracks[i];
        if (tr.meta[1] < 0.5f) {
            continue;
        }
        ++aliveCount;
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
        outResults.push_back(d);
    }

    if (aliveCount < activeFaceCount_) {
        // Trigger immediate re-detection if any tracked face lost lock or fell below NCC 0.40
        activeFaceCount_ = 0;
        gpuOverlayActive_ = false;
        hasPrevFrame_ = false;
        outResults.clear();
        return false;
    }

    std::swap(prevIdx_, currIdx_);
    gpuOverlayActive_ = true;
    return true;
}

void VulkanComputeTracker::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    hasPrevFrame_ = false;
    gpuOverlayActive_ = false;
    activeFaceCount_ = 0;
    if (overlayMapped_) {
        std::memset(overlayMapped_, 0, sizeof(OverlaySsboData));
    }
}

bool VulkanComputeTracker::copyLatestGpuOverlay(OverlaySsboData& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!gpuOverlayActive_ || !overlayMapped_) {
        return false;
    }
    std::memcpy(&out, overlayMapped_, sizeof(OverlaySsboData));
    return true;
}

}  // namespace vulkan_vision
