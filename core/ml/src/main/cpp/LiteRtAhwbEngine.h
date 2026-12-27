#pragma once

#include <android/asset_manager.h>
#include <android/hardware_buffer.h>

#include "litert/c/litert_compiled_model.h"
#include "litert/c/litert_environment.h"
#include "litert/c/litert_model.h"
#include "litert/c/litert_tensor_buffer.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace vulkan_vision {

enum class LiteRtDelegateMode : int32_t {
    CPU = 0,
    GPU = 1,
    VULKAN = 2,
    NPU = 3,
};

enum class TensorElementMode : uint32_t {
    FP32 = 0,
    UINT8 = 1,
    INT8 = 2,
};

struct OutputTensorData {
    std::vector<float> values;
    std::vector<int32_t> shape;
};

class LiteRtAhwbEngine {
public:
    LiteRtAhwbEngine() = default;
    ~LiteRtAhwbEngine();

    static void configureQairtPaths(
        const std::string& nativeLibDir,
        const std::string& compilerCacheDir);
    static std::string buildAdspLibraryPath(const std::string& nativeLibDir);

    bool loadFromAsset(AAssetManager* mgr, const char* assetName, LiteRtDelegateMode mode);
    void close();

    // Runs inference directly on a Vulkan-populated AHARDWAREBUFFER_FORMAT_BLOB via LiteRtCreateTensorBufferFromAhwb.
    // Takes ownership of syncFenceFd if >= 0.
    bool runWithAhwbBlob(
        AHardwareBuffer* blobAhwb,
        int syncFenceFd,
        std::vector<OutputTensorData>& outTensors);

    uint32_t inputWidth() const { return inputW_; }
    uint32_t inputHeight() const { return inputH_; }
    uint32_t inputChannels() const { return inputC_; }
    TensorElementMode inputElementMode() const { return inputElementMode_; }
    float inputQuantScale() const { return inputQuantScale_; }
    float inputQuantZeroPoint() const { return inputQuantZeroPoint_; }
    void resolvePreprocessNorm(
        float defaultMean, float defaultInvScale,
        float& outMean, float& outInvScale) const;
    bool isLoaded() const { return compiledModel_ != nullptr; }
    std::string delegationSummary() const;

private:
    bool createOutputBuffers();
    bool inspectModelShapes();
    void recordDelegationMetrics(const char* assetName, LiteRtDelegateMode mode);

    mutable std::mutex mutex_;
    std::vector<uint8_t> modelBytes_;
    LiteRtEnvironment env_ = nullptr;
    LiteRtModel model_ = nullptr;
    LiteRtCompiledModel compiledModel_ = nullptr;
    LiteRtRankedTensorType inputType_{};
    std::vector<LiteRtTensorBuffer> outputBuffers_;
    std::vector<size_t> outputFloatCounts_;
    std::vector<std::vector<int32_t>> outputShapes_;
    std::string delegationSummary_;

    uint32_t inputW_ = 0;
    uint32_t inputH_ = 0;
    uint32_t inputC_ = 3;
    TensorElementMode inputElementMode_ = TensorElementMode::FP32;
    bool inputHasQuantParams_ = false;
    float inputQuantScale_ = 1.0f;
    float inputQuantZeroPoint_ = 0.0f;
};

}  // namespace vulkan_vision
