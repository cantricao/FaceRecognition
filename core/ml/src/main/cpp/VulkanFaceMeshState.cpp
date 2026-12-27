#include "VulkanFaceMeshState.h"

#include <algorithm>
#include <cstring>

namespace vulkan_vision {

VulkanFaceMeshState& VulkanFaceMeshState::instance() {
    static VulkanFaceMeshState state;
    return state;
}

void VulkanFaceMeshState::updateLandmarks(
    const float* xyz468, size_t floatCount, bool active, bool mirrorX,
    uint32_t imageWidth, uint32_t imageHeight) {
    std::lock_guard<std::mutex> lock(mutex_);
    active_ = active;
    mirrorX_ = mirrorX;
    imageWidth_ = imageWidth;
    imageHeight_ = imageHeight;
    if (!xyz468 || floatCount < kFaceMeshLandmarkCount * 3u) {
        hasMesh_ = false;
        return;
    }
    std::memcpy(landmarks_.data(), xyz468, kFaceMeshLandmarkCount * 3u * sizeof(float));
    hasMesh_ = true;
    ++meshVersion_;
}

void VulkanFaceMeshState::clearMesh() {
    std::lock_guard<std::mutex> lock(mutex_);
    active_ = false;
    hasMesh_ = false;
    imageWidth_ = 0;
    imageHeight_ = 0;
    ++meshVersion_;
}

void VulkanFaceMeshState::updatePbrParams(
    float metallic, float roughness, float sparkleStrength, float opacity, float sparkleUvScale) {
    std::lock_guard<std::mutex> lock(mutex_);
    pbr_.metallic = std::clamp(metallic, 0.0f, 1.0f);
    pbr_.roughness = std::clamp(roughness, 0.06f, 1.0f);
    pbr_.sparkleStrength = std::clamp(sparkleStrength, 0.0f, 2.0f);
    pbr_.opacity = std::clamp(opacity, 0.0f, 1.0f);
    pbr_.sparkleUvScale = std::clamp(sparkleUvScale, 1.0f, 24.0f);
}

void VulkanFaceMeshState::updateAlbedoRgba(
    const uint8_t* rgbaPixels, uint32_t width, uint32_t height) {
    if (!rgbaPixels || width == 0 || height == 0) return;
    const size_t byteCount = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    std::lock_guard<std::mutex> lock(mutex_);
    albedoPixels_.assign(rgbaPixels, rgbaPixels + byteCount);
    albedoW_ = width;
    albedoH_ = height;
    ++albedoVersion_;
}

void VulkanFaceMeshState::updateNormalMapRgba(
    const uint8_t* rgbaPixels, uint32_t width, uint32_t height) {
    if (!rgbaPixels || width == 0 || height == 0) return;
    const size_t byteCount = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    std::lock_guard<std::mutex> lock(mutex_);
    normalPixels_.assign(rgbaPixels, rgbaPixels + byteCount);
    normalW_ = width;
    normalH_ = height;
    ++normalVersion_;
}

FaceMeshSnapshot VulkanFaceMeshState::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    FaceMeshSnapshot snap{};
    snap.active = active_;
    snap.hasMesh = hasMesh_;
    snap.mirrorX = mirrorX_;
    snap.imageWidth = imageWidth_;
    snap.imageHeight = imageHeight_;
    if (hasMesh_) {
        snap.landmarks = landmarks_;
    }
    snap.pbr = pbr_;
    snap.meshVersion = meshVersion_;
    snap.albedoVersion = albedoVersion_;
    snap.normalVersion = normalVersion_;
    return snap;
}

bool VulkanFaceMeshState::copyAlbedoIfNewer(uint64_t knownVersion, RgbaTextureUpload& out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (albedoVersion_ == 0 || albedoVersion_ == knownVersion || albedoPixels_.empty()) {
        return false;
    }
    out.width = albedoW_;
    out.height = albedoH_;
    out.version = albedoVersion_;
    out.pixels = albedoPixels_;
    return true;
}

bool VulkanFaceMeshState::copyNormalIfNewer(uint64_t knownVersion, RgbaTextureUpload& out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (normalVersion_ == 0 || normalVersion_ == knownVersion || normalPixels_.empty()) {
        return false;
    }
    out.width = normalW_;
    out.height = normalH_;
    out.version = normalVersion_;
    out.pixels = normalPixels_;
    return true;
}

}  // namespace vulkan_vision
