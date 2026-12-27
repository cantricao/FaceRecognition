#pragma once

#include <android/hardware_buffer.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#include <array>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace vulkan_vision {

enum class PipelineStage : int32_t {
    ACQUIRE_AHWB = 0,
    YUV_TO_RGBA = 1,
    PREPROCESS_BLOB = 2,
    INFERENCE = 3,
    POSTPROCESS = 4,
    AGSL_CROP = 5,
    CAMERA_EFFECT_RENDER = 6,
    TOTAL_END_TO_END = 7,
    STAGE_COUNT = 8,
};

struct StageStatsSnapshot {
    float avgCpuMs = 0.0f;
    float p95CpuMs = 0.0f;
    float avgGpuMs = 0.0f;
    float sampleCount = 0.0f;
};

class VulkanContext {
public:
    static VulkanContext& instance();

    bool initialize();
    void shutdown();

    bool isReady() const { return ready_; }
    bool hasExternalFenceFd() const { return hasExternalFenceFd_; }
    bool hasVulkan13() const { return apiVersion_ >= VK_API_VERSION_1_3; }
    bool hasSynchronization2() const { return hasSynchronization2_; }
    bool hasMaintenance4() const { return hasMaintenance4_; }
    bool hasGraphicsQueue() const { return hasGraphicsQueue_; }
    uint32_t apiVersion() const { return apiVersion_; }
    float timestampPeriodNs() const { return timestampPeriodNs_; }
    const std::string& deviceName() const { return deviceName_; }
    std::string buildInfoSummary() const;

    VkInstance vkInstance() const { return instance_; }
    VkPhysicalDevice physicalDevice() const { return physicalDevice_; }
    VkDevice device() const { return device_; }
    VkQueue queue() const { return queue_; }
    uint32_t queueFamilyIndex() const { return queueFamilyIndex_; }
    VkCommandPool commandPool() const { return commandPool_; }
    std::mutex& queueMutex() { return queueMutex_; }

    std::optional<uint32_t> findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags required) const;

    VkCommandBuffer beginSingleTimeCommand();
    bool endAndSubmitSingleTimeCommand(VkCommandBuffer cmd, int* outSyncFenceFd = nullptr);

    // Extension & Vulkan 1.3 function pointers
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID vkGetAndroidHardwareBufferPropertiesANDROID = nullptr;
    PFN_vkGetMemoryAndroidHardwareBufferANDROID vkGetMemoryAndroidHardwareBufferANDROID = nullptr;
    PFN_vkCreateSamplerYcbcrConversionKHR vkCreateSamplerYcbcrConversionKHR = nullptr;
    PFN_vkDestroySamplerYcbcrConversionKHR vkDestroySamplerYcbcrConversionKHR = nullptr;
    PFN_vkGetFenceFdKHR vkGetFenceFdKHR = nullptr;
    PFN_vkCmdPipelineBarrier2 vkCmdPipelineBarrier2Fn = nullptr;

    VkShaderModule createShaderModule(const uint32_t* code, size_t sizeBytes) const;

    // Helpers for device-local staging images / buffers
    bool createDeviceLocalImage(uint32_t width, uint32_t height, VkFormat format,
                                VkImageUsageFlags usage, VkImage& outImage,
                                VkDeviceMemory& outMemory, VkImageView& outView) const;
    bool createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props,
                      VkBuffer& outBuffer, VkDeviceMemory& outMemory) const;

    // GPU timestamp profiling (Vulkan VK_QUERY_TYPE_TIMESTAMP)
    VkQueryPool createTimestampQueryPool(uint32_t queryCount) const;
    void writeTimestamp(VkCommandBuffer cmd, VkQueryPool pool, uint32_t queryIndex) const;
    float readGpuElapsedMs(VkQueryPool pool, uint32_t startQuery, uint32_t endQuery) const;

    // Thread-safe per-stage latency tracking (CPU + GPU)
    void recordStageSample(PipelineStage stage, float cpuMs, float gpuMs = -1.0f);
    std::array<StageStatsSnapshot, static_cast<size_t>(PipelineStage::STAGE_COUNT)> getStageStats() const;
    void resetStageStats();

    // Imports an AHardwareBuffer into a VkImage (with optional YCbCr conversion for external formats).
    struct ImportedAhwbImage {
        AHardwareBuffer* ahwb = nullptr;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkSamplerYcbcrConversion ycbcrConversion = VK_NULL_HANDLE;
        VkSampler sampler = VK_NULL_HANDLE;
        uint32_t width = 0;
        uint32_t height = 0;
        uint64_t externalFormat = 0;
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkImageLayout currentLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    };

    bool importAhwbImage(AHardwareBuffer* ahwb, VkImageUsageFlags usage,
                         bool createSamplingResources, ImportedAhwbImage& out) const;
    void destroyImportedAhwbImage(ImportedAhwbImage& img) const;

    // Imports an AHARDWAREBUFFER_FORMAT_BLOB as a VkBuffer storage buffer.
    struct ImportedAhwbBuffer {
        AHardwareBuffer* ahwb = nullptr;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
    };

    bool importAhwbBlobBuffer(AHardwareBuffer* ahwb, VkBufferUsageFlags usage,
                              ImportedAhwbBuffer& out) const;
    void destroyImportedAhwbBuffer(ImportedAhwbBuffer& buf) const;

    void recordImageBarrier(VkCommandBuffer cmd, VkImage image,
                            VkImageLayout oldLayout, VkImageLayout newLayout,
                            VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                            VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) const;

    void recordBufferBarrier(VkCommandBuffer cmd, VkBuffer buffer,
                             VkDeviceSize size,
                             VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                             VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) const;

    VulkanContext() = default;
    ~VulkanContext();

private:
    bool createInstance();
    bool selectPhysicalDevice();
    bool createDevice();
    bool loadExtensionFunctions();

    struct StageRing {
        static constexpr size_t kCapacity = 128;
        std::array<float, kCapacity> cpuMs{};
        std::array<float, kCapacity> gpuMs{};
        size_t count = 0;
        size_t gpuCount = 0;
        size_t writeIdx = 0;
        size_t gpuWriteIdx = 0;
    };

    bool ready_ = false;
    bool hasExternalFenceFd_ = false;
    bool hasSynchronization2_ = false;
    bool hasMaintenance4_ = false;
    bool hasGraphicsQueue_ = false;
    bool supportsTimestamps_ = false;
    uint32_t apiVersion_ = VK_API_VERSION_1_1;
    float timestampPeriodNs_ = 0.0f;
    std::string deviceName_ = "Unknown";
    std::mutex initMutex_;
    std::mutex queueMutex_;
    mutable std::mutex statsMutex_;
    std::array<StageRing, static_cast<size_t>(PipelineStage::STAGE_COUNT)> stageRings_{};

    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memoryProperties_{};
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t queueFamilyIndex_ = 0;
    VkCommandPool commandPool_ = VK_NULL_HANDLE;
};

}  // namespace vulkan_vision
