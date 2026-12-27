#pragma once

#include "VulkanContext.h"
#include "VulkanFaceMeshRenderer.h"

#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace vulkan_vision {

class VulkanCameraRenderer {
public:
    VulkanCameraRenderer() = default;
    ~VulkanCameraRenderer();

    bool initialize();
    void shutdown();

    bool registerOutputWindow(ANativeWindow* window);
    void unregisterOutputWindow(ANativeWindow* window);

    // Renders an external camera AHardwareBuffer with ACES tone-mapping and GPU SDF face overlays
    // directly into the output ANativeWindow's VkSwapchainKHR.
    bool renderToWindow(
        AHardwareBuffer* cameraAhwb,
        int64_t timestampNs,
        const float* texTransform16,
        ANativeWindow* window,
        float exposure = 1.0f,
        float contrast = 1.05f,
        float saturation = 1.08f,
        float vignette = 0.12f);

    // Applies the same Vulkan compute tone-mapping + SDF overlay pass between two RGBA AHardwareBuffers
    // for CameraX ImageCapture (VulkanImageEffect).
    bool renderEffectToAhwb(
        AHardwareBuffer* srcAhwb,
        AHardwareBuffer* dstAhwb,
        const float* texTransform16,
        float exposure = 1.0f,
        float contrast = 1.05f,
        float saturation = 1.08f,
        float vignette = 0.12f);

private:
    struct FormatPipeline {
        VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkSamplerYcbcrConversion ycbcr = VK_NULL_HANDLE;
        VkSampler immutableSampler = VK_NULL_HANDLE;
    };

    struct SwapchainTarget {
        ANativeWindow* window = nullptr;
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
        VkExtent2D extent{0, 0};
        std::vector<VkImage> images;
        VkSemaphore imageAvailable = VK_NULL_HANDLE;
        VkSemaphore renderFinished = VK_NULL_HANDLE;
    };

    bool ensureStaging(uint32_t width, uint32_t height);
    void destroyStaging();
    bool ensureOverlaySsbo();
    void destroyOverlaySsbo();
    FormatPipeline* getOrCreatePipeline(const VulkanContext::ImportedAhwbImage& src);
    bool ensureSwapchain(SwapchainTarget& target, uint32_t preferredW, uint32_t preferredH);
    void destroySwapchain(SwapchainTarget& target);

    std::mutex mutex_;
    bool initialized_ = false;
    VkShaderModule effectShader_ = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;

    uint32_t stagingW_ = 0;
    uint32_t stagingH_ = 0;
    VkImage stagingImage_ = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem_ = VK_NULL_HANDLE;
    VkImageView stagingView_ = VK_NULL_HANDLE;

    VkBuffer overlayBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory overlayMem_ = VK_NULL_HANDLE;
    void* overlayMapped_ = nullptr;

    std::unordered_map<uint64_t, FormatPipeline> pipelines_;
    std::unordered_map<ANativeWindow*, SwapchainTarget> targets_;
    VulkanFaceMeshRenderer faceMeshRenderer_;
};

}  // namespace vulkan_vision
