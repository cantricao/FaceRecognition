#pragma once

#include "FaceMeshTopology.h"

#include <array>
#include <cstdint>
#include <mutex>
#include <vector>

namespace vulkan_vision {

struct FaceMeshPbrParams {
    float metallic = 0.92f;
    float roughness = 0.16f;
    float sparkleStrength = 1.05f;
    float opacity = 0.95f;
    float sparkleUvScale = 7.0f;
};

struct FaceMeshSnapshot {
    bool active = false;
    bool hasMesh = false;
    bool mirrorX = false;
    uint32_t imageWidth = 0;
    uint32_t imageHeight = 0;
    std::array<float, kFaceMeshLandmarkCount * 3u> landmarks{};
    FaceMeshPbrParams pbr{};
    uint64_t meshVersion = 0;
    uint64_t albedoVersion = 0;
    uint64_t normalVersion = 0;
};

struct RgbaTextureUpload {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t version = 0;
    std::vector<uint8_t> pixels;
};

/**
 * Thread-safe shared state bridging Kotlin MediaPipe Face Landmarker + Jetpack Ink offscreen UV
 * texture into the Vulkan 1.3 graphics PBR face-mesh pass.
 *
 * Leaf mutex invariant: never acquire any other mutex while holding VulkanFaceMeshState::mutex_.
 */
class VulkanFaceMeshState {
public:
    static VulkanFaceMeshState& instance();

    void updateLandmarks(const float* xyz468, size_t floatCount, bool active, bool mirrorX,
                         uint32_t imageWidth = 0, uint32_t imageHeight = 0);
    void clearMesh();
    void updatePbrParams(float metallic, float roughness, float sparkleStrength, float opacity,
                         float sparkleUvScale = 7.0f);
    void updateAlbedoRgba(const uint8_t* rgbaPixels, uint32_t width, uint32_t height);
    void updateNormalMapRgba(const uint8_t* rgbaPixels, uint32_t width, uint32_t height);

    FaceMeshSnapshot snapshot() const;
    bool copyAlbedoIfNewer(uint64_t knownVersion, RgbaTextureUpload& out) const;
    bool copyNormalIfNewer(uint64_t knownVersion, RgbaTextureUpload& out) const;

private:
    mutable std::mutex mutex_;
    bool active_ = false;
    bool hasMesh_ = false;
    bool mirrorX_ = false;
    uint32_t imageWidth_ = 0;
    uint32_t imageHeight_ = 0;
    std::array<float, kFaceMeshLandmarkCount * 3u> landmarks_{};
    FaceMeshPbrParams pbr_{};
    uint64_t meshVersion_ = 0;
    uint64_t albedoVersion_ = 0;
    uint64_t normalVersion_ = 0;
    uint32_t albedoW_ = 0;
    uint32_t albedoH_ = 0;
    std::vector<uint8_t> albedoPixels_;
    uint32_t normalW_ = 0;
    uint32_t normalH_ = 0;
    std::vector<uint8_t> normalPixels_;
};

}  // namespace vulkan_vision
