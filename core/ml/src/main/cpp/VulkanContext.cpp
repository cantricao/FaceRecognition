#include "VulkanContext.h"
#include "Log.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>

namespace vulkan_vision {

namespace {
bool hasExtension(const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) {
            return true;
        }
    }
    return false;
}
}  // namespace

VulkanContext& VulkanContext::instance() {
    static VulkanContext ctx;
    return ctx;
}

VulkanContext::~VulkanContext() {
    shutdown();
}

bool VulkanContext::initialize() {
    std::lock_guard<std::mutex> lock(initMutex_);
    if (ready_) {
        return true;
    }
    if (!createInstance()) {
        shutdown();
        return false;
    }
    if (!selectPhysicalDevice()) {
        shutdown();
        return false;
    }
    if (!createDevice()) {
        shutdown();
        return false;
    }
    if (!loadExtensionFunctions()) {
        shutdown();
        return false;
    }
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT |
                     VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    poolInfo.queueFamilyIndex = queueFamilyIndex_;
    if (vkCreateCommandPool(device_, &poolInfo, nullptr, &commandPool_) != VK_SUCCESS) {
        VV_LOGE("Failed to create Vulkan command pool");
        shutdown();
        return false;
    }
    ready_ = true;
    VV_LOGI("VulkanContext initialized (%s, api=%u.%u.%u, sync2=%d, maint4=%d, sync_fd=%d, ts=%d)",
            deviceName_.c_str(),
            VK_API_VERSION_MAJOR(apiVersion_),
            VK_API_VERSION_MINOR(apiVersion_),
            VK_API_VERSION_PATCH(apiVersion_),
            hasSynchronization2_ ? 1 : 0,
            hasMaintenance4_ ? 1 : 0,
            hasExternalFenceFd_ ? 1 : 0,
            supportsTimestamps_ ? 1 : 0);
    return true;
}

void VulkanContext::shutdown() {
    std::lock_guard<std::mutex> qlock(queueMutex_);
    if (device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device_);
        if (commandPool_ != VK_NULL_HANDLE) {
            vkDestroyCommandPool(device_, commandPool_, nullptr);
            commandPool_ = VK_NULL_HANDLE;
        }
        vkDestroyDevice(device_, nullptr);
        device_ = VK_NULL_HANDLE;
    }
    if (instance_ != VK_NULL_HANDLE) {
        vkDestroyInstance(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
    }
    physicalDevice_ = VK_NULL_HANDLE;
    queue_ = VK_NULL_HANDLE;
    hasExternalFenceFd_ = false;
    hasSynchronization2_ = false;
    hasMaintenance4_ = false;
    supportsTimestamps_ = false;
    vkCmdPipelineBarrier2Fn = nullptr;
    apiVersion_ = VK_API_VERSION_1_1;
    timestampPeriodNs_ = 0.0f;
    deviceName_ = "Unknown";
    ready_ = false;
}

std::string VulkanContext::buildInfoSummary() const {
    char buf[256];
    std::snprintf(
        buf, sizeof(buf),
        "Vulkan %u.%u.%u | %s | sync2=%d maint4=%d syncFd=%d ts=%d",
        VK_API_VERSION_MAJOR(apiVersion_),
        VK_API_VERSION_MINOR(apiVersion_),
        VK_API_VERSION_PATCH(apiVersion_),
        deviceName_.c_str(),
        hasSynchronization2_ ? 1 : 0,
        hasMaintenance4_ ? 1 : 0,
        hasExternalFenceFd_ ? 1 : 0,
        supportsTimestamps_ ? 1 : 0);
    return std::string(buf);
}

bool VulkanContext::createInstance() {
    uint32_t loaderVersion = VK_API_VERSION_1_1;
    auto enumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"));
    if (enumVer != nullptr) {
        enumVer(&loaderVersion);
    }
    uint32_t targetApi = VK_API_VERSION_1_1;
    if (loaderVersion >= VK_API_VERSION_1_3) {
        targetApi = VK_API_VERSION_1_3;
    } else if (loaderVersion >= VK_API_VERSION_1_2) {
        targetApi = VK_API_VERSION_1_2;
    }

    uint32_t extCount = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> available(extCount);
    if (extCount > 0) {
        vkEnumerateInstanceExtensionProperties(nullptr, &extCount, available.data());
    }

    std::vector<const char*> requested;
    for (const char* candidate : {
             VK_KHR_SURFACE_EXTENSION_NAME,
             VK_KHR_ANDROID_SURFACE_EXTENSION_NAME,
             VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
             VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
             VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME,
         }) {
        if (hasExtension(available, candidate)) {
            requested.push_back(candidate);
        }
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "FaceRecognitionVulkanPipeline";
    appInfo.applicationVersion = VK_MAKE_VERSION(2, 0, 0);
    appInfo.pEngineName = "VulkanVision13";
    appInfo.engineVersion = VK_MAKE_VERSION(1, 3, 0);
    appInfo.apiVersion = targetApi;

    VkInstanceCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    createInfo.pApplicationInfo = &appInfo;
    createInfo.enabledExtensionCount = static_cast<uint32_t>(requested.size());
    createInfo.ppEnabledExtensionNames = requested.empty() ? nullptr : requested.data();

    VkResult res = vkCreateInstance(&createInfo, nullptr, &instance_);
    if (res != VK_SUCCESS && targetApi > VK_API_VERSION_1_1) {
        VV_LOGW("vkCreateInstance(1.%u) failed (%d); falling back to Vulkan 1.1",
                VK_API_VERSION_MINOR(targetApi), res);
        appInfo.apiVersion = VK_API_VERSION_1_1;
        res = vkCreateInstance(&createInfo, nullptr, &instance_);
    }
    if (res != VK_SUCCESS) {
        VV_LOGE("vkCreateInstance failed: %d", res);
        return false;
    }
    apiVersion_ = appInfo.apiVersion;
    return true;
}

bool VulkanContext::selectPhysicalDevice() {
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance_, &count, nullptr);
    if (count == 0) {
        VV_LOGE("No Vulkan physical devices found");
        return false;
    }
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance_, &count, devices.data());

    for (VkPhysicalDevice candidate : devices) {
        uint32_t extCount = 0;
        vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> exts(extCount);
        vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extCount, exts.data());
        if (!hasExtension(exts, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME)) {
            continue;
        }
        uint32_t qCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &qCount, nullptr);
        std::vector<VkQueueFamilyProperties> qProps(qCount);
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &qCount, qProps.data());
        for (uint32_t i = 0; i < qCount; ++i) {
            if ((qProps[i].queueFlags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) ==
                (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) {
                physicalDevice_ = candidate;
                queueFamilyIndex_ = i;
                hasGraphicsQueue_ = true;
                supportsTimestamps_ = qProps[i].timestampValidBits > 0;
                break;
            }
        }
        if (physicalDevice_ == VK_NULL_HANDLE) {
            for (uint32_t i = 0; i < qCount; ++i) {
                if (qProps[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                    physicalDevice_ = candidate;
                    queueFamilyIndex_ = i;
                    hasGraphicsQueue_ = false;
                    supportsTimestamps_ = qProps[i].timestampValidBits > 0;
                    break;
                }
            }
        }
        if (physicalDevice_ != VK_NULL_HANDLE) {
            break;
        }
    }
    if (physicalDevice_ == VK_NULL_HANDLE) {
        VV_LOGE("No Vulkan device supports AHardwareBuffer external memory + compute");
        return false;
    }
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physicalDevice_, &props);
    deviceName_ = props.deviceName;
    timestampPeriodNs_ = props.limits.timestampPeriod;
    supportsTimestamps_ = supportsTimestamps_ && (timestampPeriodNs_ > 0.0f);
    apiVersion_ = std::min(apiVersion_, props.apiVersion);
    vkGetPhysicalDeviceMemoryProperties(physicalDevice_, &memoryProperties_);
    return true;
}

bool VulkanContext::createDevice() {
    uint32_t extCount = 0;
    vkEnumerateDeviceExtensionProperties(physicalDevice_, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> available(extCount);
    vkEnumerateDeviceExtensionProperties(physicalDevice_, nullptr, &extCount, available.data());

    std::vector<const char*> requested;
    for (const char* required : {
             VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
             VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
             VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
             VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
             VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
             VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,
             VK_KHR_MAINTENANCE1_EXTENSION_NAME,
         }) {
        if (hasExtension(available, required)) {
            requested.push_back(required);
        }
    }
    if (hasExtension(available, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
        requested.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    }
    if (hasExtension(available, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)) {
        requested.push_back(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
    }
    if (hasExtension(available, VK_KHR_EXTERNAL_FENCE_EXTENSION_NAME) &&
        hasExtension(available, VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME)) {
        requested.push_back(VK_KHR_EXTERNAL_FENCE_EXTENSION_NAME);
        requested.push_back(VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME);
        hasExternalFenceFd_ = true;
    }

    VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcrFeatures{};
    ycbcrFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES;
    ycbcrFeatures.samplerYcbcrConversion = VK_TRUE;

    VkPhysicalDeviceVulkan13Features vk13Features{};
    vk13Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    void* pNextChain = &ycbcrFeatures;

    if (apiVersion_ >= VK_API_VERSION_1_3) {
        VkPhysicalDeviceVulkan13Features supported13{};
        supported13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        VkPhysicalDeviceFeatures2 features2{};
        features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features2.pNext = &supported13;
        auto getFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
            vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceFeatures2"));
        if (!getFeatures2) {
            getFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
                vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceFeatures2KHR"));
        }
        if (getFeatures2 != nullptr) {
            getFeatures2(physicalDevice_, &features2);

            if (supported13.synchronization2) {
                vk13Features.synchronization2 = VK_TRUE;
                hasSynchronization2_ = true;
            }
            if (supported13.maintenance4) {
                vk13Features.maintenance4 = VK_TRUE;
                hasMaintenance4_ = true;
            }
            if (hasSynchronization2_ || hasMaintenance4_) {
                vk13Features.pNext = &ycbcrFeatures;
                pNextChain = &vk13Features;
            }
        }
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo{};
    queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfo.queueFamilyIndex = queueFamilyIndex_;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;

    VkDeviceCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    createInfo.pNext = pNextChain;
    createInfo.queueCreateInfoCount = 1;
    createInfo.pQueueCreateInfos = &queueInfo;
    createInfo.enabledExtensionCount = static_cast<uint32_t>(requested.size());
    createInfo.ppEnabledExtensionNames = requested.data();

    VkResult res = vkCreateDevice(physicalDevice_, &createInfo, nullptr, &device_);
    if (res != VK_SUCCESS) {
        VV_LOGE("vkCreateDevice failed: %d", res);
        return false;
    }
    vkGetDeviceQueue(device_, queueFamilyIndex_, 0, &queue_);
    return true;
}

bool VulkanContext::loadExtensionFunctions() {
    vkGetAndroidHardwareBufferPropertiesANDROID =
        reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
            vkGetDeviceProcAddr(device_, "vkGetAndroidHardwareBufferPropertiesANDROID"));
    vkGetMemoryAndroidHardwareBufferANDROID =
        reinterpret_cast<PFN_vkGetMemoryAndroidHardwareBufferANDROID>(
            vkGetDeviceProcAddr(device_, "vkGetMemoryAndroidHardwareBufferANDROID"));
    vkCreateSamplerYcbcrConversionKHR =
        reinterpret_cast<PFN_vkCreateSamplerYcbcrConversionKHR>(
            vkGetDeviceProcAddr(device_, "vkCreateSamplerYcbcrConversionKHR"));
    vkDestroySamplerYcbcrConversionKHR =
        reinterpret_cast<PFN_vkDestroySamplerYcbcrConversionKHR>(
            vkGetDeviceProcAddr(device_, "vkDestroySamplerYcbcrConversionKHR"));
    if (hasSynchronization2_) {
        vkCmdPipelineBarrier2Fn = reinterpret_cast<PFN_vkCmdPipelineBarrier2>(
            vkGetDeviceProcAddr(device_, "vkCmdPipelineBarrier2"));
        if (!vkCmdPipelineBarrier2Fn) {
            hasSynchronization2_ = false;
        }
    }
    if (hasExternalFenceFd_) {
        vkGetFenceFdKHR = reinterpret_cast<PFN_vkGetFenceFdKHR>(
            vkGetDeviceProcAddr(device_, "vkGetFenceFdKHR"));
        if (!vkGetFenceFdKHR) {
            hasExternalFenceFd_ = false;
        }
    }
    if (!vkGetAndroidHardwareBufferPropertiesANDROID) {
        VV_LOGE("Missing vkGetAndroidHardwareBufferPropertiesANDROID");
        return false;
    }
    return true;
}

std::optional<uint32_t> VulkanContext::findMemoryType(
    uint32_t typeBits, VkMemoryPropertyFlags required) const {
    for (uint32_t i = 0; i < memoryProperties_.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) &&
            (memoryProperties_.memoryTypes[i].propertyFlags & required) == required) {
            return i;
        }
    }
    // Relaxed fallback: pick first compatible type
    for (uint32_t i = 0; i < memoryProperties_.memoryTypeCount; ++i) {
        if (typeBits & (1u << i)) {
            return i;
        }
    }
    return std::nullopt;
}

VkCommandBuffer VulkanContext::beginSingleTimeCommand() {
    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = commandPool_;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(device_, &allocInfo, &cmd) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &beginInfo) != VK_SUCCESS) {
        vkFreeCommandBuffers(device_, commandPool_, 1, &cmd);
        return VK_NULL_HANDLE;
    }
    return cmd;
}

bool VulkanContext::endAndSubmitSingleTimeCommand(VkCommandBuffer cmd, int* outSyncFenceFd) {
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
        vkFreeCommandBuffers(device_, commandPool_, 1, &cmd);
        return false;
    }

    VkExportFenceCreateInfo exportInfo{};
    exportInfo.sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO;
    exportInfo.handleTypes = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    const bool wantSyncFd = (outSyncFenceFd != nullptr) && hasExternalFenceFd_;
    if (wantSyncFd) {
        fenceInfo.pNext = &exportInfo;
    }

    VkFence fence = VK_NULL_HANDLE;
    if (vkCreateFence(device_, &fenceInfo, nullptr, &fence) != VK_SUCCESS) {
        vkFreeCommandBuffers(device_, commandPool_, 1, &cmd);
        return false;
    }

    VkSubmitInfo submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmd;

    VkResult res = vkQueueSubmit(queue_, 1, &submitInfo, fence);
    if (res != VK_SUCCESS) {
        VV_LOGE("vkQueueSubmit failed: %d", res);
        vkDestroyFence(device_, fence, nullptr);
        vkFreeCommandBuffers(device_, commandPool_, 1, &cmd);
        return false;
    }

    if (wantSyncFd) {
        VkFenceGetFdInfoKHR fdInfo{};
        fdInfo.sType = VK_STRUCTURE_TYPE_FENCE_GET_FD_INFO_KHR;
        fdInfo.fence = fence;
        fdInfo.handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;
        int fd = -1;
        if (vkGetFenceFdKHR(device_, &fdInfo, &fd) == VK_SUCCESS && fd >= 0) {
            *outSyncFenceFd = fd;
            // Caller takes sync_fd ownership; wait briefly only to free command buffer safely.
            vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX);
        } else {
            *outSyncFenceFd = -1;
            vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX);
        }
    } else {
        if (outSyncFenceFd != nullptr) {
            *outSyncFenceFd = -1;
        }
        vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX);
    }

    vkDestroyFence(device_, fence, nullptr);
    vkFreeCommandBuffers(device_, commandPool_, 1, &cmd);
    return true;
}

VkShaderModule VulkanContext::createShaderModule(const uint32_t* code, size_t sizeBytes) const {
    VkShaderModuleCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    info.codeSize = sizeBytes;
    info.pCode = code;
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device_, &info, nullptr, &mod) != VK_SUCCESS) {
        VV_LOGE("Failed to create VkShaderModule");
        return VK_NULL_HANDLE;
    }
    return mod;
}

bool VulkanContext::createDeviceLocalImage(
    uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
    VkImage& outImage, VkDeviceMemory& outMemory, VkImageView& outView) const {
    VkImageCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {width, height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device_, &info, nullptr, &outImage) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device_, outImage, &req);
    auto memType = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!memType.has_value()) {
        vkDestroyImage(device_, outImage, nullptr);
        outImage = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = req.size;
    allocInfo.memoryTypeIndex = memType.value();
    if (vkAllocateMemory(device_, &allocInfo, nullptr, &outMemory) != VK_SUCCESS) {
        vkDestroyImage(device_, outImage, nullptr);
        outImage = VK_NULL_HANDLE;
        return false;
    }
    if (vkBindImageMemory(device_, outImage, outMemory, 0) != VK_SUCCESS) {
        vkFreeMemory(device_, outMemory, nullptr);
        vkDestroyImage(device_, outImage, nullptr);
        outMemory = VK_NULL_HANDLE;
        outImage = VK_NULL_HANDLE;
        return false;
    }

    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = outImage;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = format;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(device_, &viewInfo, nullptr, &outView) != VK_SUCCESS) {
        vkFreeMemory(device_, outMemory, nullptr);
        vkDestroyImage(device_, outImage, nullptr);
        outMemory = VK_NULL_HANDLE;
        outImage = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

bool VulkanContext::createBuffer(
    VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props,
    VkBuffer& outBuffer, VkDeviceMemory& outMemory) const {
    VkBufferCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    info.size = size;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device_, &info, nullptr, &outBuffer) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device_, outBuffer, &req);
    auto memType = findMemoryType(req.memoryTypeBits, props);
    if (!memType.has_value()) {
        vkDestroyBuffer(device_, outBuffer, nullptr);
        outBuffer = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = req.size;
    allocInfo.memoryTypeIndex = memType.value();
    if (vkAllocateMemory(device_, &allocInfo, nullptr, &outMemory) != VK_SUCCESS) {
        vkDestroyBuffer(device_, outBuffer, nullptr);
        outBuffer = VK_NULL_HANDLE;
        return false;
    }
    if (vkBindBufferMemory(device_, outBuffer, outMemory, 0) != VK_SUCCESS) {
        vkFreeMemory(device_, outMemory, nullptr);
        vkDestroyBuffer(device_, outBuffer, nullptr);
        outMemory = VK_NULL_HANDLE;
        outBuffer = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

bool VulkanContext::importAhwbImage(
    AHardwareBuffer* ahwb, VkImageUsageFlags usage,
    bool createSamplingResources, ImportedAhwbImage& out) const {
    if (!ahwb || !vkGetAndroidHardwareBufferPropertiesANDROID) {
        return false;
    }
    AHardwareBuffer_acquire(ahwb);
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(ahwb, &desc);

    VkAndroidHardwareBufferFormatPropertiesANDROID fmtProps{};
    fmtProps.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
    VkAndroidHardwareBufferPropertiesANDROID ahwbProps{};
    ahwbProps.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
    ahwbProps.pNext = &fmtProps;

    VkResult res = vkGetAndroidHardwareBufferPropertiesANDROID(device_, ahwb, &ahwbProps);
    if (res != VK_SUCCESS) {
        VV_LOGE("vkGetAndroidHardwareBufferPropertiesANDROID failed: %d", res);
        AHardwareBuffer_release(ahwb);
        return false;
    }

    const bool isExternal = (fmtProps.format == VK_FORMAT_UNDEFINED);
    VkExternalFormatANDROID extFormat{};
    extFormat.sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID;
    extFormat.externalFormat = isExternal ? fmtProps.externalFormat : 0;

    VkExternalMemoryImageCreateInfo extMemInfo{};
    extMemInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    extMemInfo.pNext = isExternal ? &extFormat : nullptr;
    extMemInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

    VkImageCreateInfo imgInfo{};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.pNext = &extMemInfo;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = isExternal ? VK_FORMAT_UNDEFINED : fmtProps.format;
    imgInfo.extent = {desc.width, desc.height, 1};
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = usage;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage image = VK_NULL_HANDLE;
    if (vkCreateImage(device_, &imgInfo, nullptr, &image) != VK_SUCCESS) {
        VV_LOGE("vkCreateImage for AHardwareBuffer failed (ext=%d fmt=%d)", isExternal, fmtProps.format);
        AHardwareBuffer_release(ahwb);
        return false;
    }

    auto memType = findMemoryType(ahwbProps.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!memType.has_value()) {
        vkDestroyImage(device_, image, nullptr);
        AHardwareBuffer_release(ahwb);
        return false;
    }

    VkImportAndroidHardwareBufferInfoANDROID importInfo{};
    importInfo.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
    importInfo.buffer = ahwb;

    VkMemoryDedicatedAllocateInfo dedicatedInfo{};
    dedicatedInfo.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicatedInfo.pNext = &importInfo;
    dedicatedInfo.image = image;

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.pNext = &dedicatedInfo;
    allocInfo.allocationSize = ahwbProps.allocationSize;
    allocInfo.memoryTypeIndex = memType.value();

    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (vkAllocateMemory(device_, &allocInfo, nullptr, &memory) != VK_SUCCESS) {
        VV_LOGE("vkAllocateMemory for AHardwareBuffer failed");
        vkDestroyImage(device_, image, nullptr);
        AHardwareBuffer_release(ahwb);
        return false;
    }
    if (vkBindImageMemory(device_, image, memory, 0) != VK_SUCCESS) {
        vkFreeMemory(device_, memory, nullptr);
        vkDestroyImage(device_, image, nullptr);
        AHardwareBuffer_release(ahwb);
        return false;
    }

    VkSamplerYcbcrConversion ycbcr = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkSamplerYcbcrConversionInfo convInfo{};
    convInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;

    if (isExternal && createSamplingResources && vkCreateSamplerYcbcrConversionKHR) {
        VkSamplerYcbcrConversionCreateInfo ycbcrInfo{};
        ycbcrInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO;
        ycbcrInfo.pNext = &extFormat;
        ycbcrInfo.format = VK_FORMAT_UNDEFINED;
        ycbcrInfo.ycbcrModel = fmtProps.suggestedYcbcrModel;
        ycbcrInfo.ycbcrRange = fmtProps.suggestedYcbcrRange;
        ycbcrInfo.components = fmtProps.samplerYcbcrConversionComponents;
        ycbcrInfo.xChromaOffset = fmtProps.suggestedXChromaOffset;
        ycbcrInfo.yChromaOffset = fmtProps.suggestedYChromaOffset;
        ycbcrInfo.chromaFilter = VK_FILTER_LINEAR;
        ycbcrInfo.forceExplicitReconstruction = VK_FALSE;
        if (vkCreateSamplerYcbcrConversionKHR(device_, &ycbcrInfo, nullptr, &ycbcr) == VK_SUCCESS) {
            convInfo.conversion = ycbcr;
        }
    }

    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.pNext = (ycbcr != VK_NULL_HANDLE) ? &convInfo : nullptr;
    viewInfo.image = image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = isExternal ? VK_FORMAT_UNDEFINED : fmtProps.format;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(device_, &viewInfo, nullptr, &view) != VK_SUCCESS) {
        if (ycbcr != VK_NULL_HANDLE && vkDestroySamplerYcbcrConversionKHR) {
            vkDestroySamplerYcbcrConversionKHR(device_, ycbcr, nullptr);
        }
        vkFreeMemory(device_, memory, nullptr);
        vkDestroyImage(device_, image, nullptr);
        AHardwareBuffer_release(ahwb);
        return false;
    }

    if (createSamplingResources) {
        VkSamplerCreateInfo samplerInfo{};
        samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        samplerInfo.pNext = (ycbcr != VK_NULL_HANDLE) ? &convInfo : nullptr;
        samplerInfo.magFilter = VK_FILTER_LINEAR;
        samplerInfo.minFilter = VK_FILTER_LINEAR;
        samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.maxAnisotropy = 1.0f;
        samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        samplerInfo.unnormalizedCoordinates = VK_FALSE;
        vkCreateSampler(device_, &samplerInfo, nullptr, &sampler);
    }

    out.ahwb = ahwb;
    out.image = image;
    out.memory = memory;
    out.view = view;
    out.ycbcrConversion = ycbcr;
    out.sampler = sampler;
    out.width = desc.width;
    out.height = desc.height;
    out.externalFormat = extFormat.externalFormat;
    out.format = fmtProps.format;
    out.currentLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
}

void VulkanContext::destroyImportedAhwbImage(ImportedAhwbImage& img) const {
    if (device_ != VK_NULL_HANDLE) {
        if (img.sampler != VK_NULL_HANDLE) vkDestroySampler(device_, img.sampler, nullptr);
        if (img.view != VK_NULL_HANDLE) vkDestroyImageView(device_, img.view, nullptr);
        if (img.ycbcrConversion != VK_NULL_HANDLE && vkDestroySamplerYcbcrConversionKHR) {
            vkDestroySamplerYcbcrConversionKHR(device_, img.ycbcrConversion, nullptr);
        }
        if (img.image != VK_NULL_HANDLE) vkDestroyImage(device_, img.image, nullptr);
        if (img.memory != VK_NULL_HANDLE) vkFreeMemory(device_, img.memory, nullptr);
    }
    if (img.ahwb != nullptr) {
        AHardwareBuffer_release(img.ahwb);
    }
    img = ImportedAhwbImage{};
}

bool VulkanContext::importAhwbBlobBuffer(
    AHardwareBuffer* ahwb, VkBufferUsageFlags usage, ImportedAhwbBuffer& out) const {
    if (!ahwb || !vkGetAndroidHardwareBufferPropertiesANDROID) {
        return false;
    }
    AHardwareBuffer_acquire(ahwb);
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(ahwb, &desc);

    VkAndroidHardwareBufferPropertiesANDROID ahwbProps{};
    ahwbProps.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
    if (vkGetAndroidHardwareBufferPropertiesANDROID(device_, ahwb, &ahwbProps) != VK_SUCCESS) {
        AHardwareBuffer_release(ahwb);
        return false;
    }

    VkExternalMemoryBufferCreateInfo extInfo{};
    extInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
    extInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

    VkBufferCreateInfo bufInfo{};
    bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufInfo.pNext = &extInfo;
    bufInfo.size = desc.width;
    bufInfo.usage = usage;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VkBuffer buffer = VK_NULL_HANDLE;
    if (vkCreateBuffer(device_, &bufInfo, nullptr, &buffer) != VK_SUCCESS) {
        AHardwareBuffer_release(ahwb);
        return false;
    }

    auto memType = findMemoryType(ahwbProps.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!memType.has_value()) {
        vkDestroyBuffer(device_, buffer, nullptr);
        AHardwareBuffer_release(ahwb);
        return false;
    }

    VkImportAndroidHardwareBufferInfoANDROID importInfo{};
    importInfo.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
    importInfo.buffer = ahwb;

    VkMemoryDedicatedAllocateInfo dedicatedInfo{};
    dedicatedInfo.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicatedInfo.pNext = &importInfo;
    dedicatedInfo.buffer = buffer;

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.pNext = &dedicatedInfo;
    allocInfo.allocationSize = ahwbProps.allocationSize;
    allocInfo.memoryTypeIndex = memType.value();

    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (vkAllocateMemory(device_, &allocInfo, nullptr, &memory) != VK_SUCCESS) {
        vkDestroyBuffer(device_, buffer, nullptr);
        AHardwareBuffer_release(ahwb);
        return false;
    }
    if (vkBindBufferMemory(device_, buffer, memory, 0) != VK_SUCCESS) {
        vkFreeMemory(device_, memory, nullptr);
        vkDestroyBuffer(device_, buffer, nullptr);
        AHardwareBuffer_release(ahwb);
        return false;
    }

    out.ahwb = ahwb;
    out.buffer = buffer;
    out.memory = memory;
    out.size = desc.width;
    return true;
}

void VulkanContext::destroyImportedAhwbBuffer(ImportedAhwbBuffer& buf) const {
    if (device_ != VK_NULL_HANDLE) {
        if (buf.buffer != VK_NULL_HANDLE) vkDestroyBuffer(device_, buf.buffer, nullptr);
        if (buf.memory != VK_NULL_HANDLE) vkFreeMemory(device_, buf.memory, nullptr);
    }
    if (buf.ahwb != nullptr) {
        AHardwareBuffer_release(buf.ahwb);
    }
    buf = ImportedAhwbBuffer{};
}

void VulkanContext::recordImageBarrier(
    VkCommandBuffer cmd, VkImage image,
    VkImageLayout oldLayout, VkImageLayout newLayout,
    VkAccessFlags srcAccess, VkAccessFlags dstAccess,
    VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) const {
    if (hasSynchronization2_ && vkCmdPipelineBarrier2Fn != nullptr) {
        VkImageMemoryBarrier2 barrier2{};
        barrier2.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barrier2.srcStageMask = static_cast<VkPipelineStageFlags2>(srcStage);
        barrier2.srcAccessMask = static_cast<VkAccessFlags2>(srcAccess);
        barrier2.dstStageMask = static_cast<VkPipelineStageFlags2>(dstStage);
        barrier2.dstAccessMask = static_cast<VkAccessFlags2>(dstAccess);
        barrier2.oldLayout = oldLayout;
        barrier2.newLayout = newLayout;
        barrier2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier2.image = image;
        barrier2.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &barrier2;
        vkCmdPipelineBarrier2Fn(cmd, &dep);
        return;
    }

    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

void VulkanContext::recordBufferBarrier(
    VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize size,
    VkAccessFlags srcAccess, VkAccessFlags dstAccess,
    VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) const {
    if (hasSynchronization2_ && vkCmdPipelineBarrier2Fn != nullptr) {
        VkBufferMemoryBarrier2 barrier2{};
        barrier2.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        barrier2.srcStageMask = static_cast<VkPipelineStageFlags2>(srcStage);
        barrier2.srcAccessMask = static_cast<VkAccessFlags2>(srcAccess);
        barrier2.dstStageMask = static_cast<VkPipelineStageFlags2>(dstStage);
        barrier2.dstAccessMask = static_cast<VkAccessFlags2>(dstAccess);
        barrier2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier2.buffer = buffer;
        barrier2.offset = 0;
        barrier2.size = size;

        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.bufferMemoryBarrierCount = 1;
        dep.pBufferMemoryBarriers = &barrier2;
        vkCmdPipelineBarrier2Fn(cmd, &dep);
        return;
    }

    VkBufferMemoryBarrier bufBarrier{};
    bufBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bufBarrier.srcAccessMask = srcAccess;
    bufBarrier.dstAccessMask = dstAccess;
    bufBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bufBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bufBarrier.buffer = buffer;
    bufBarrier.offset = 0;
    bufBarrier.size = size;
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 1, &bufBarrier, 0, nullptr);
}

VkQueryPool VulkanContext::createTimestampQueryPool(uint32_t queryCount) const {
    if (!supportsTimestamps_ || device_ == VK_NULL_HANDLE || queryCount == 0) {
        return VK_NULL_HANDLE;
    }
    VkQueryPoolCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount = queryCount;
    VkQueryPool pool = VK_NULL_HANDLE;
    if (vkCreateQueryPool(device_, &info, nullptr, &pool) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    return pool;
}

void VulkanContext::writeTimestamp(
    VkCommandBuffer cmd, VkQueryPool pool, uint32_t queryIndex) const {
    if (pool == VK_NULL_HANDLE || !supportsTimestamps_) {
        return;
    }
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, pool, queryIndex);
}

float VulkanContext::readGpuElapsedMs(
    VkQueryPool pool, uint32_t startQuery, uint32_t endQuery) const {
    if (pool == VK_NULL_HANDLE || !supportsTimestamps_ || timestampPeriodNs_ <= 0.0f) {
        return -1.0f;
    }
    uint64_t timestamps[2]{0, 0};
    const uint32_t count = (endQuery >= startQuery) ? 2u : 0u;
    if (count == 0) {
        return -1.0f;
    }
    VkResult res = vkGetQueryPoolResults(
        device_, pool, startQuery, count, sizeof(timestamps), timestamps,
        sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    if (res != VK_SUCCESS || timestamps[1] < timestamps[0]) {
        return -1.0f;
    }
    return static_cast<float>(timestamps[1] - timestamps[0]) * timestampPeriodNs_ * 1e-6f;
}

void VulkanContext::recordStageSample(PipelineStage stage, float cpuMs, float gpuMs) {
    const int idx = static_cast<int>(stage);
    if (idx < 0 || idx >= static_cast<int>(PipelineStage::STAGE_COUNT)) {
        return;
    }
    std::lock_guard<std::mutex> lock(statsMutex_);
    auto& ring = stageRings_[static_cast<size_t>(idx)];
    if (cpuMs >= 0.0f) {
        ring.cpuMs[ring.writeIdx] = cpuMs;
        ring.writeIdx = (ring.writeIdx + 1) % StageRing::kCapacity;
        if (ring.count < StageRing::kCapacity) {
            ring.count++;
        }
    }
    if (gpuMs >= 0.0f) {
        ring.gpuMs[ring.gpuWriteIdx] = gpuMs;
        ring.gpuWriteIdx = (ring.gpuWriteIdx + 1) % StageRing::kCapacity;
        if (ring.gpuCount < StageRing::kCapacity) {
            ring.gpuCount++;
        }
    }
}

std::array<StageStatsSnapshot, static_cast<size_t>(PipelineStage::STAGE_COUNT)>
VulkanContext::getStageStats() const {
    std::array<StageStatsSnapshot, static_cast<size_t>(PipelineStage::STAGE_COUNT)> out{};
    std::lock_guard<std::mutex> lock(statsMutex_);
    std::vector<float> sorted;
    sorted.reserve(StageRing::kCapacity);
    for (size_t s = 0; s < stageRings_.size(); ++s) {
        const auto& ring = stageRings_[s];
        if (ring.count > 0) {
            double sum = 0.0;
            sorted.assign(ring.cpuMs.begin(), ring.cpuMs.begin() + static_cast<ptrdiff_t>(ring.count));
            for (float v : sorted) {
                sum += static_cast<double>(v);
            }
            std::sort(sorted.begin(), sorted.end());
            const size_t p95Idx = std::min(sorted.size() - 1, (sorted.size() * 95) / 100);
            out[s].avgCpuMs = static_cast<float>(sum / static_cast<double>(ring.count));
            out[s].p95CpuMs = sorted[p95Idx];
            out[s].sampleCount = static_cast<float>(ring.count);
        }
        if (ring.gpuCount > 0) {
            double gsum = 0.0;
            for (size_t i = 0; i < ring.gpuCount; ++i) {
                gsum += static_cast<double>(ring.gpuMs[i]);
            }
            out[s].avgGpuMs = static_cast<float>(gsum / static_cast<double>(ring.gpuCount));
        } else {
            out[s].avgGpuMs = -1.0f;
        }
    }
    return out;
}

void VulkanContext::resetStageStats() {
    std::lock_guard<std::mutex> lock(statsMutex_);
    stageRings_ = {};
}

}  // namespace vulkan_vision
