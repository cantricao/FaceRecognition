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
constexpr uint32_t kTrackerInFlightSlots = 3;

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
 * Zero-AHardwareBuffer_lock Vulkan 1.3 compute tracker with triple-buffered async fence ring:
 * - Uses a dedicated RESET_COMMAND_BUFFER command pool and 3 in-flight slots with pre-allocated
 *   command buffers, fences, descriptor sets, luma pyramids, track-state buffers, and overlay SSBOs.
 * - Submits GPU LK+NCC tracking asynchronously without blocking on vkWaitForFences per frame;
 *   only waits when wrapping the 3-slot ring or during shutdown().
 * - Harvests completed track status (alive / NCC >= 0.40) non-blockingly via vkGetFenceStatus.
 * - Exposes the GPU-written overlay VkBuffer directly for VulkanCameraRenderer binding (zero 4 KB copy).
 */
class VulkanComputeTracker {
public:
    // RAII guard holding mutex_ so the renderer can bind the tracker's VkBuffer directly
    // at descriptor binding 2 without racing slot recycling or shutdown().
    // Lock order invariant: always acquire VulkanComputeTracker::mutex_ before VulkanContext::queueMutex().
    struct OverlayBufferBorrow {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
        std::unique_lock<std::mutex> lock;

        bool valid() const { return buffer != VK_NULL_HANDLE; }
    };

    static VulkanComputeTracker& instance();

    bool initialize();
    void shutdown();

    bool isReady() const { return initialized_; }

    // Seeds GPU appearance templates & overlay SSBO from detector output asynchronously.
    bool setDetectionsFromAhwb(AHardwareBuffer* rgbaAhwb,
                               const std::vector<GpuDetection>& boxes,
                               int64_t timestampNs);

    // Submits GPU tracking asynchronously without locking AHWB or stalling on the new frame's fence.
    // Harvests completed previous slots non-blockingly via vkGetFenceStatus; returns false if
    // GPU tracking is unavailable or any previously completed frame lost a face (triggers re-detection).
    bool trackFromAhwb(AHardwareBuffer* rgbaAhwb,
                       int64_t timestampNs,
                       std::vector<DetectionResult>& outResults);

    void reset();

    // Borrows the latest GPU-written overlay VkBuffer directly (zero 4 KB CPU memcpy).
    OverlayBufferBorrow borrowLatestGpuOverlayBuffer();

    // Fallback metadata copy helper (unused by zero-copy VulkanCameraRenderer path).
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

    struct FrameSlot {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkQueryPool queryPool = VK_NULL_HANDLE;
        std::array<VkDescriptorSet, kTrackerPyramidLevels> dsSets{};
        VkDescriptorSet trackSet = VK_NULL_HANDLE;
        VulkanContext::ImportedAhwbImage retainedSrcImg{};
        LumaPyramid pyramid{};

        VkBuffer trackStateBuffer = VK_NULL_HANDLE;
        VkDeviceMemory trackStateMem = VK_NULL_HANDLE;
        GpuTrackStateSsbo* trackStateMapped = nullptr;

        VkBuffer overlayBuffer = VK_NULL_HANDLE;
        VkDeviceMemory overlayMem = VK_NULL_HANDLE;
        OverlaySsboData* overlayMapped = nullptr;

        uint32_t submittedFaceCount = 0;
        uint32_t submittedSrcW = 0;
        uint32_t submittedSrcH = 0;
        float submitCpuMs = 0.0f;
        uint64_t sequence = 0;
        bool submitted = false;
        bool isSeed = false;
    };

    bool ensurePipelines();
    bool ensureSlots();
    bool ensurePyramids(uint32_t srcW, uint32_t srcH);
    void destroySlots();
    void destroyPyramids();

    bool harvestCompletedSlotsLocked(bool& outLostTrack);
    bool completeSlotLocked(FrameSlot& slot, bool waitIfPending, bool& outLostTrack);
    void waitAllSlotsIdleLocked();
    void clearTrackingStateLocked();
    bool executePassLocked(AHardwareBuffer* rgbaAhwb, uint32_t mode, uint32_t faceCount,
                           bool usePrevPyramid, uint32_t srcW, uint32_t srcH,
                           const std::vector<GpuDetection>* seedBoxes);

    mutable std::mutex mutex_;
    bool initialized_ = false;
    bool hasPrevFrame_ = false;
    bool gpuOverlayActive_ = false;
    uint32_t activeFaceCount_ = 0;
    uint32_t lastSrcW_ = 0;
    uint32_t lastSrcH_ = 0;
    uint32_t nextSlot_ = 0;
    int lastSubmittedSlot_ = -1;
    int lastOverlaySlot_ = -1;
    uint64_t nextSequence_ = 1;
    uint64_t lastResetSequence_ = 0;
    std::vector<DetectionResult> latestResults_;

    std::array<FrameSlot, kTrackerInFlightSlots> slots_{};

    VkCommandPool commandPool_ = VK_NULL_HANDLE;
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
};

}  // namespace vulkan_vision
