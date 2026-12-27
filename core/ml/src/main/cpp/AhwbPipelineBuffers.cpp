#include "AhwbPipelineBuffers.h"
#include "Log.h"
#include "camera_yuv_to_rgba_spv.h"
#include "preprocess_external_yuv_to_tensor_spv.h"
#include "preprocess_litert_blob_quant_spv.h"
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

struct BlobQuantPushConstants {
    uint32_t dstW;
    uint32_t dstH;
    float mean;
    float invScale;
    float cropX;
    float cropY;
    float cropW;
    float cropH;
    float quantScale;
    float quantZeroPoint;
    uint32_t pad0;
    uint32_t pad1;
};

struct FusedYuvBlobPushConstants {
    uint32_t dstW;
    uint32_t dstH;
    uint32_t rotationDegrees;
    uint32_t mirrorHorizontal;
    float mean;
    float invScale;
    float cropX;
    float cropY;
    float cropW;
    float cropH;
    float quantScale;
    float quantZeroPoint;
};

inline uint32_t divCeil(uint32_t n, uint32_t d) {
    return (n + d - 1u) / d;
}

inline uint32_t elementModeIndex(TensorElementMode mode) {
    const uint32_t idx = static_cast<uint32_t>(mode);
    return (idx <= 2u) ? idx : 0u;
}

inline size_t blobByteSizeFor(uint32_t dstW, uint32_t dstH, TensorElementMode mode) {
    const size_t elems = static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 3u;
    if (mode == TensorElementMode::FP32) {
        return elems * sizeof(float);
    }
    // Align up to 4 bytes so packed uint32_t word stores in Vulkan never overrun.
    return (elems + 3u) & ~static_cast<size_t>(3u);
}

inline uint32_t dispatchGroupsFor(uint32_t dstW, uint32_t dstH, TensorElementMode mode) {
    const uint32_t totalPixels = dstW * dstH;
    if (mode == TensorElementMode::FP32) {
        return divCeil(totalPixels, 256u);
    }
    const uint32_t totalWords = (totalPixels * 3u + 3u) / 4u;
    return divCeil(totalWords, 256u);
}

inline uint64_t makeBlobSlotKey(uint32_t dstW, uint32_t dstH, TensorElementMode mode) {
    // Pack mode (2 bits) + width (31 bits) + height (31 bits)
    return (static_cast<uint64_t>(elementModeIndex(mode)) << 62) |
           (static_cast<uint64_t>(dstW & 0x7FFFFFFFu) << 31) |
           static_cast<uint64_t>(dstH & 0x7FFFFFFFu);
}

inline uint64_t makeFormatKey(const VulkanContext::ImportedAhwbImage& src) {
    return src.externalFormat != 0
        ? (src.externalFormat | (1ULL << 63))
        : static_cast<uint64_t>(src.format);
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

    VkDescriptorPoolSize allSizes[3]{};
    allSizes[0] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 24};
    allSizes[1] = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8};
    allSizes[2] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16};

    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = 24;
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
    blobQuantShader_ = vk.createShaderModule(
        shaders::kPreprocessLitertBlobQuantSpv, shaders::kPreprocessLitertBlobQuantSpvSizeBytes);
    fusedYuvBlobShader_ = vk.createShaderModule(
        shaders::kPreprocessExternalYuvToTensorSpv, shaders::kPreprocessExternalYuvToTensorSpvSizeBytes);
    if (yuvShader_ == VK_NULL_HANDLE || blobQuantShader_ == VK_NULL_HANDLE ||
        fusedYuvBlobShader_ == VK_NULL_HANDLE) {
        shutdown();
        return false;
    }

    if (!ensureBlobPipelines()) {
        shutdown();
        return false;
    }

    initialized_ = true;
    VV_LOGI("AhwbPipelineBuffers initialized (fused YUV->FP32/UINT8/INT8 enabled)");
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
        auto destroyFormatMap = [&](std::unordered_map<uint64_t, FormatPipeline>& map) {
            for (auto& [_, fp] : map) {
                if (fp.pipeline != VK_NULL_HANDLE) vkDestroyPipeline(dev, fp.pipeline, nullptr);
                if (fp.layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, fp.layout, nullptr);
                if (fp.dsl != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, fp.dsl, nullptr);
                if (fp.immutableSampler != VK_NULL_HANDLE) vkDestroySampler(dev, fp.immutableSampler, nullptr);
                if (fp.ycbcr != VK_NULL_HANDLE && vk.vkDestroySamplerYcbcrConversionKHR) {
                    vk.vkDestroySamplerYcbcrConversionKHR(dev, fp.ycbcr, nullptr);
                }
            }
            map.clear();
        };
        destroyFormatMap(yuvPipelines_);
        destroyFormatMap(fusedYuvBlobPipelines_);
        for (auto& pipe : blobQuantPipelines_) {
            if (pipe != VK_NULL_HANDLE) {
                vkDestroyPipeline(dev, pipe, nullptr);
                pipe = VK_NULL_HANDLE;
            }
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
        if (blobQuantShader_ != VK_NULL_HANDLE) {
            vkDestroyShaderModule(dev, blobQuantShader_, nullptr);
            blobQuantShader_ = VK_NULL_HANDLE;
        }
        if (fusedYuvBlobShader_ != VK_NULL_HANDLE) {
            vkDestroyShaderModule(dev, fusedYuvBlobShader_, nullptr);
            fusedYuvBlobShader_ = VK_NULL_HANDLE;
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
    const uint64_t key = makeFormatKey(src);
    auto it = yuvPipelines_.find(key);
    if (it != yuvPipelines_.end()) {
        return &it->second;
    }

    auto& vk = VulkanContext::instance();
    FormatPipeline fp{};

    VkSamplerYcbcrConversionCreateInfo ycbcrInfo{};
    VkExternalFormatANDROID extFmt{};
    if (src.externalFormat != 0 && vk.vkCreateSamplerYcbcrConversionKHR) {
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
    bindings[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &fp.immutableSampler};
    bindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo dslInfo{};
    dslInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslInfo.bindingCount = 2;
    dslInfo.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(vk.device(), &dslInfo, nullptr, &fp.dsl) != VK_SUCCESS) {
        return nullptr;
    }

    VkPushConstantRange pcRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(YuvPushConstants)};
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

AhwbPipelineBuffers::FormatPipeline* AhwbPipelineBuffers::getOrCreateFusedYuvBlobPipeline(
    const VulkanContext::ImportedAhwbImage& src, TensorElementMode elemMode) {
    const uint32_t modeIdx = elementModeIndex(elemMode);
    const uint64_t fmtKey = makeFormatKey(src);
    const uint64_t key = fmtKey ^ (static_cast<uint64_t>(modeIdx) * 0x9E3779B97F4A7C15ULL);
    auto it = fusedYuvBlobPipelines_.find(key);
    if (it != fusedYuvBlobPipelines_.end()) {
        return &it->second;
    }

    auto& vk = VulkanContext::instance();
    FormatPipeline fp{};

    VkExternalFormatANDROID extFmt{};
    if (src.externalFormat != 0 && vk.vkCreateSamplerYcbcrConversionKHR) {
        VkAndroidHardwareBufferFormatPropertiesANDROID fmtProps{};
        fmtProps.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
        VkAndroidHardwareBufferPropertiesANDROID ahwbProps{};
        ahwbProps.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
        ahwbProps.pNext = &fmtProps;
        if (vk.vkGetAndroidHardwareBufferPropertiesANDROID(vk.device(), src.ahwb, &ahwbProps) == VK_SUCCESS) {
            extFmt.sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID;
            extFmt.externalFormat = fmtProps.externalFormat;
            VkSamplerYcbcrConversionCreateInfo ycbcrInfo{};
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
    bindings[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &fp.immutableSampler};
    bindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo dslInfo{};
    dslInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslInfo.bindingCount = 2;
    dslInfo.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(vk.device(), &dslInfo, nullptr, &fp.dsl) != VK_SUCCESS) {
        return nullptr;
    }

    VkPushConstantRange pcRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FusedYuvBlobPushConstants)};
    VkPipelineLayoutCreateInfo plInfo{};
    plInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plInfo.setLayoutCount = 1;
    plInfo.pSetLayouts = &fp.dsl;
    plInfo.pushConstantRangeCount = 1;
    plInfo.pPushConstantRanges = &pcRange;
    if (vkCreatePipelineLayout(vk.device(), &plInfo, nullptr, &fp.layout) != VK_SUCCESS) {
        return nullptr;
    }

    VkSpecializationMapEntry specEntry{0, 0, sizeof(uint32_t)};
    VkSpecializationInfo specInfo{1, &specEntry, sizeof(uint32_t), &modeIdx};

    VkComputePipelineCreateInfo pipeInfo{};
    pipeInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipeInfo.layout = fp.layout;
    pipeInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipeInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeInfo.stage.module = fusedYuvBlobShader_;
    pipeInfo.stage.pName = "main";
    pipeInfo.stage.pSpecializationInfo = &specInfo;
    if (vkCreateComputePipelines(vk.device(), VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &fp.pipeline) != VK_SUCCESS) {
        return nullptr;
    }

    auto [inserted, _] = fusedYuvBlobPipelines_.emplace(key, fp);
    return &inserted->second;
}

bool AhwbPipelineBuffers::ensureBlobPipelines() {
    auto& vk = VulkanContext::instance();
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo dslInfo{};
    dslInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslInfo.bindingCount = 2;
    dslInfo.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(vk.device(), &dslInfo, nullptr, &blobDsl_) != VK_SUCCESS) {
        return false;
    }

    VkPushConstantRange pcRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(BlobQuantPushConstants)};
    VkPipelineLayoutCreateInfo plInfo{};
    plInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plInfo.setLayoutCount = 1;
    plInfo.pSetLayouts = &blobDsl_;
    plInfo.pushConstantRangeCount = 1;
    plInfo.pPushConstantRanges = &pcRange;
    if (vkCreatePipelineLayout(vk.device(), &plInfo, nullptr, &blobLayout_) != VK_SUCCESS) {
        return false;
    }

    for (uint32_t modeIdx = 0; modeIdx < 3u; ++modeIdx) {
        VkSpecializationMapEntry specEntry{0, 0, sizeof(uint32_t)};
        VkSpecializationInfo specInfo{1, &specEntry, sizeof(uint32_t), &modeIdx};

        VkComputePipelineCreateInfo pipeInfo{};
        pipeInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        pipeInfo.layout = blobLayout_;
        pipeInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pipeInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipeInfo.stage.module = blobQuantShader_;
        pipeInfo.stage.pName = "main";
        pipeInfo.stage.pSpecializationInfo = &specInfo;
        if (vkCreateComputePipelines(
                vk.device(), VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &blobQuantPipelines_[modeIdx]) != VK_SUCCESS) {
            return false;
        }
    }
    return true;
}

AhwbPipelineBuffers::BlobSlot* AhwbPipelineBuffers::getOrCreateBlobSlot(
    uint32_t dstW, uint32_t dstH, TensorElementMode elemMode) {
    const uint64_t key = makeBlobSlotKey(dstW, dstH, elemMode);
    auto it = blobSlots_.find(key);
    if (it != blobSlots_.end()) {
        return &it->second;
    }

    const size_t bytes = blobByteSizeFor(dstW, dstH, elemMode);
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
        VV_LOGE("AHardwareBuffer_allocate BLOB(%zu, mode=%u) failed", bytes, static_cast<uint32_t>(elemMode));
        return nullptr;
    }

    BlobSlot slot{};
    slot.width = dstW;
    slot.height = dstH;
    slot.elemMode = elemMode;
    slot.byteSize = bytes;
    const bool ok = VulkanContext::instance().importAhwbBlobBuffer(
        hb, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, slot.imported);
    AHardwareBuffer_release(hb);
    if (!ok) {
        VV_LOGE("importAhwbBlobBuffer failed for %ux%u mode=%u", dstW, dstH, static_cast<uint32_t>(elemMode));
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
        if (vkCreateImageView(vk.device(), &viewInfo, nullptr, &externalView) != VK_SUCCESS) {
            VV_LOGE("convertCameraAhwbToRgba: vkCreateImageView failed for external YCbCr buffer");
            vk.destroyImportedAhwbImage(srcImg);
            return nullptr;
        }
        srcView = externalView;
    } else if (srcView == VK_NULL_HANDLE) {
        VV_LOGE("convertCameraAhwbToRgba: source image view is null");
        vk.destroyImportedAhwbImage(srcImg);
        return nullptr;
    }

    VkDescriptorSetAllocateInfo dsAlloc{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descriptorPool_, 1, &fp->dsl};
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vk.device(), &dsAlloc, &ds) != VK_SUCCESS) {
        if (externalView != VK_NULL_HANDLE) vkDestroyImageView(vk.device(), externalView, nullptr);
        vk.destroyImportedAhwbImage(srcImg);
        return nullptr;
    }

    VkDescriptorImageInfo srcInfo{VK_NULL_HANDLE, srcView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo dstInfo{VK_NULL_HANDLE, stagingView_, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[2]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &srcInfo, nullptr, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dstInfo, nullptr, nullptr};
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
    float cropH,
    TensorElementMode elemMode,
    float quantScale,
    float quantZeroPoint) {
    PreprocessedBlobResult result{};
    std::lock_guard<std::mutex> lock(mutex_);
    if (!rgbaAhwb || !initialized_ || dstWidth == 0 || dstHeight == 0) {
        return result;
    }
    auto& vk = VulkanContext::instance();
    BlobSlot* slot = getOrCreateBlobSlot(dstWidth, dstHeight, elemMode);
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

    VkDescriptorSetAllocateInfo dsAlloc{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descriptorPool_, 1, &blobDsl_};
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vk.device(), &dsAlloc, &ds) != VK_SUCCESS) {
        vk.destroyImportedAhwbImage(srcImg);
        return result;
    }

    VkDescriptorImageInfo imgInfo{srcImg.sampler, srcImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo bufInfo{slot->imported.buffer, 0, slot->byteSize};
    VkWriteDescriptorSet writes[2]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &imgInfo, nullptr, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bufInfo, nullptr};
    vkUpdateDescriptorSets(vk.device(), 2, writes, 0, nullptr);

    const uint32_t modeIdx = elementModeIndex(elemMode);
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
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, blobQuantPipelines_[modeIdx]);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, blobLayout_, 0, 1, &ds, 0, nullptr);
            BlobQuantPushConstants pc{
                dstWidth, dstHeight, mean, invScale, cropX, cropY, cropW, cropH,
                quantScale, quantZeroPoint, 0u, 0u};
            vkCmdPushConstants(cmd, blobLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cmd, dispatchGroupsFor(dstWidth, dstHeight, elemMode), 1, 1);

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

PreprocessedBlobResult AhwbPipelineBuffers::preprocessExternalAhwbToBlob(
    AHardwareBuffer* srcAhwb,
    uint32_t rotationDegrees,
    bool mirrorHorizontal,
    uint32_t dstWidth,
    uint32_t dstHeight,
    float mean,
    float invScale,
    float cropX,
    float cropY,
    float cropW,
    float cropH,
    TensorElementMode elemMode,
    float quantScale,
    float quantZeroPoint) {
    PreprocessedBlobResult result{};
    std::lock_guard<std::mutex> lock(mutex_);
    if (!srcAhwb || !initialized_ || dstWidth == 0 || dstHeight == 0) {
        return result;
    }
    auto& vk = VulkanContext::instance();
    BlobSlot* slot = getOrCreateBlobSlot(dstWidth, dstHeight, elemMode);
    if (!slot) {
        return result;
    }

    VulkanContext::ImportedAhwbImage srcImg{};
    if (!vk.importAhwbImage(srcAhwb, VK_IMAGE_USAGE_SAMPLED_BIT, /*createSamplingResources=*/false, srcImg)) {
        return result;
    }

    FormatPipeline* fp = getOrCreateFusedYuvBlobPipeline(srcImg, elemMode);
    if (!fp) {
        vk.destroyImportedAhwbImage(srcImg);
        return result;
    }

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
        if (vkCreateImageView(vk.device(), &viewInfo, nullptr, &externalView) != VK_SUCCESS) {
            VV_LOGE("preprocessExternalAhwbToBlob: vkCreateImageView failed for external YCbCr buffer");
            vk.destroyImportedAhwbImage(srcImg);
            return result;
        }
        srcView = externalView;
    } else if (srcView == VK_NULL_HANDLE) {
        VV_LOGE("preprocessExternalAhwbToBlob: source image view is null");
        vk.destroyImportedAhwbImage(srcImg);
        return result;
    }

    VkDescriptorSetAllocateInfo dsAlloc{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descriptorPool_, 1, &fp->dsl};
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vk.device(), &dsAlloc, &ds) != VK_SUCCESS) {
        if (externalView != VK_NULL_HANDLE) vkDestroyImageView(vk.device(), externalView, nullptr);
        vk.destroyImportedAhwbImage(srcImg);
        return result;
    }

    VkDescriptorImageInfo imgInfo{VK_NULL_HANDLE, srcView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo bufInfo{slot->imported.buffer, 0, slot->byteSize};
    VkWriteDescriptorSet writes[2]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &imgInfo, nullptr, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bufInfo, nullptr};
    vkUpdateDescriptorSets(vk.device(), 2, writes, 0, nullptr);

    const uint32_t rot = rotationDegrees % 360u;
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
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fp->pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fp->layout, 0, 1, &ds, 0, nullptr);
            FusedYuvBlobPushConstants pc{
                dstWidth, dstHeight, rot, mirrorHorizontal ? 1u : 0u,
                mean, invScale, cropX, cropY, cropW, cropH, quantScale, quantZeroPoint};
            vkCmdPushConstants(cmd, fp->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cmd, dispatchGroupsFor(dstWidth, dstHeight, elemMode), 1, 1);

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
    if (externalView != VK_NULL_HANDLE) vkDestroyImageView(vk.device(), externalView, nullptr);
    vk.destroyImportedAhwbImage(srcImg);

    if (submitted) {
        result.blobAhwb = slot->imported.ahwb;
        result.syncFenceFd = syncFd;
    }
    return result;
}

}  // namespace vulkan_vision
