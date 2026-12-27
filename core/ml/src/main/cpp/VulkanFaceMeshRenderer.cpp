#include "VulkanFaceMeshRenderer.h"
#include "FaceMeshTopology.h"
#include "Log.h"
#include "face_paint_pbr_frag_spv.h"
#include "face_paint_pbr_vert_spv.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace vulkan_vision {

namespace {

struct FacePbrPushConstants {
    float texTransform[16];     // 64 B
    float pbrParams[4];         // 16 B: metallic, roughness, sparkleStrength, opacity
    float lightDirAndTile[4];   // 16 B: xyz=key light, w=sparkle UV scale
    uint32_t outWidth;          // 4 B
    uint32_t outHeight;         // 4 B
    uint32_t flipY;             // 4 B
    uint32_t mirrorX;           // 4 B
    float ambientAndRim[4];     // 16 B: rgb=tint, w=rimIntensity
};
static_assert(sizeof(FacePbrPushConstants) == 128, "FacePbrPushConstants must be 128 bytes");

void setIdentity(float m[16]) {
    std::memset(m, 0, sizeof(float) * 16);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

void normalize3(float v[3]) {
    const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len > 1e-6f) {
        const float inv = 1.0f / len;
        v[0] *= inv;
        v[1] *= inv;
        v[2] *= inv;
    } else {
        v[0] = 0.0f;
        v[1] = 0.0f;
        v[2] = 1.0f;
    }
}

}  // namespace

VulkanFaceMeshRenderer::~VulkanFaceMeshRenderer() {
    shutdown();
}

bool VulkanFaceMeshRenderer::initialize() {
    if (initialized_) return true;
    auto& vk = VulkanContext::instance();
    if (!vk.isReady() || !vk.hasGraphicsQueue()) {
        VV_LOGW("VulkanFaceMeshRenderer: graphics queue unavailable; 3D PBR face mesh disabled");
        return false;
    }

    VkSamplerCreateInfo sampInfo{};
    sampInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampInfo.magFilter = VK_FILTER_LINEAR;
    sampInfo.minFilter = VK_FILTER_LINEAR;
    sampInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampInfo.maxAnisotropy = 1.0f;
    if (vkCreateSampler(vk.device(), &sampInfo, nullptr, &linearSampler_) != VK_SUCCESS) {
        VV_LOGE("VulkanFaceMeshRenderer: failed to create sampler");
        return false;
    }

    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2};
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    if (vkCreateDescriptorPool(vk.device(), &poolInfo, nullptr, &descriptorPool_) != VK_SUCCESS) {
        VV_LOGE("VulkanFaceMeshRenderer: failed to create descriptor pool");
        shutdown();
        return false;
    }

    if (!createBuffers() || !createPipeline()) {
        VV_LOGE("VulkanFaceMeshRenderer: failed to create buffers/pipeline");
        shutdown();
        return false;
    }

    VkDescriptorSetAllocateInfo dsAi{};
    dsAi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsAi.descriptorPool = descriptorPool_;
    dsAi.descriptorSetCount = 1;
    dsAi.pSetLayouts = &dsl_;
    if (vkAllocateDescriptorSets(vk.device(), &dsAi, &descriptorSet_) != VK_SUCCESS) {
        shutdown();
        return false;
    }

    initialized_ = true;
    VV_LOGI("VulkanFaceMeshRenderer initialized (468 verts / 898 tris Cook-Torrance GGX PBR)");
    return true;
}

void VulkanFaceMeshRenderer::shutdown() {
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();
    destroyFramebuffer();
    destroyTexture(albedo_);
    destroyTexture(normal_);
    if (dev != VK_NULL_HANDLE) {
        if (vertexMapped_ != nullptr && vertexMem_ != VK_NULL_HANDLE) {
            vkUnmapMemory(dev, vertexMem_);
        }
        if (vertexBuffer_ != VK_NULL_HANDLE) vkDestroyBuffer(dev, vertexBuffer_, nullptr);
        if (vertexMem_ != VK_NULL_HANDLE) vkFreeMemory(dev, vertexMem_, nullptr);
        if (indexBuffer_ != VK_NULL_HANDLE) vkDestroyBuffer(dev, indexBuffer_, nullptr);
        if (indexMem_ != VK_NULL_HANDLE) vkFreeMemory(dev, indexMem_, nullptr);
        if (pipeline_ != VK_NULL_HANDLE) vkDestroyPipeline(dev, pipeline_, nullptr);
        if (pipelineLayout_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, pipelineLayout_, nullptr);
        if (dsl_ != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, dsl_, nullptr);
        if (renderPass_ != VK_NULL_HANDLE) vkDestroyRenderPass(dev, renderPass_, nullptr);
        if (vertShader_ != VK_NULL_HANDLE) vkDestroyShaderModule(dev, vertShader_, nullptr);
        if (fragShader_ != VK_NULL_HANDLE) vkDestroyShaderModule(dev, fragShader_, nullptr);
        if (descriptorPool_ != VK_NULL_HANDLE) vkDestroyDescriptorPool(dev, descriptorPool_, nullptr);
        if (linearSampler_ != VK_NULL_HANDLE) vkDestroySampler(dev, linearSampler_, nullptr);
    }
    vertexMapped_ = nullptr;
    vertexBuffer_ = VK_NULL_HANDLE;
    vertexMem_ = VK_NULL_HANDLE;
    indexBuffer_ = VK_NULL_HANDLE;
    indexMem_ = VK_NULL_HANDLE;
    pipeline_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    dsl_ = VK_NULL_HANDLE;
    renderPass_ = VK_NULL_HANDLE;
    vertShader_ = VK_NULL_HANDLE;
    fragShader_ = VK_NULL_HANDLE;
    descriptorPool_ = VK_NULL_HANDLE;
    descriptorSet_ = VK_NULL_HANDLE;
    linearSampler_ = VK_NULL_HANDLE;
    defaultNormalReady_ = false;
    initialized_ = false;
}

bool VulkanFaceMeshRenderer::hasDrawableFrame() const {
    if (!initialized_) return false;
    const FaceMeshSnapshot snap = VulkanFaceMeshState::instance().snapshot();
    return snap.active && snap.hasMesh && snap.albedoVersion > 0;
}

bool VulkanFaceMeshRenderer::createBuffers() {
    auto& vk = VulkanContext::instance();
    const VkMemoryPropertyFlags hostProps =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    const VkDeviceSize vbSize = sizeof(Vertex) * kFaceMeshVertexCount;
    if (!vk.createBuffer(vbSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, hostProps, vertexBuffer_, vertexMem_)) {
        return false;
    }
    void* mapped = nullptr;
    if (vkMapMemory(vk.device(), vertexMem_, 0, vbSize, 0, &mapped) != VK_SUCCESS) {
        return false;
    }
    vertexMapped_ = static_cast<Vertex*>(mapped);
    std::memset(vertexMapped_, 0, vbSize);

    const VkDeviceSize ibSize = sizeof(uint16_t) * kFaceMeshIndexCount;
    if (!vk.createBuffer(ibSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, hostProps, indexBuffer_, indexMem_)) {
        return false;
    }
    mapped = nullptr;
    if (vkMapMemory(vk.device(), indexMem_, 0, ibSize, 0, &mapped) != VK_SUCCESS) {
        return false;
    }
    std::memcpy(mapped, kFaceMeshIndices, ibSize);
    vkUnmapMemory(vk.device(), indexMem_);
    return true;
}

bool VulkanFaceMeshRenderer::createPipeline() {
    auto& vk = VulkanContext::instance();
    VkDevice dev = vk.device();

    vertShader_ = vk.createShaderModule(
        shaders::kFacePaintPbrVertSpv, shaders::kFacePaintPbrVertSpvSizeBytes);
    fragShader_ = vk.createShaderModule(
        shaders::kFacePaintPbrFragSpv, shaders::kFacePaintPbrFragSpvSizeBytes);
    if (vertShader_ == VK_NULL_HANDLE || fragShader_ == VK_NULL_HANDLE) {
        return false;
    }

    VkAttachmentDescription colorAtt{};
    colorAtt.format = VK_FORMAT_R8G8B8A8_UNORM;
    colorAtt.samples = VK_SAMPLE_COUNT_1_BIT;
    colorAtt.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    colorAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    colorAtt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    colorAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    colorAtt.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    colorAtt.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    VkRenderPassCreateInfo rpInfo{};
    rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpInfo.attachmentCount = 1;
    rpInfo.pAttachments = &colorAtt;
    rpInfo.subpassCount = 1;
    rpInfo.pSubpasses = &subpass;
    if (vkCreateRenderPass(dev, &rpInfo, nullptr, &renderPass_) != VK_SUCCESS) {
        return false;
    }

    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    bindings[1] = {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dslInfo{};
    dslInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslInfo.bindingCount = 2;
    dslInfo.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(dev, &dslInfo, nullptr, &dsl_) != VK_SUCCESS) {
        return false;
    }

    VkPushConstantRange pcRange{};
    pcRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pcRange.offset = 0;
    pcRange.size = sizeof(FacePbrPushConstants);

    VkPipelineLayoutCreateInfo plInfo{};
    plInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plInfo.setLayoutCount = 1;
    plInfo.pSetLayouts = &dsl_;
    plInfo.pushConstantRangeCount = 1;
    plInfo.pPushConstantRanges = &pcRange;
    if (vkCreatePipelineLayout(dev, &plInfo, nullptr, &pipelineLayout_) != VK_SUCCESS) {
        return false;
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertShader_;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragShader_;
    stages[1].pName = "main";

    VkVertexInputBindingDescription bindingDesc{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrDescs[4]{};
    attrDescs[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, pos)};
    attrDescs[1] = {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, normal)};
    attrDescs[2] = {2, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, tangent)};
    attrDescs[3] = {3, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, uv)};

    VkPipelineVertexInputStateCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &bindingDesc;
    vi.vertexAttributeDescriptionCount = 4;
    vi.pVertexAttributeDescriptions = attrDescs;

    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp{};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{};
    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dynStates;

    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;  // Safe for both front (mirrored) and back cameras.
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState blendAtt{};
    blendAtt.blendEnable = VK_TRUE;
    blendAtt.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    blendAtt.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blendAtt.colorBlendOp = VK_BLEND_OP_ADD;
    blendAtt.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blendAtt.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blendAtt.alphaBlendOp = VK_BLEND_OP_ADD;
    blendAtt.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                              VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &blendAtt;

    VkGraphicsPipelineCreateInfo pipeInfo{};
    pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipeInfo.stageCount = 2;
    pipeInfo.pStages = stages;
    pipeInfo.pVertexInputState = &vi;
    pipeInfo.pInputAssemblyState = &ia;
    pipeInfo.pViewportState = &vp;
    pipeInfo.pRasterizationState = &rs;
    pipeInfo.pMultisampleState = &ms;
    pipeInfo.pColorBlendState = &cb;
    pipeInfo.pDynamicState = &dyn;
    pipeInfo.layout = pipelineLayout_;
    pipeInfo.renderPass = renderPass_;
    pipeInfo.subpass = 0;

    return vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &pipeline_) == VK_SUCCESS;
}

bool VulkanFaceMeshRenderer::ensureFramebuffer(VkImageView targetView, uint32_t width, uint32_t height) {
    if (framebuffer_ != VK_NULL_HANDLE && boundTargetView_ == targetView &&
        fbW_ == width && fbH_ == height) {
        return true;
    }
    destroyFramebuffer();
    VkFramebufferCreateInfo fbInfo{};
    fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbInfo.renderPass = renderPass_;
    fbInfo.attachmentCount = 1;
    fbInfo.pAttachments = &targetView;
    fbInfo.width = width;
    fbInfo.height = height;
    fbInfo.layers = 1;
    if (vkCreateFramebuffer(VulkanContext::instance().device(), &fbInfo, nullptr, &framebuffer_) != VK_SUCCESS) {
        return false;
    }
    boundTargetView_ = targetView;
    fbW_ = width;
    fbH_ = height;
    return true;
}

void VulkanFaceMeshRenderer::destroyFramebuffer() {
    VkDevice dev = VulkanContext::instance().device();
    if (dev != VK_NULL_HANDLE && framebuffer_ != VK_NULL_HANDLE) {
        vkDestroyFramebuffer(dev, framebuffer_, nullptr);
    }
    framebuffer_ = VK_NULL_HANDLE;
    boundTargetView_ = VK_NULL_HANDLE;
    fbW_ = fbH_ = 0;
}

void VulkanFaceMeshRenderer::destroyTexture(TextureSlot& slot) {
    VkDevice dev = VulkanContext::instance().device();
    if (dev != VK_NULL_HANDLE) {
        if (slot.stagingMapped != nullptr && slot.stagingMemory != VK_NULL_HANDLE) {
            vkUnmapMemory(dev, slot.stagingMemory);
        }
        if (slot.stagingBuffer != VK_NULL_HANDLE) vkDestroyBuffer(dev, slot.stagingBuffer, nullptr);
        if (slot.stagingMemory != VK_NULL_HANDLE) vkFreeMemory(dev, slot.stagingMemory, nullptr);
        if (slot.view != VK_NULL_HANDLE) vkDestroyImageView(dev, slot.view, nullptr);
        if (slot.image != VK_NULL_HANDLE) vkDestroyImage(dev, slot.image, nullptr);
        if (slot.memory != VK_NULL_HANDLE) vkFreeMemory(dev, slot.memory, nullptr);
    }
    slot = TextureSlot{};
}

bool VulkanFaceMeshRenderer::uploadTextureIfNeeded(
    VkCommandBuffer cmd, TextureSlot& slot, const RgbaTextureUpload& up) {
    if (up.width == 0 || up.height == 0 || up.pixels.empty()) return false;
    auto& vk = VulkanContext::instance();
    const VkDeviceSize byteSize = static_cast<VkDeviceSize>(up.pixels.size());

    if (slot.image == VK_NULL_HANDLE || slot.width != up.width || slot.height != up.height) {
        destroyTexture(slot);
        if (!vk.createDeviceLocalImage(
                up.width, up.height, VK_FORMAT_R8G8B8A8_UNORM,
                VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                slot.image, slot.memory, slot.view)) {
            return false;
        }
        const VkMemoryPropertyFlags hostProps =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if (!vk.createBuffer(byteSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, hostProps,
                             slot.stagingBuffer, slot.stagingMemory)) {
            destroyTexture(slot);
            return false;
        }
        if (vkMapMemory(vk.device(), slot.stagingMemory, 0, byteSize, 0, &slot.stagingMapped) != VK_SUCCESS) {
            destroyTexture(slot);
            return false;
        }
        slot.stagingSize = byteSize;
        slot.width = up.width;
        slot.height = up.height;
        slot.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }

    std::memcpy(slot.stagingMapped, up.pixels.data(), static_cast<size_t>(byteSize));
    vk.recordImageBarrier(cmd, slot.image,
                          slot.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          (slot.layout == VK_IMAGE_LAYOUT_UNDEFINED) ? 0 : VK_ACCESS_SHADER_READ_BIT,
                          VK_ACCESS_TRANSFER_WRITE_BIT,
                          (slot.layout == VK_IMAGE_LAYOUT_UNDEFINED)
                              ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                              : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {up.width, up.height, 1};
    vkCmdCopyBufferToImage(cmd, slot.stagingBuffer, slot.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    vk.recordImageBarrier(cmd, slot.image,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    slot.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    slot.uploadedVersion = up.version;
    return true;
}

void VulkanFaceMeshRenderer::createFallbackWhiteNormal(VkCommandBuffer cmd) {
    RgbaTextureUpload flat{};
    flat.width = 1;
    flat.height = 1;
    flat.version = 0;
    flat.pixels = {128, 128, 255, 255};  // Neutral tangent-space normal (0, 0, 1)
    if (uploadTextureIfNeeded(cmd, normal_, flat)) {
        defaultNormalReady_ = true;
    }
}

void VulkanFaceMeshRenderer::refreshDescriptorSet() {
    if (descriptorSet_ == VK_NULL_HANDLE || albedo_.view == VK_NULL_HANDLE || normal_.view == VK_NULL_HANDLE) {
        return;
    }
    VkDescriptorImageInfo albedoInfo{linearSampler_, albedo_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo normalInfo{linearSampler_, normal_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet writes[2]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptorSet_, 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &albedoInfo, nullptr, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptorSet_, 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &normalInfo, nullptr, nullptr};
    vkUpdateDescriptorSets(VulkanContext::instance().device(), 2, writes, 0, nullptr);
}

void VulkanFaceMeshRenderer::rebuildVertices(const FaceMeshSnapshot& snap, float aspectRatio) {
    std::array<std::array<float, 3>, kFaceMeshVertexCount> normals{};
    std::array<std::array<float, 3>, kFaceMeshVertexCount> tangents{};

    for (uint32_t i = 0; i < kFaceMeshVertexCount; ++i) {
        const uint32_t lmIdx = kFaceMeshLandmarkIndex[i];
        auto& v = vertexMapped_[i];
        v.pos[0] = snap.landmarks[lmIdx * 3u + 0u];
        v.pos[1] = snap.landmarks[lmIdx * 3u + 1u];
        v.pos[2] = snap.landmarks[lmIdx * 3u + 2u];
        v.uv[0] = kFaceMeshUVs[i * 2u + 0u];
        v.uv[1] = kFaceMeshUVs[i * 2u + 1u];
        normals[i] = {0.0f, 0.0f, 0.0f};
        tangents[i] = {0.0f, 0.0f, 0.0f};
    }

    float sumNz = 0.0f;
    for (uint32_t t = 0; t < kFaceMeshTriangleCount; ++t) {
        const uint16_t i0 = kFaceMeshIndices[t * 3u + 0u];
        const uint16_t i1 = kFaceMeshIndices[t * 3u + 1u];
        const uint16_t i2 = kFaceMeshIndices[t * 3u + 2u];
        const auto& v0 = vertexMapped_[i0];
        const auto& v1 = vertexMapped_[i1];
        const auto& v2 = vertexMapped_[i2];

        const float e1x = (v1.pos[0] - v0.pos[0]) * aspectRatio;
        const float e1y = -(v1.pos[1] - v0.pos[1]);
        const float e1z = -(v1.pos[2] - v0.pos[2]) * 0.85f;
        const float e2x = (v2.pos[0] - v0.pos[0]) * aspectRatio;
        const float e2y = -(v2.pos[1] - v0.pos[1]);
        const float e2z = -(v2.pos[2] - v0.pos[2]) * 0.85f;

        const float nx = e1y * e2z - e1z * e2y;
        const float ny = e1z * e2x - e1x * e2z;
        const float nz = e1x * e2y - e1y * e2x;
        sumNz += nz;

        for (uint16_t idx : {i0, i1, i2}) {
            normals[idx][0] += nx;
            normals[idx][1] += ny;
            normals[idx][2] += nz;
        }

        const float du1 = v1.uv[0] - v0.uv[0];
        const float dv1 = v1.uv[1] - v0.uv[1];
        const float du2 = v2.uv[0] - v0.uv[0];
        const float dv2 = v2.uv[1] - v0.uv[1];
        const float det = du1 * dv2 - du2 * dv1;
        if (std::fabs(det) > 1e-6f) {
            const float invDet = 1.0f / det;
            const float tx = (dv2 * e1x - dv1 * e2x) * invDet;
            const float ty = (dv2 * e1y - dv1 * e2y) * invDet;
            const float tz = (dv2 * e1z - dv1 * e2z) * invDet;
            for (uint16_t idx : {i0, i1, i2}) {
                tangents[idx][0] += tx;
                tangents[idx][1] += ty;
                tangents[idx][2] += tz;
            }
        }
    }

    const float normalSign = (sumNz < 0.0f) ? -1.0f : 1.0f;
    for (uint32_t i = 0; i < kFaceMeshVertexCount; ++i) {
        auto& v = vertexMapped_[i];
        v.normal[0] = normals[i][0] * normalSign;
        v.normal[1] = normals[i][1] * normalSign;
        v.normal[2] = normals[i][2] * normalSign;
        normalize3(v.normal);

        v.tangent[0] = tangents[i][0];
        v.tangent[1] = tangents[i][1];
        v.tangent[2] = tangents[i][2];
        normalize3(v.tangent);
    }
}

bool VulkanFaceMeshRenderer::recordPass(
    VkCommandBuffer cmd,
    VkImage targetImage,
    VkImageView targetView,
    uint32_t outW,
    uint32_t outH,
    const float* meshToScreen16,
    uint32_t flipY) {
    if (!initialized_ || !cmd || !targetImage || !targetView || outW == 0 || outH == 0) {
        return false;
    }

    auto& state = VulkanFaceMeshState::instance();
    const FaceMeshSnapshot snap = state.snapshot();
    if (!snap.active || !snap.hasMesh || snap.albedoVersion == 0) {
        return false;
    }

    bool descriptorDirty = false;
    RgbaTextureUpload albedoUp{};
    if (state.copyAlbedoIfNewer(albedo_.uploadedVersion, albedoUp)) {
        if (!uploadTextureIfNeeded(cmd, albedo_, albedoUp)) return false;
        descriptorDirty = true;
    }
    if (albedo_.view == VK_NULL_HANDLE) return false;

    RgbaTextureUpload normalUp{};
    if (state.copyNormalIfNewer(normal_.uploadedVersion, normalUp)) {
        if (!uploadTextureIfNeeded(cmd, normal_, normalUp)) return false;
        descriptorDirty = true;
    } else if (!defaultNormalReady_ && normal_.view == VK_NULL_HANDLE) {
        createFallbackWhiteNormal(cmd);
        descriptorDirty = true;
    }
    if (normal_.view == VK_NULL_HANDLE) return false;

    if (descriptorDirty) {
        refreshDescriptorSet();
    }

    if (!ensureFramebuffer(targetView, outW, outH)) {
        return false;
    }

    rebuildVertices(snap, static_cast<float>(outW) / static_cast<float>(outH));

    auto& vk = VulkanContext::instance();
    vk.recordImageBarrier(cmd, targetImage,
                          VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          VK_ACCESS_SHADER_WRITE_BIT,
                          VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);

    VkRenderPassBeginInfo rpBegin{};
    rpBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpBegin.renderPass = renderPass_;
    rpBegin.framebuffer = framebuffer_;
    rpBegin.renderArea.offset = {0, 0};
    rpBegin.renderArea.extent = {outW, outH};
    vkCmdBeginRenderPass(cmd, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport viewport{0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH), 0.0f, 1.0f};
    VkRect2D scissor{{0, 0}, {outW, outH}};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_, 0, 1,
                            &descriptorSet_, 0, nullptr);

    FacePbrPushConstants pc{};
    if (meshToScreen16) {
        std::memcpy(pc.texTransform, meshToScreen16, sizeof(pc.texTransform));
    } else {
        setIdentity(pc.texTransform);
        if (snap.imageWidth > 0 && snap.imageHeight > 0 && outW > 0 && outH > 0) {
            const float imgAspect = static_cast<float>(snap.imageWidth) / static_cast<float>(snap.imageHeight);
            const float viewAspect = static_cast<float>(outW) / static_cast<float>(outH);
            if (imgAspect > viewAspect) {
                const float scaleX = imgAspect / viewAspect;
                pc.texTransform[0] = scaleX;
                pc.texTransform[12] = -(scaleX - 1.0f) * 0.5f;
            } else if (viewAspect > imgAspect) {
                const float scaleY = viewAspect / imgAspect;
                pc.texTransform[5] = scaleY;
                pc.texTransform[13] = -(scaleY - 1.0f) * 0.5f;
            }
        }
    }
    pc.pbrParams[0] = snap.pbr.metallic;
    pc.pbrParams[1] = snap.pbr.roughness;
    pc.pbrParams[2] = snap.pbr.sparkleStrength;
    pc.pbrParams[3] = snap.pbr.opacity;
    pc.lightDirAndTile[0] = 0.35f;
    pc.lightDirAndTile[1] = 0.55f;
    pc.lightDirAndTile[2] = 0.76f;
    pc.lightDirAndTile[3] = snap.pbr.sparkleUvScale;
    pc.outWidth = outW;
    pc.outHeight = outH;
    pc.flipY = flipY;
    pc.mirrorX = snap.mirrorX ? 1u : 0u;
    pc.ambientAndRim[0] = 0.85f;
    pc.ambientAndRim[1] = 0.92f;
    pc.ambientAndRim[2] = 1.0f;
    pc.ambientAndRim[3] = 0.45f;

    vkCmdPushConstants(cmd, pipelineLayout_,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(pc), &pc);

    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer_, &offset);
    vkCmdBindIndexBuffer(cmd, indexBuffer_, 0, VK_INDEX_TYPE_UINT16);
    vkCmdDrawIndexed(cmd, kFaceMeshIndexCount, 1, 0, 0, 0);

    vkCmdEndRenderPass(cmd);
    return true;
}

}  // namespace vulkan_vision
