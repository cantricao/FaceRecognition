#include "AhwbPipelineBuffers.h"
#include "Log.h"
#include "camera_yuv_to_rgba_spv.h"
#include "preprocess_litert_blob_spv.h"

#include <chrono>
#include <cstring>

namespace vulkan_vision {

namespace {
struct YuvPushConstants {
    uint32_t outWidth;
    uint32_t outHeight;
    uint32_t rotationDegrees;
    uint32_t mirrorHorizontal;
};

struct BlobPushConstants {
    uint32_t dstW;
    uint32_t dstH;
    float mean;
    float invScale;
    float cropX;
    float cropY;
    float cropW;
    float cropH;
};

uint32_t divCeil(uint32_t n, uint32_t d) {
    return (n + d - 1u) / d;
}
}  // namespace

AhwbPipelineBuffers& AhwbPipelineBuffers::instance() {
    static AhwbPipelineBuffers inst;
    return inst;
}

AHardwareBuffer* AhwbPipelineBuffers::allocateRgbaAhwb(
    uint32_t width, uint32_t height, bool gpuColorOutput) {
    AHardwareBuffer_Desc desc{};
    desc.width = width;
    desc.height = height;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    desc.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                 AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
    if (gpuColorOutput) {
        desc.usage |= AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT;
    }
    AHardwareBuffer* buffer = nullptr;
    if (AHardwareBuffer_allocate(&desc, &buffer) != 0 || !buffer) {
        VV_LOGE("AHardwareBuffer_allocate RGBA(%ux%u) failed", width, height);
        return nullptr;
    }
    return buffer;
}

bool AhwbPipelineBuffers::initialize() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) {
        return true;
    }
    auto& vk = VulkanContext::instance();
    if (!vk.initialize()) {
        return false;
    }

    VkDescriptorPoolSize poolSizes[2]{};
    poolSizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    poolSizes[0].descriptorCount = 16;
    poolSizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    poolSizes[1].descriptorCount = 8;

    VkDescriptorPoolSize allSizes[3]{};
    allSizes[0] = poolSizes[0];
    allSizes[1] = poolSizes[1];
    allSizes[2].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    allSizes[2].descriptorCount = 8;

    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = 16;
    poolInfo.poolSizeCount = 3;
    poolInfo.pPoolSizes = allSizes;
    if (vkCreateDescriptorPool(vk.device(), &poolInfo, nullptr, &descriptorPool_) != VK_SUCCESS) {
        VV_LOGE("Failed to create AhwbPipelineBuffers descriptor pool");
        return false;
    }

    yuvShader_ = vk.createShaderModule(
        shaders::kCameraYuvToRgbaSpv, shaders::kCameraYuvToRgbaSpvSizeBytes);
    blobShader_ = vk.createShaderModule(
        shaders::kPreprocessLitertBlobSpv, shaders::kPreprocessLitertBlobSpvSizeBytes);
    if (yuvShader_ == VK_NULL_HANDLE || blobShader_ == VK_NULL_HANDLE) {
        shutdown();
        return false;
    }

    if (!ensureBlobPipeline()) {
        shutdown();
        return false;
    }

    initialized_ = true;
    VV_LOGI("AhwbPipelineBuffers initialized");
    return true;
}

void AhwbPipelineBuffers::shutdown() {
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();
    if (dev != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> qlock(vk.queueMutex());
        vkDeviceWaitIdle(dev);
        for (auto& [_, slot] : blobSlots_) {
            destroyBlobSlot(slot);
        }
        blobSlots_.clear();
        destroyRing();
        destroyYuvStaging();
        for (auto& [_, fp] : yuvPipelines_) {
            if (fp.pipeline != VK_NULL_HANDLE) vkDestroyPipeline(dev, fp.pipeline, nullptr);
            if (fp.layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, fp.layout, nullptr);
            if (fp.dsl != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, fp.dsl, nullptr);
            if (fp.immutableSampler != VK_NULL_HANDLE) vkDestroySampler(dev, fp.immutableSampler, nullptr);
            if (fp.ycbcr != VK_NULL_HANDLE && vk.vkDestroySamplerYcbcrConversionKHR) {
                vk.vkDestroySamplerYcbcrConversionKHR(dev, fp.ycbcr, nullptr);
            }
        }
        yuvPipelines_.clear();
        if (blobPipeline_ != VK_NULL_HANDLE) {
            vkDestroyPipeline(dev, blobPipeline_, nullptr);
            blobPipeline_ = VK_NULL_HANDLE;
        }
        if (blobLayout_ != VK_NULL_HANDLE) {
            vkDestroyPipelineLayout(dev, blobLayout_, nullptr);
            blobLayout_ = VK_NULL_HANDLE;
        }
        if (blobDsl_ != VK_NULL_HANDLE) {
            vkDestroyDescriptorSetLayout(dev, blobDsl_, nullptr);
            blobDsl_ = VK_NULL_HANDLE;
        }
        if (yuvShader_ != VK_NULL_HANDLE) {
            vkDestroyShaderModule(dev, yuvShader_, nullptr);
            yuvShader_ = VK_NULL_HANDLE;
        }
        if (blobShader_ != VK_NULL_HANDLE) {
            vkDestroyShaderModule(dev, blobShader_, nullptr);
            blobShader_ = VK_NULL_HANDLE;
        }
        if (descriptorPool_ != VK_NULL_HANDLE) {
            vkDestroyDescriptorPool(dev, descriptorPool_, nullptr);
            descriptorPool_ = VK_NULL_HANDLE;
        }
    }
    initialized_ = false;
}

void AhwbPipelineBuffers::destroyYuvStaging() {
    VkDevice dev = VulkanContext::instance().device();
    if (dev != VK_NULL_HANDLE) {
        if (stagingView_ != VK_NULL_HANDLE) vkDestroyImageView(dev, stagingView_, nullptr);
        if (stagingImage_ != VK_NULL_HANDLE) vkDestroyImage(dev, stagingImage_, nullptr);
        if (stagingMem_ != VK_NULL_HANDLE) vkFreeMemory(dev, stagingMem_, nullptr);
    }
    stagingView_ = VK_NULL_HANDLE;
    stagingImage_ = VK_NULL_HANDLE;
    stagingMem_ = VK_NULL_HANDLE;
    stagingW_ = stagingH_ = 0;
}

void AhwbPipelineBuffers::destroyRing() {
    auto& vk = VulkanContext::instance();
    for (auto& slot : ring_) {
        vk.destroyImportedAhwbImage(slot);
    }
    ringW_ = ringH_ = 0;
}

void AhwbPipelineBuffers::destroyBlobSlot(BlobSlot& slot) {
    VulkanContext::instance().destroyImportedAhwbBuffer(slot.imported);
    slot = BlobSlot{};
}

bool AhwbPipelineBuffers::ensureYuvStagingSize(uint32_t width, uint32_t height) {
    if (stagingImage_ != VK_NULL_HANDLE && stagingW_ == width && stagingH_ == height) {
        return true;
    }
    destroyYuvStaging();
    auto& vk = VulkanContext::instance();
    if (!vk.createDeviceLocalImage(
            width, height, VK_FORMAT_R8G8B8A8_UNORM,
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            stagingImage_, stagingMem_, stagingView_)) {
        VV_LOGE("Failed to create YUV staging image %ux%u", width, height);
        return false;
    }
    stagingW_ = width;
    stagingH_ = height;
    return true;
}

bool AhwbPipelineBuffers::ensureRingSize(uint32_t width, uint32_t height) {
    if (ring_[0].ahwb != nullptr && ringW_ == width && ringH_ == height) {
        return true;
    }
    destroyRing();
    auto& vk = VulkanContext::instance();
    for (size_t i = 0; i < kRingSize; ++i) {
        AHardwareBuffer* hb = allocateRgbaAhwb(width, height, /*gpuColorOutput=*/false);
        if (!hb) {
            destroyRing();
            return false;
        }
        bool ok = vk.importAhwbImage(
            hb, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            /*createSamplingResources=*/false, ring_[i]);
        AHardwareBuffer_release(hb); // importAhwbImage retains its own reference
        if (!ok) {
            destroyRing();
            return false;
        }
    }
    ringW_ = width;
    ringH_ = height;
    ringIndex_ = 0;
    return true;
}

AhwbPipelineBuffers::FormatPipeline* AhwbPipelineBuffers::getOrCreateYuvPipeline(
    const VulkanContext::ImportedAhwbImage& src) {
    const uint64_t key = src.externalFormat != 0
        ? (src.externalFormat | (1ULL << 63))
        : static_cast<uint64_t>(src.format);
    auto it = yuvPipelines_.find(key);
    if (it != yuvPipelines_.end()) {
        return &it->second;
    }

    auto& vk = VulkanContext::instance();
    FormatPipeline fp{};

    VkSamplerYcbcrConversionCreateInfo ycbcrInfo{};
    VkExternalFormatANDROID extFmt{};
    if (src.externalFormat != 0 && vk.vkCreateSamplerYcbcrConversionKHR) {
        // Re-query properties from the AHardwareBuffer to build an immutable pipeline sampler
        VkAndroidHardwareBufferFormatPropertiesANDROID fmtProps{};
        fmtProps.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
        VkAndroidHardwareBufferPropertiesANDROID ahwbProps{};
        ahwbProps.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
        ahwbProps.pNext = &fmtProps;
        if (vk.vkGetAndroidHardwareBufferPropertiesANDROID(vk.device(), src.ahwb, &ahwbProps) == VK_SUCCESS) {
            extFmt.sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID;
            extFmt.externalFormat = fmtProps.externalFormat;
            ycbcrInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO;
            ycbcrInfo.pNext = &extFmt;
            ycbcrInfo.format = VK_FORMAT_UNDEFINED;
            ycbcrInfo.ycbcrModel = fmtProps.suggestedYcbcrModel;
            ycbcrInfo.ycbcrRange = fmtProps.suggestedYcbcrRange;
            ycbcrInfo.components = fmtProps.samplerYcbcrConversionComponents;
            ycbcrInfo.xChromaOffset = fmtProps.suggestedXChromaOffset;
            ycbcrInfo.yChromaOffset = fmtProps.suggestedYChromaOffset;
            ycbcrInfo.chromaFilter = VK_FILTER_LINEAR;
            vk.vkCreateSamplerYcbcrConversionKHR(vk.device(), &ycbcrInfo, nullptr, &fp.ycbcr);
        }
    }

    VkSamplerYcbcrConversionInfo convInfo{};
    convInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
    convInfo.conversion = fp.ycbcr;

    VkSamplerCreateInfo samplerInfo{};
    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samplerInfo.pNext = (fp.ycbcr != VK_NULL_HANDLE) ? &convInfo : nullptr;
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.maxAnisotropy = 1.0f;
    if (vkCreateSampler(vk.device(), &samplerInfo, nullptr, &fp.immutableSampler) != VK_SUCCESS) {
        return nullptr;
    }

    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[0].pImmutableSamplers = &fp.immutableSampler;

    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    VkDescriptorSetLayoutCreateInfo dslInfo{};
    dslInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslInfo.bindingCount = 2;
    dslInfo.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(vk.device(), &dslInfo, nullptr, &fp.dsl) != VK_SUCCESS) {
        return nullptr;
    }

    VkPushConstantRange pcRange{};
    pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcRange.offset = 0;
    pcRange.size = sizeof(YuvPushConstants);

    VkPipelineLayoutCreateInfo plInfo{};
    plInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plInfo.setLayoutCount = 1;
    plInfo.pSetLayouts = &fp.dsl;
    plInfo.pushConstantRangeCount = 1;
    plInfo.pPushConstantRanges = &pcRange;
    if (vkCreatePipelineLayout(vk.device(), &plInfo, nullptr, &fp.layout) != VK_SUCCESS) {
        return nullptr;
    }

    VkComputePipelineCreateInfo pipeInfo{};
    pipeInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipeInfo.layout = fp.layout;
    pipeInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipeInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeInfo.stage.module = yuvShader_;
    pipeInfo.stage.pName = "main";
    if (vkCreateComputePipelines(vk.device(), VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &fp.pipeline) != VK_SUCCESS) {
        return nullptr;
    }

    auto [inserted, _] = yuvPipelines_.emplace(key, fp);
    return &inserted->second;
}

bool AhwbPipelineBuffers::ensureBlobPipeline() {
    auto& vk = VulkanContext::instance();
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    VkDescriptorSetLayoutCreateInfo dslInfo{};
    dslInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslInfo.bindingCount = 2;
    dslInfo.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(vk.device(), &dslInfo, nullptr, &blobDsl_) != VK_SUCCESS) {
        return false;
    }

    VkPushConstantRange pcRange{};
    pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcRange.offset = 0;
    pcRange.size = sizeof(BlobPushConstants);

    VkPipelineLayoutCreateInfo plInfo{};
    plInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plInfo.setLayoutCount = 1;
    plInfo.pSetLayouts = &blobDsl_;
    plInfo.pushConstantRangeCount = 1;
    plInfo.pPushConstantRanges = &pcRange;
    if (vkCreatePipelineLayout(vk.device(), &plInfo, nullptr, &blobLayout_) != VK_SUCCESS) {
        return false;
    }

    VkComputePipelineCreateInfo pipeInfo{};
    pipeInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipeInfo.layout = blobLayout_;
    pipeInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipeInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeInfo.stage.module = blobShader_;
    pipeInfo.stage.pName = "main";
    return vkCreateComputePipelines(
        vk.device(), VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &blobPipeline_) == VK_SUCCESS;
}

AhwbPipelineBuffers::BlobSlot* AhwbPipelineBuffers::getOrCreateBlobSlot(uint32_t dstW, uint32_t dstH) {
    const uint64_t key = (static_cast<uint64_t>(dstW) << 32) | dstH;
    auto it = blobSlots_.find(key);
    if (it != blobSlots_.end()) {
        return &it->second;
    }

    const size_t bytes = static_cast<size_t>(dstW) * dstH * 3 * sizeof(float);
    AHardwareBuffer_Desc desc{};
    desc.width = static_cast<uint32_t>(bytes);
    desc.height = 1;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
    desc.usage = AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER |
                 AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                 AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
    AHardwareBuffer* hb = nullptr;
    if (AHardwareBuffer_allocate(&desc, &hb) != 0 || !hb) {
        VV_LOGE("AHardwareBuffer_allocate BLOB(%zu) failed", bytes);
        return nullptr;
    }

    BlobSlot slot{};
    slot.width = dstW;
    slot.height = dstH;
    slot.byteSize = bytes;
    const bool ok = VulkanContext::instance().importAhwbBlobBuffer(
        hb, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, slot.imported);
    AHardwareBuffer_release(hb);
    if (!ok) {
        VV_LOGE("importAhwbBlobBuffer failed for %ux%u", dstW, dstH);
        return nullptr;
    }
    auto [inserted, _] = blobSlots_.emplace(key, slot);
    return &inserted->second;
}

AHardwareBuffer* AhwbPipelineBuffers::convertCameraAhwbToUprightRgba(
    AHardwareBuffer* srcAhwb,
    uint32_t rotationDegrees,
    bool mirrorHorizontal,
    uint32_t* outWidth,
    uint32_t* outHeight) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!srcAhwb || !initialized_) {
        return nullptr;
    }
    auto& vk = VulkanContext::instance();
    AHardwareBuffer_Desc srcDesc{};
    AHardwareBuffer_describe(srcAhwb, &srcDesc);
    const uint32_t rot = rotationDegrees % 360u;
    const bool rotated = (rot == 90u || rot == 270u);
    const uint32_t dstW = rotated ? srcDesc.height : srcDesc.width;
    const uint32_t dstH = rotated ? srcDesc.width : srcDesc.height;

    if (!ensureYuvStagingSize(dstW, dstH) || !ensureRingSize(dstW, dstH)) {
        return nullptr;
    }

    VulkanContext::ImportedAhwbImage srcImg{};
    if (!vk.importAhwbImage(srcAhwb, VK_IMAGE_USAGE_SAMPLED_BIT, /*createSamplingResources=*/false, srcImg)) {
        return nullptr;
    }

    FormatPipeline* fp = getOrCreateYuvPipeline(srcImg);
    if (!fp) {
        vk.destroyImportedAhwbImage(srcImg);
        return nullptr;
    }

    // Create an image view compatible with the pipeline's immutable YCbCr conversion if external
    VkImageView srcView = srcImg.view;
    VkImageView externalView = VK_NULL_HANDLE;
    if (fp->ycbcr != VK_NULL_HANDLE) {
        VkSamplerYcbcrConversionInfo convInfo{};
        convInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
        convInfo.conversion = fp->ycbcr;
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.pNext = &convInfo;
        viewInfo.image = srcImg.image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = VK_FORMAT_UNDEFINED;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(vk.device(), &viewInfo, nullptr, &externalView) == VK_SUCCESS) {
            srcView = externalView;
        }
    }

    VkDescriptorSetAllocateInfo dsAlloc{};
    dsAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsAlloc.descriptorPool = descriptorPool_;
    dsAlloc.descriptorSetCount = 1;
    dsAlloc.pSetLayouts = &fp->dsl;
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vk.device(), &dsAlloc, &ds) != VK_SUCCESS) {
        if (externalView != VK_NULL_HANDLE) vkDestroyImageView(vk.device(), externalView, nullptr);
        vk.destroyImportedAhwbImage(srcImg);
        return nullptr;
    }

    VkDescriptorImageInfo srcInfo{};
    srcInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    srcInfo.imageView = srcView;
    srcInfo.sampler = VK_NULL_HANDLE; // Immutable sampler in descriptor set layout

    VkDescriptorImageInfo dstInfo{};
    dstInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    dstInfo.imageView = stagingView_;

    VkWriteDescriptorSet writes[2]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = ds;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &srcInfo;

    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = ds;
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[1].pImageInfo = &dstInfo;
    vkUpdateDescriptorSets(vk.device(), 2, writes, 0, nullptr);

    auto& outSlot = ring_[ringIndex_];
    ringIndex_ = (ringIndex_ + 1) % kRingSize;

    const auto cpuStart = std::chrono::steady_clock::now();
    float gpuElapsedMs = -1.0f;
    {
        std::lock_guard<std::mutex> qlock(vk.queueMutex());
        VkCommandBuffer cmd = vk.beginSingleTimeCommand();
        if (cmd != VK_NULL_HANDLE) {
            VkQueryPool qpool = vk.createTimestampQueryPool(2);
            if (qpool != VK_NULL_HANDLE) {
                vkCmdResetQueryPool(cmd, qpool, 0, 2);
                vk.writeTimestamp(cmd, qpool, 0);
            }
            vk.recordImageBarrier(cmd, srcImg.image,
                                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  0, VK_ACCESS_SHADER_READ_BIT,
                                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            vk.recordImageBarrier(cmd, stagingImage_,
                                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                  0, VK_ACCESS_SHADER_WRITE_BIT,
                                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fp->pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fp->layout, 0, 1, &ds, 0, nullptr);
            YuvPushConstants pc{dstW, dstH, rot, mirrorHorizontal ? 1u : 0u};
            vkCmdPushConstants(cmd, fp->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cmd, divCeil(dstW, 16u), divCeil(dstH, 16u), 1);

            vk.recordImageBarrier(cmd, stagingImage_,
                                  VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            vk.recordImageBarrier(cmd, outSlot.image,
                                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

            VkImageCopy region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.extent = {dstW, dstH, 1};
            vkCmdCopyImage(cmd, stagingImage_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           outSlot.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

            vk.recordImageBarrier(cmd, outSlot.image,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

            if (qpool != VK_NULL_HANDLE) {
                vk.writeTimestamp(cmd, qpool, 1);
            }
            vk.endAndSubmitSingleTimeCommand(cmd, nullptr);
            if (qpool != VK_NULL_HANDLE) {
                gpuElapsedMs = vk.readGpuElapsedMs(qpool, 0, 1);
                vkDestroyQueryPool(vk.device(), qpool, nullptr);
            }
        }
    }
    const float cpuElapsedMs = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - cpuStart).count();
    vk.recordStageSample(PipelineStage::YUV_TO_RGBA, cpuElapsedMs, gpuElapsedMs);

    vkFreeDescriptorSets(vk.device(), descriptorPool_, 1, &ds);
    if (externalView != VK_NULL_HANDLE) vkDestroyImageView(vk.device(), externalView, nullptr);
    vk.destroyImportedAhwbImage(srcImg);

    if (outWidth) *outWidth = dstW;
    if (outHeight) *outHeight = dstH;
    return outSlot.ahwb;
}

PreprocessedBlobResult AhwbPipelineBuffers::preprocessRgbaToBlob(
    AHardwareBuffer* rgbaAhwb,
    uint32_t dstWidth,
    uint32_t dstHeight,
    float mean,
    float invScale,
    float cropX,
    float cropY,
    float cropW,
    float cropH) {
    PreprocessedBlobResult result{};
    std::lock_guard<std::mutex> lock(mutex_);
    if (!rgbaAhwb || !initialized_ || dstWidth == 0 || dstHeight == 0) {
        return result;
    }
    auto& vk = VulkanContext::instance();
    BlobSlot* slot = getOrCreateBlobSlot(dstWidth, dstHeight);
    if (!slot) {
        return result;
    }

    VulkanContext::ImportedAhwbImage srcImg{};
    if (!vk.importAhwbImage(rgbaAhwb, VK_IMAGE_USAGE_SAMPLED_BIT, /*createSamplingResources=*/true, srcImg)) {
        return result;
    }
    if (srcImg.sampler == VK_NULL_HANDLE || srcImg.externalFormat != 0) {
        vk.destroyImportedAhwbImage(srcImg);
        return result;
    }

    VkDescriptorSetAllocateInfo dsAlloc{};
    dsAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsAlloc.descriptorPool = descriptorPool_;
    dsAlloc.descriptorSetCount = 1;
    dsAlloc.pSetLayouts = &blobDsl_;
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vk.device(), &dsAlloc, &ds) != VK_SUCCESS) {
        vk.destroyImportedAhwbImage(srcImg);
        return result;
    }

    VkDescriptorImageInfo imgInfo{};
    imgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    imgInfo.imageView = srcImg.view;
    imgInfo.sampler = srcImg.sampler;

    VkDescriptorBufferInfo bufInfo{};
    bufInfo.buffer = slot->imported.buffer;
    bufInfo.offset = 0;
    bufInfo.range = slot->byteSize;

    VkWriteDescriptorSet writes[2]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = ds;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &imgInfo;

    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = ds;
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &bufInfo;
    vkUpdateDescriptorSets(vk.device(), 2, writes, 0, nullptr);

    int syncFd = -1;
    bool submitted = false;
    const auto cpuStart = std::chrono::steady_clock::now();
    float gpuElapsedMs = -1.0f;
    {
        std::lock_guard<std::mutex> qlock(vk.queueMutex());
        VkCommandBuffer cmd = vk.beginSingleTimeCommand();
        if (cmd != VK_NULL_HANDLE) {
            VkQueryPool qpool = vk.createTimestampQueryPool(2);
            if (qpool != VK_NULL_HANDLE) {
                vkCmdResetQueryPool(cmd, qpool, 0, 2);
                vk.writeTimestamp(cmd, qpool, 0);
            }
            vk.recordImageBarrier(cmd, srcImg.image,
                                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  0, VK_ACCESS_SHADER_READ_BIT,
                                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, blobPipeline_);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, blobLayout_, 0, 1, &ds, 0, nullptr);
            BlobPushConstants pc{dstWidth, dstHeight, mean, invScale, cropX, cropY, cropW, cropH};
            vkCmdPushConstants(cmd, blobLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cmd, divCeil(dstWidth, 16u), divCeil(dstHeight, 16u), 1);

            vk.recordBufferBarrier(cmd, slot->imported.buffer, slot->byteSize,
                                   VK_ACCESS_SHADER_WRITE_BIT,
                                   VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_HOST_READ_BIT,
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            if (qpool != VK_NULL_HANDLE) {
                vk.writeTimestamp(cmd, qpool, 1);
            }
            submitted = vk.endAndSubmitSingleTimeCommand(cmd, &syncFd);
            if (qpool != VK_NULL_HANDLE) {
                gpuElapsedMs = vk.readGpuElapsedMs(qpool, 0, 1);
                vkDestroyQueryPool(vk.device(), qpool, nullptr);
            }
        }
    }
    const float cpuElapsedMs = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - cpuStart).count();
    vk.recordStageSample(PipelineStage::PREPROCESS_BLOB, cpuElapsedMs, gpuElapsedMs);

    vkFreeDescriptorSets(vk.device(), descriptorPool_, 1, &ds);
    vk.destroyImportedAhwbImage(srcImg);

    if (submitted) {
        result.blobAhwb = slot->imported.ahwb;
        result.syncFenceFd = syncFd;
    }
    return result;
}

}  // namespace vulkan_vision
