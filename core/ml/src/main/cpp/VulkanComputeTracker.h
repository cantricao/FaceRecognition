#pragma once

#include "VulkanContext.h"
#include "VulkanOverlayState.h"

#include <android/hardware_buffer.h>
#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <mutex>
#include <vector>

namespace vulkan_vision {

constexpr uint32_t kTrackerPyramidLevels = 3;
constexpr uint32_t kTrackerThumbArea = 121;  // 11x11 normalized NCC template
constexpr uint32_t kMaxTrackerWidth = 320;

// Mirrors std430 GpuTrackState in tracking_lk_ncc.comp (640 bytes, 16-byte aligned).
struct alignas(16) GpuTrackState {
    float rectNorm[4]{};                       // offset 0
    float color[4]{};                          // offset 16
    float params[4]{};                         // offset 32 (conf, strokePx, radiusPx, lmCount)
    float meta[4]{};                           // offset 48 (corr, alive, validKps, pad)
    float landmarks[kMaxLandmarksPerBox][2]{}; // offset 64 (80 bytes)
    float templateThumb[kTrackerThumbArea]{};  // offset 144 (484 bytes)
    float padEnd[3]{};                         // offset 628 -> 640 bytes
};
static_assert(sizeof(GpuTrackState) == 640, "GpuTrackState must match GLSL std430 size");

struct alignas(16) GpuTrackStateSsbo {
    uint32_t count = 0;
    uint32_t mode = 0;            // 0 = seed, 1 = track
    uint32_t activeOutCount = 0;
    uint32_t pad = 0;
    GpuTrackState tracks[kMaxOverlayBoxes]{};
};
static_assert(offsetof(GpuTrackStateSsbo, tracks) == 16, "TrackStateSsbo header must be 16 bytes");

/**
 * Zero-AHardwareBuffer_lock Vulkan 1.3 compute tracker:
 * - Downsamples upright camera RGBA8 AHardwareBuffer directly to a 3-level R32F luma pyramid on GPU.
 * - Runs parallel pyramidal Lucas-Kanade optical flow + forward-backward check + 11x11 NCC
 *   validation (1 workgroup per face, 16 threads = 4x4 keypoints) in tracking_lk_ncc.comp.
 * - Writes updated boxes and landmarks straight into the shared GPU overlay SSBO (same std430
 *   layout as camera_effect_tonemap_overlay.comp binding 2).
 */
class VulkanComputeTracker {
public:
    static VulkanComputeTracker& instance();

    bool initialize();
    void shutdown();

    bool isReady() const { return initialized_; }

    // Seeds GPU appearance templates & overlay SSBO from detector output without locking AHWB.
    bool setDetectionsFromAhwb(AHardwareBuffer* rgbaAhwb,
                               const std::vector<GpuDetection>& boxes,
                               int64_t timestampNs);

    // Tracks active faces directly on GPU without locking AHWB.
    // Returns false if GPU tracking is unavailable or lost any face (caller triggers re-detection).
    bool trackFromAhwb(AHardwareBuffer* rgbaAhwb,
                       int64_t timestampNs,
                       std::vector<DetectionResult>& outResults);

    void reset();

    // Copies the latest GPU-written OverlaySsboData (4 KB metadata only, zero image pixels)
    // when Vulkan tracking produced the most recent overlay frame.
    bool copyLatestGpuOverlay(OverlaySsboData& out);

private:
    struct LumaLevel {
        uint32_t width = 0;
        uint32_t height = 0;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    };

    using LumaPyramid = std::array<LumaLevel, kTrackerPyramidLevels>;

    bool ensurePipelines();
    bool ensurePyramids(uint32_t srcW, uint32_t srcH);
    bool ensureBuffers();
    void destroyPyramids();
    void destroyBuffers();
    bool executePassLocked(AHardwareBuffer* rgbaAhwb, uint32_t mode, uint32_t faceCount,
                           bool usePrevPyramid);

    mutable std::mutex mutex_;
    bool initialized_ = false;
    bool hasPrevFrame_ = false;
    bool gpuOverlayActive_ = false;
    uint32_t activeFaceCount_ = 0;
    uint32_t lastSrcW_ = 0;
    uint32_t lastSrcH_ = 0;
    int prevIdx_ = 0;
    int currIdx_ = 1;
    std::array<LumaPyramid, 2> pyramids_{};

    VkSampler nearestSampler_ = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;

    VkShaderModule downsampleShader_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout downsampleDsl_ = VK_NULL_HANDLE;
    VkPipelineLayout downsampleLayout_ = VK_NULL_HANDLE;
    VkPipeline downsamplePipeline_ = VK_NULL_HANDLE;

    VkShaderModule trackShader_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout trackDsl_ = VK_NULL_HANDLE;
    VkPipelineLayout trackLayout_ = VK_NULL_HANDLE;
    VkPipeline trackPipeline_ = VK_NULL_HANDLE;

    VkBuffer trackStateBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory trackStateMem_ = VK_NULL_HANDLE;
    GpuTrackStateSsbo* trackStateMapped_ = nullptr;

    VkBuffer overlayBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory overlayMem_ = VK_NULL_HANDLE;
    OverlaySsboData* overlayMapped_ = nullptr;
};

}  // namespace vulkan_vision
