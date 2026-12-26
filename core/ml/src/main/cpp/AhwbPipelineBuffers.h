#pragma once

#include "VulkanContext.h"

#include <android/hardware_buffer.h>
#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace vulkan_vision {

struct PreprocessedBlobResult {
    AHardwareBuffer* blobAhwb = nullptr; // Owned by AhwbPipelineBuffers (caller must not release)
    int syncFenceFd = -1;                // Owned by caller if >= 0
};

class AhwbPipelineBuffers {
public:
    static AhwbPipelineBuffers& instance();

    bool initialize();
    void shutdown();

    // Converts an external camera AHardwareBuffer (YUV/PRIVATE/RGBA) into an upright RGBA8 AHardwareBuffer.
    // Returns a borrowed pointer valid until the ring wraps (3 frames); caller may AHardwareBuffer_acquire if retaining.
    AHardwareBuffer* convertCameraAhwbToUprightRgba(
        AHardwareBuffer* srcAhwb,
        uint32_t rotationDegrees,
        bool mirrorHorizontal,
        uint32_t* outWidth = nullptr,
        uint32_t* outHeight = nullptr);

    // Preprocesses an RGBA8 AHardwareBuffer (full frame or AGSL-cropped face) into a persistent
    // AHARDWAREBUFFER_FORMAT_BLOB containing NHWC float32 values: (rgb * 255 - mean) * invScale.
    PreprocessedBlobResult preprocessRgbaToBlob(
        AHardwareBuffer* rgbaAhwb,
        uint32_t dstWidth,
        uint32_t dstHeight,
        float mean = 127.5f,
        float invScale = 1.0f / 127.5f,
        float cropX = 0.0f,
        float cropY = 0.0f,
        float cropW = 1.0f,
        float cropH = 1.0f);

    // Allocates an RGBA8 AHardwareBuffer suitable for CPU read and GPU sample/transfer.
    static AHardwareBuffer* allocateRgbaAhwb(uint32_t width, uint32_t height, bool gpuColorOutput = false);

private:
    struct FormatPipeline {
        VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkSamplerYcbcrConversion ycbcr = VK_NULL_HANDLE;
        VkSampler immutableSampler = VK_NULL_HANDLE;
    };

    struct BlobSlot {
        uint32_t width = 0;
        uint32_t height = 0;
        size_t byteSize = 0;
        VulkanContext::ImportedAhwbBuffer imported{};
    };

    bool ensureRingSize(uint32_t width, uint32_t height);
    bool ensureYuvStagingSize(uint32_t width, uint32_t height);
    bool ensureBlobPipeline();
    BlobSlot* getOrCreateBlobSlot(uint32_t dstW, uint32_t dstH);
    FormatPipeline* getOrCreateYuvPipeline(const VulkanContext::ImportedAhwbImage& src);

    void destroyYuvStaging();
    void destroyRing();
    void destroyBlobSlot(BlobSlot& slot);

    std::mutex mutex_;
    bool initialized_ = false;

    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;
    VkShaderModule yuvShader_ = VK_NULL_HANDLE;
    VkShaderModule blobShader_ = VK_NULL_HANDLE;

    // Staging device-local image for YUV->RGBA compute (avoids STORAGE_BIT on AHardwareBuffer)
    uint32_t stagingW_ = 0;
    uint32_t stagingH_ = 0;
    VkImage stagingImage_ = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem_ = VK_NULL_HANDLE;
    VkImageView stagingView_ = VK_NULL_HANDLE;

    // Ring buffer of upright RGBA8 AHardwareBuffers
    static constexpr size_t kRingSize = 3;
    uint32_t ringW_ = 0;
    uint32_t ringH_ = 0;
    size_t ringIndex_ = 0;
    std::array<VulkanContext::ImportedAhwbImage, kRingSize> ring_{};

    // Cached YUV compute pipelines keyed by (externalFormat ^ (format << 32))
    std::unordered_map<uint64_t, FormatPipeline> yuvPipelines_;

    // Blob preprocessing pipeline
    VkDescriptorSetLayout blobDsl_ = VK_NULL_HANDLE;
    VkPipelineLayout blobLayout_ = VK_NULL_HANDLE;
    VkPipeline blobPipeline_ = VK_NULL_HANDLE;
    std::unordered_map<uint64_t, BlobSlot> blobSlots_;
};

}  // namespace vulkan_vision
