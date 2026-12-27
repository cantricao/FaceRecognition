#include "VulkanCameraRenderer.h"
#include "Log.h"
#include "VulkanComputeTracker.h"
#include "VulkanOverlayState.h"
#include "camera_effect_tonemap_overlay_spv.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace vulkan_vision {

namespace {
struct EffectPushConstants {
    float texTransform[16];
    float toneParams[4];
    uint32_t outWidth;
    uint32_t outHeight;
    uint32_t flipY;
    uint32_t pad;
};

uint32_t divCeil(uint32_t n, uint32_t d) {
    return (n + d - 1u) / d;
}

void setIdentity(float m[16]) {
    std::memset(m, 0, sizeof(float) * 16);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}
}  // namespace

VulkanCameraRenderer::~VulkanCameraRenderer() {
    shutdown();
}

bool VulkanCameraRenderer::initialize() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) {
        return true;
    }
    auto& vk = VulkanContext::instance();
    if (!vk.initialize()) {
        return false;
    }

    VkDescriptorPoolSize poolSizes[3]{};
    poolSizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    poolSizes[0].descriptorCount = 16;
    poolSizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    poolSizes[1].descriptorCount = 8;
    poolSizes[2].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    poolSizes[2].descriptorCount = 8;

    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = 16;
    poolInfo.poolSizeCount = 3;
    poolInfo.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool(vk.device(), &poolInfo, nullptr, &descriptorPool_) != VK_SUCCESS) {
        VV_LOGE("VulkanCameraRenderer failed to create descriptor pool");
        return false;
    }

    effectShader_ = vk.createShaderModule(
        shaders::kCameraEffectTonemapOverlaySpv,
        shaders::kCameraEffectTonemapOverlaySpvSizeBytes);
    if (effectShader_ == VK_NULL_HANDLE) {
        shutdown();
        return false;
    }

    if (!ensureOverlaySsbo()) {
        shutdown();
        return false;
    }

    // Optional 3D PBR face-mesh graphics pass (requires VK_QUEUE_GRAPHICS_BIT)
    (void)faceMeshRenderer_.initialize();

    initialized_ = true;
    VV_LOGI("VulkanCameraRenderer initialized");
    return true;
}

void VulkanCameraRenderer::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();
    if (dev != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> qlock(vk.queueMutex());
        vkDeviceWaitIdle(dev);
        for (auto& [win, target] : targets_) {
            destroySwapchain(target);
            if (target.surface != VK_NULL_HANDLE) {
                vkDestroySurfaceKHR(vk.vkInstance(), target.surface, nullptr);
            }
            if (target.imageAvailable != VK_NULL_HANDLE) {
                vkDestroySemaphore(dev, target.imageAvailable, nullptr);
            }
            if (target.renderFinished != VK_NULL_HANDLE) {
                vkDestroySemaphore(dev, target.renderFinished, nullptr);
            }
            if (win != nullptr) {
                ANativeWindow_release(win);
            }
        }
        targets_.clear();
        faceMeshRenderer_.shutdown();
        destroyOverlaySsbo();
        destroyStaging();
        for (auto& [_, fp] : pipelines_) {
            if (fp.pipeline != VK_NULL_HANDLE) vkDestroyPipeline(dev, fp.pipeline, nullptr);
            if (fp.layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, fp.layout, nullptr);
            if (fp.dsl != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, fp.dsl, nullptr);
            if (fp.immutableSampler != VK_NULL_HANDLE) vkDestroySampler(dev, fp.immutableSampler, nullptr);
            if (fp.ycbcr != VK_NULL_HANDLE && vk.vkDestroySamplerYcbcrConversionKHR) {
                vk.vkDestroySamplerYcbcrConversionKHR(dev, fp.ycbcr, nullptr);
            }
        }
        pipelines_.clear();
        if (effectShader_ != VK_NULL_HANDLE) {
            vkDestroyShaderModule(dev, effectShader_, nullptr);
            effectShader_ = VK_NULL_HANDLE;
        }
        if (descriptorPool_ != VK_NULL_HANDLE) {
            vkDestroyDescriptorPool(dev, descriptorPool_, nullptr);
            descriptorPool_ = VK_NULL_HANDLE;
        }
    }
    initialized_ = false;
}

bool VulkanCameraRenderer::ensureStaging(uint32_t width, uint32_t height) {
    if (stagingImage_ != VK_NULL_HANDLE && stagingW_ == width && stagingH_ == height) {
        return true;
    }
    destroyStaging();
    if (!VulkanContext::instance().createDeviceLocalImage(
            width, height, VK_FORMAT_R8G8B8A8_UNORM,
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
            stagingImage_, stagingMem_, stagingView_)) {
        return false;
    }
    stagingW_ = width;
    stagingH_ = height;
    return true;
}

void VulkanCameraRenderer::destroyStaging() {
    faceMeshRenderer_.invalidateFramebuffer();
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

bool VulkanCameraRenderer::ensureOverlaySsbo() {
    if (overlayBuffer_ != VK_NULL_HANDLE) {
        return true;
    }
    auto& vk = VulkanContext::instance();
    const VkDeviceSize size = sizeof(OverlaySsboData);
    if (!vk.createBuffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         overlayBuffer_, overlayMem_)) {
        return false;
    }
    if (vkMapMemory(vk.device(), overlayMem_, 0, size, 0, &overlayMapped_) != VK_SUCCESS) {
        destroyOverlaySsbo();
        return false;
    }
    std::memset(overlayMapped_, 0, size);
    return true;
}

void VulkanCameraRenderer::destroyOverlaySsbo() {
    VkDevice dev = VulkanContext::instance().device();
    if (dev != VK_NULL_HANDLE) {
        if (overlayMapped_ != nullptr && overlayMem_ != VK_NULL_HANDLE) {
            vkUnmapMemory(dev, overlayMem_);
        }
        if (overlayBuffer_ != VK_NULL_HANDLE) vkDestroyBuffer(dev, overlayBuffer_, nullptr);
        if (overlayMem_ != VK_NULL_HANDLE) vkFreeMemory(dev, overlayMem_, nullptr);
    }
    overlayMapped_ = nullptr;
    overlayBuffer_ = VK_NULL_HANDLE;
    overlayMem_ = VK_NULL_HANDLE;
}

VulkanCameraRenderer::FormatPipeline* VulkanCameraRenderer::getOrCreatePipeline(
    const VulkanContext::ImportedAhwbImage& src) {
    const uint64_t key = src.externalFormat != 0
        ? (src.externalFormat | (1ULL << 63))
        : static_cast<uint64_t>(src.format);
    auto it = pipelines_.find(key);
    if (it != pipelines_.end()) {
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

    VkDescriptorSetLayoutBinding bindings[3]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[0].pImmutableSamplers = &fp.immutableSampler;

    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    bindings[2].binding = 2;
    bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[2].descriptorCount = 1;
    bindings[2].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    VkDescriptorSetLayoutCreateInfo dslInfo{};
    dslInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslInfo.bindingCount = 3;
    dslInfo.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(vk.device(), &dslInfo, nullptr, &fp.dsl) != VK_SUCCESS) {
        return nullptr;
    }

    VkPushConstantRange pcRange{};
    pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcRange.offset = 0;
    pcRange.size = sizeof(EffectPushConstants);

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
    pipeInfo.stage.module = effectShader_;
    pipeInfo.stage.pName = "main";
    if (vkCreateComputePipelines(
            vk.device(), VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &fp.pipeline) != VK_SUCCESS) {
        return nullptr;
    }

    auto [inserted, _] = pipelines_.emplace(key, fp);
    return &inserted->second;
}

bool VulkanCameraRenderer::registerOutputWindow(ANativeWindow* window) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !window) {
        return false;
    }
    if (targets_.count(window) > 0) {
        return true;
    }
    auto& vk = VulkanContext::instance();
    ANativeWindow_acquire(window);

    SwapchainTarget target{};
    target.window = window;

    VkAndroidSurfaceCreateInfoKHR surfInfo{};
    surfInfo.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    surfInfo.window = window;
    if (vkCreateAndroidSurfaceKHR(vk.vkInstance(), &surfInfo, nullptr, &target.surface) != VK_SUCCESS) {
        VV_LOGE("vkCreateAndroidSurfaceKHR failed");
        ANativeWindow_release(window);
        return false;
    }

    VkSemaphoreCreateInfo semInfo{};
    semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    vkCreateSemaphore(vk.device(), &semInfo, nullptr, &target.imageAvailable);
    vkCreateSemaphore(vk.device(), &semInfo, nullptr, &target.renderFinished);

    targets_.emplace(window, std::move(target));
    return true;
}

void VulkanCameraRenderer::unregisterOutputWindow(ANativeWindow* window) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = targets_.find(window);
    if (it == targets_.end()) {
        return;
    }
    auto& vk = VulkanContext::instance();
    {
        std::lock_guard<std::mutex> qlock(vk.queueMutex());
        vkDeviceWaitIdle(vk.device());
    }
    destroySwapchain(it->second);
    if (it->second.surface != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(vk.vkInstance(), it->second.surface, nullptr);
    }
    if (it->second.imageAvailable != VK_NULL_HANDLE) {
        vkDestroySemaphore(vk.device(), it->second.imageAvailable, nullptr);
    }
    if (it->second.renderFinished != VK_NULL_HANDLE) {
        vkDestroySemaphore(vk.device(), it->second.renderFinished, nullptr);
    }
    ANativeWindow_release(it->first);
    targets_.erase(it);
}

bool VulkanCameraRenderer::ensureSwapchain(
    SwapchainTarget& target, uint32_t preferredW, uint32_t preferredH) {
    auto& vk = VulkanContext::instance();
    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk.physicalDevice(), target.surface, &caps) != VK_SUCCESS) {
        return false;
    }
    uint32_t w = caps.currentExtent.width;
    uint32_t h = caps.currentExtent.height;
    if (w == UINT32_MAX || h == UINT32_MAX) {
        w = std::clamp(preferredW, caps.minImageExtent.width, caps.maxImageExtent.width);
        h = std::clamp(preferredH, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (w == 0 || h == 0) {
        return false;
    }
    if (target.swapchain != VK_NULL_HANDLE && target.extent.width == w && target.extent.height == h) {
        return true;
    }

    destroySwapchain(target);

    uint32_t fmtCount = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(vk.physicalDevice(), target.surface, &fmtCount, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(fmtCount);
    vkGetPhysicalDeviceSurfaceFormatsKHR(vk.physicalDevice(), target.surface, &fmtCount, formats.data());

    VkSurfaceFormatKHR chosen{VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    for (const auto& f : formats) {
        if (f.format == VK_FORMAT_R8G8B8A8_UNORM || f.format == VK_FORMAT_B8G8R8A8_UNORM) {
            chosen = f;
            break;
        }
    }

    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) {
        usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    }

    VkSwapchainCreateInfoKHR scInfo{};
    scInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    scInfo.surface = target.surface;
    scInfo.minImageCount = std::max(2u, caps.minImageCount);
    if (caps.maxImageCount > 0) {
        scInfo.minImageCount = std::min(scInfo.minImageCount, caps.maxImageCount);
    }
    scInfo.imageFormat = chosen.format;
    scInfo.imageColorSpace = chosen.colorSpace;
    scInfo.imageExtent = {w, h};
    scInfo.imageArrayLayers = 1;
    scInfo.imageUsage = usage;
    scInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    scInfo.preTransform = caps.currentTransform;
    scInfo.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
        ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
        : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    scInfo.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    scInfo.clipped = VK_TRUE;

    if (vkCreateSwapchainKHR(vk.device(), &scInfo, nullptr, &target.swapchain) != VK_SUCCESS) {
        VV_LOGE("vkCreateSwapchainKHR failed (%ux%u)", w, h);
        return false;
    }
    target.format = chosen.format;
    target.extent = {w, h};

    uint32_t imgCount = 0;
    vkGetSwapchainImagesKHR(vk.device(), target.swapchain, &imgCount, nullptr);
    target.images.resize(imgCount);
    vkGetSwapchainImagesKHR(vk.device(), target.swapchain, &imgCount, target.images.data());
    return true;
}

void VulkanCameraRenderer::destroySwapchain(SwapchainTarget& target) {
    VkDevice dev = VulkanContext::instance().device();
    if (dev != VK_NULL_HANDLE && target.swapchain != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(dev, target.swapchain, nullptr);
    }
    target.swapchain = VK_NULL_HANDLE;
    target.images.clear();
    target.extent = {0, 0};
}

bool VulkanCameraRenderer::renderToWindow(
    AHardwareBuffer* cameraAhwb,
    int64_t /*timestampNs*/,
    const float* texTransform16,
    ANativeWindow* window,
    float exposure,
    float contrast,
    float saturation,
    float vignette) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !cameraAhwb || !window) {
        return false;
    }
    auto it = targets_.find(window);
    if (it == targets_.end()) {
        return false;
    }
    auto& target = it->second;
    auto& vk = VulkanContext::instance();

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(cameraAhwb, &desc);
    if (!ensureSwapchain(target, desc.width, desc.height)) {
        return false;
    }
    const uint32_t outW = target.extent.width;
    const uint32_t outH = target.extent.height;
    if (!ensureStaging(outW, outH)) {
        return false;
    }

    uint32_t imgIdx = 0;
    VkResult acq = vkAcquireNextImageKHR(
        vk.device(), target.swapchain, UINT64_MAX, target.imageAvailable, VK_NULL_HANDLE, &imgIdx);
    if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
        destroySwapchain(target);
        return false;
    }
    if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
        return false;
    }

    VulkanContext::ImportedAhwbImage srcImg{};
    if (!vk.importAhwbImage(cameraAhwb, VK_IMAGE_USAGE_SAMPLED_BIT, /*createSamplingResources=*/false, srcImg)) {
        return false;
    }
    FormatPipeline* fp = getOrCreatePipeline(srcImg);
    if (!fp) {
        vk.destroyImportedAhwbImage(srcImg);
        return false;
    }

    // Bind GPU-written overlay SSBO from VulkanComputeTracker directly (zero 4 KB memcpy, zero AHWB lock)
    auto gpuOverlay = VulkanComputeTracker::instance().borrowLatestGpuOverlayBuffer();
    if (!gpuOverlay.valid() && overlayMapped_) {
        const OverlaySsboData ssbo = VulkanOverlayState::instance().snapshot();
        std::memcpy(overlayMapped_, &ssbo, sizeof(ssbo));
    }

    VkImageView srcView = srcImg.view;
    VkImageView extView = VK_NULL_HANDLE;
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
        if (vkCreateImageView(vk.device(), &viewInfo, nullptr, &extView) == VK_SUCCESS) {
            srcView = extView;
        }
    }

    VkDescriptorSetAllocateInfo dsAlloc{};
    dsAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsAlloc.descriptorPool = descriptorPool_;
    dsAlloc.descriptorSetCount = 1;
    dsAlloc.pSetLayouts = &fp->dsl;
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vk.device(), &dsAlloc, &ds) != VK_SUCCESS) {
        if (extView != VK_NULL_HANDLE) vkDestroyImageView(vk.device(), extView, nullptr);
        vk.destroyImportedAhwbImage(srcImg);
        return false;
    }

    VkDescriptorImageInfo camInfo{VK_NULL_HANDLE, srcView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo outInfo{VK_NULL_HANDLE, stagingView_, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo ssboInfo = gpuOverlay.valid()
        ? VkDescriptorBufferInfo{gpuOverlay.buffer, 0, gpuOverlay.size}
        : VkDescriptorBufferInfo{overlayBuffer_, 0, sizeof(OverlaySsboData)};

    VkWriteDescriptorSet writes[3]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = ds;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &camInfo;

    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = ds;
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[1].pImageInfo = &outInfo;

    writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[2].dstSet = ds;
    writes[2].dstBinding = 2;
    writes[2].descriptorCount = 1;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[2].pBufferInfo = &ssboInfo;
    vkUpdateDescriptorSets(vk.device(), 3, writes, 0, nullptr);

    EffectPushConstants pc{};
    if (texTransform16) {
        std::memcpy(pc.texTransform, texTransform16, sizeof(pc.texTransform));
    } else {
        setIdentity(pc.texTransform);
    }
    pc.toneParams[0] = exposure;
    pc.toneParams[1] = contrast;
    pc.toneParams[2] = saturation;
    pc.toneParams[3] = vignette;
    pc.outWidth = outW;
    pc.outHeight = outH;
    pc.flipY = 0;

    VkImage swapImg = target.images[imgIdx];
    bool ok = false;
    const auto cpuStart = std::chrono::steady_clock::now();
    float gpuElapsedMs = -1.0f;
    {
        // Lock order: VulkanComputeTracker::mutex_ (held by gpuOverlay) -> VulkanContext::queueMutex().
        std::lock_guard<std::mutex> qlock(vk.queueMutex());
        VkCommandBuffer cmd = vk.beginSingleTimeCommand();
        if (cmd != VK_NULL_HANDLE) {
            VkQueryPool qpool = vk.createTimestampQueryPool(2);
            if (qpool != VK_NULL_HANDLE) {
                vkCmdResetQueryPool(cmd, qpool, 0, 2);
                vk.writeTimestamp(cmd, qpool, 0);
            }
            if (gpuOverlay.valid()) {
                vk.recordBufferBarrier(cmd, gpuOverlay.buffer, gpuOverlay.size,
                                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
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
            vkCmdPushConstants(cmd, fp->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cmd, divCeil(outW, 16u), divCeil(outH, 16u), 1);

            const bool drewFaceMesh = faceMeshRenderer_.recordPass(
                cmd, stagingImage_, stagingView_, outW, outH, /*meshToScreen16=*/nullptr, /*flipY=*/0u);
            vk.recordImageBarrier(cmd, stagingImage_,
                                  drewFaceMesh ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                               : VK_IMAGE_LAYOUT_GENERAL,
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  drewFaceMesh ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                                               : VK_ACCESS_SHADER_WRITE_BIT,
                                  VK_ACCESS_TRANSFER_READ_BIT,
                                  drewFaceMesh ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                                               : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT);
            vk.recordImageBarrier(cmd, swapImg,
                                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.srcOffsets[1] = {static_cast<int32_t>(outW), static_cast<int32_t>(outH), 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.dstOffsets[1] = {static_cast<int32_t>(outW), static_cast<int32_t>(outH), 1};
            vkCmdBlitImage(cmd, stagingImage_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           swapImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

            vk.recordImageBarrier(cmd, swapImg,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                  VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

            if (qpool != VK_NULL_HANDLE) {
                vk.writeTimestamp(cmd, qpool, 1);
            }
            vkEndCommandBuffer(cmd);

            VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            VkSubmitInfo submit{};
            submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            submit.waitSemaphoreCount = 1;
            submit.pWaitSemaphores = &target.imageAvailable;
            submit.pWaitDstStageMask = &waitStage;
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &cmd;
            submit.signalSemaphoreCount = 1;
            submit.pSignalSemaphores = &target.renderFinished;

            VkFence fence = VK_NULL_HANDLE;
            VkFenceCreateInfo fi{};
            fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            vkCreateFence(vk.device(), &fi, nullptr, &fence);

            if (vkQueueSubmit(vk.queue(), 1, &submit, fence) == VK_SUCCESS) {
                VkPresentInfoKHR present{};
                present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
                present.waitSemaphoreCount = 1;
                present.pWaitSemaphores = &target.renderFinished;
                present.swapchainCount = 1;
                present.pSwapchains = &target.swapchain;
                present.pImageIndices = &imgIdx;
                VkResult pres = vkQueuePresentKHR(vk.queue(), &present);
                if (pres == VK_ERROR_OUT_OF_DATE_KHR) {
                    destroySwapchain(target);
                } else {
                    ok = (pres == VK_SUCCESS || pres == VK_SUBOPTIMAL_KHR);
                }
                vkWaitForFences(vk.device(), 1, &fence, VK_TRUE, UINT64_MAX);
                if (qpool != VK_NULL_HANDLE) {
                    gpuElapsedMs = vk.readGpuElapsedMs(qpool, 0, 1);
                }
            }
            if (qpool != VK_NULL_HANDLE) vkDestroyQueryPool(vk.device(), qpool, nullptr);
            if (fence != VK_NULL_HANDLE) vkDestroyFence(vk.device(), fence, nullptr);
            vkFreeCommandBuffers(vk.device(), vk.commandPool(), 1, &cmd);
        }
    }
    const float cpuElapsedMs = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - cpuStart).count();
    vk.recordStageSample(PipelineStage::CAMERA_EFFECT_RENDER, cpuElapsedMs, gpuElapsedMs);

    vkFreeDescriptorSets(vk.device(), descriptorPool_, 1, &ds);
    if (extView != VK_NULL_HANDLE) vkDestroyImageView(vk.device(), extView, nullptr);
    vk.destroyImportedAhwbImage(srcImg);
    return ok;
}

bool VulkanCameraRenderer::renderEffectToAhwb(
    AHardwareBuffer* srcAhwb,
    AHardwareBuffer* dstAhwb,
    const float* texTransform16,
    float exposure,
    float contrast,
    float saturation,
    float vignette) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !srcAhwb || !dstAhwb) {
        return false;
    }
    auto& vk = VulkanContext::instance();
    AHardwareBuffer_Desc dstDesc{};
    AHardwareBuffer_describe(dstAhwb, &dstDesc);
    if (!ensureStaging(dstDesc.width, dstDesc.height)) {
        return false;
    }

    VulkanContext::ImportedAhwbImage srcImg{};
    VulkanContext::ImportedAhwbImage dstImg{};
    if (!vk.importAhwbImage(srcAhwb, VK_IMAGE_USAGE_SAMPLED_BIT, false, srcImg)) {
        return false;
    }
    if (!vk.importAhwbImage(dstAhwb, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, false, dstImg)) {
        vk.destroyImportedAhwbImage(srcImg);
        return false;
    }

    FormatPipeline* fp = getOrCreatePipeline(srcImg);
    if (!fp) {
        vk.destroyImportedAhwbImage(dstImg);
        vk.destroyImportedAhwbImage(srcImg);
        return false;
    }

    // Bind GPU-written overlay SSBO from VulkanComputeTracker directly (zero 4 KB memcpy, zero AHWB lock)
    auto gpuOverlay = VulkanComputeTracker::instance().borrowLatestGpuOverlayBuffer();
    if (!gpuOverlay.valid() && overlayMapped_) {
        const OverlaySsboData ssbo = VulkanOverlayState::instance().snapshot();
        std::memcpy(overlayMapped_, &ssbo, sizeof(ssbo));
    }

    VkDescriptorSetAllocateInfo dsAlloc{};
    dsAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsAlloc.descriptorPool = descriptorPool_;
    dsAlloc.descriptorSetCount = 1;
    dsAlloc.pSetLayouts = &fp->dsl;
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vk.device(), &dsAlloc, &ds) != VK_SUCCESS) {
        vk.destroyImportedAhwbImage(dstImg);
        vk.destroyImportedAhwbImage(srcImg);
        return false;
    }

    VkDescriptorImageInfo camInfo{VK_NULL_HANDLE, srcImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo outInfo{VK_NULL_HANDLE, stagingView_, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo ssboInfo = gpuOverlay.valid()
        ? VkDescriptorBufferInfo{gpuOverlay.buffer, 0, gpuOverlay.size}
        : VkDescriptorBufferInfo{overlayBuffer_, 0, sizeof(OverlaySsboData)};
    VkWriteDescriptorSet writes[3]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &camInfo, nullptr, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &outInfo, nullptr, nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 2, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ssboInfo, nullptr};
    vkUpdateDescriptorSets(vk.device(), 3, writes, 0, nullptr);

    EffectPushConstants pc{};
    if (texTransform16) {
        std::memcpy(pc.texTransform, texTransform16, sizeof(pc.texTransform));
    } else {
        setIdentity(pc.texTransform);
    }
    pc.toneParams[0] = exposure;
    pc.toneParams[1] = contrast;
    pc.toneParams[2] = saturation;
    pc.toneParams[3] = vignette;
    pc.outWidth = dstDesc.width;
    pc.outHeight = dstDesc.height;
    pc.flipY = 0;

    bool ok = false;
    {
        // Lock order: VulkanComputeTracker::mutex_ (held by gpuOverlay) -> VulkanContext::queueMutex().
        std::lock_guard<std::mutex> qlock(vk.queueMutex());
        VkCommandBuffer cmd = vk.beginSingleTimeCommand();
        if (cmd != VK_NULL_HANDLE) {
            if (gpuOverlay.valid()) {
                vk.recordBufferBarrier(cmd, gpuOverlay.buffer, gpuOverlay.size,
                                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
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
            vkCmdPushConstants(cmd, fp->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cmd, divCeil(dstDesc.width, 16u), divCeil(dstDesc.height, 16u), 1);

            const bool drewFaceMesh = faceMeshRenderer_.recordPass(
                cmd, stagingImage_, stagingView_, dstDesc.width, dstDesc.height,
                /*meshToScreen16=*/nullptr, /*flipY=*/0u);
            vk.recordImageBarrier(cmd, stagingImage_,
                                  drewFaceMesh ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                               : VK_IMAGE_LAYOUT_GENERAL,
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  drewFaceMesh ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                                               : VK_ACCESS_SHADER_WRITE_BIT,
                                  VK_ACCESS_TRANSFER_READ_BIT,
                                  drewFaceMesh ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                                               : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT);
            vk.recordImageBarrier(cmd, dstImg.image,
                                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkImageCopy region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.extent = {dstDesc.width, dstDesc.height, 1};
            vkCmdCopyImage(cmd, stagingImage_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dstImg.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            vk.recordImageBarrier(cmd, dstImg.image,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            ok = vk.endAndSubmitSingleTimeCommand(cmd, nullptr);
        }
    }

    vkFreeDescriptorSets(vk.device(), descriptorPool_, 1, &ds);
    vk.destroyImportedAhwbImage(dstImg);
    vk.destroyImportedAhwbImage(srcImg);
    return ok;
}

}  // namespace vulkan_vision
