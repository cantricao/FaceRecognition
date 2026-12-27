#pragma once

#include "VulkanContext.h"
#include "VulkanFaceMeshState.h"

#include <vulkan/vulkan.h>

#include <cstdint>

namespace vulkan_vision {

/**
 * Vulkan 1.3 graphics PBR face-mesh renderer compositing an offscreen Jetpack Ink 512x512 UV
 * texture with a tangent-space sparkle normal map directly onto VulkanCameraRenderer's staging
 * image inside the same VkCommandBuffer (zero extra swapchain pass, zero readback).
 */
class VulkanFaceMeshRenderer {
public:
    VulkanFaceMeshRenderer() = default;
    ~VulkanFaceMeshRenderer();

    bool initialize();
    void shutdown();

    bool isReady() const { return initialized_; }
    void invalidateFramebuffer() { destroyFramebuffer(); }

    // Checks if active 3D face mesh + Ink UV albedo are ready to draw this frame.
    bool hasDrawableFrame() const;

    // Records dirty texture uploads + graphics PBR render pass into cmd.
    // Caller must have transitioned targetImage to VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
    // or GENERAL (this function transitions targetImage to COLOR_ATTACHMENT_OPTIMAL and leaves
    // it in COLOR_ATTACHMENT_OPTIMAL on success).
    bool recordPass(
        VkCommandBuffer cmd,
        VkImage targetImage,
        VkImageView targetView,
        uint32_t outW,
        uint32_t outH,
        const float* meshToScreen16 = nullptr,
        uint32_t flipY = 0);

private:
    struct Vertex {
        float pos[3];
        float normal[3];
        float tangent[3];
        float uv[2];
    };

    struct TextureSlot {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkBuffer stagingBuffer = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        void* stagingMapped = nullptr;
        VkDeviceSize stagingSize = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        uint64_t uploadedVersion = 0;
    };

    bool createPipeline();
    bool createBuffers();
    bool ensureFramebuffer(VkImageView targetView, uint32_t width, uint32_t height);
    void destroyFramebuffer();
    bool uploadTextureIfNeeded(VkCommandBuffer cmd, TextureSlot& slot, const RgbaTextureUpload& up);
    void createFallbackWhiteNormal(VkCommandBuffer cmd);
    void destroyTexture(TextureSlot& slot);
    void rebuildVertices(const FaceMeshSnapshot& snap, float aspectRatio);
    void refreshDescriptorSet();

    bool initialized_ = false;
    VkShaderModule vertShader_ = VK_NULL_HANDLE;
    VkShaderModule fragShader_ = VK_NULL_HANDLE;
    VkRenderPass renderPass_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkSampler linearSampler_ = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;
    VkDescriptorSet descriptorSet_ = VK_NULL_HANDLE;

    VkBuffer vertexBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory vertexMem_ = VK_NULL_HANDLE;
    Vertex* vertexMapped_ = nullptr;

    VkBuffer indexBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory indexMem_ = VK_NULL_HANDLE;

    TextureSlot albedo_{};
    TextureSlot normal_{};
    bool defaultNormalReady_ = false;

    VkFramebuffer framebuffer_ = VK_NULL_HANDLE;
    VkImageView boundTargetView_ = VK_NULL_HANDLE;
    uint32_t fbW_ = 0;
    uint32_t fbH_ = 0;
};

}  // namespace vulkan_vision
