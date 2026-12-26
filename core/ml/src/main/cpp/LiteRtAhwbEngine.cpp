#include "LiteRtAhwbEngine.h"
#include "Log.h"

#include "litert/c/litert_event.h"
#include "litert/c/litert_options.h"

#include <cstring>
#include <unistd.h>

namespace vulkan_vision {

LiteRtAhwbEngine::~LiteRtAhwbEngine() {
    close();
}

void LiteRtAhwbEngine::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto tb : outputBuffers_) {
        if (tb != nullptr) {
            LiteRtDestroyTensorBuffer(tb);
        }
    }
    outputBuffers_.clear();
    outputFloatCounts_.clear();
    if (compiledModel_ != nullptr) {
        LiteRtDestroyCompiledModel(compiledModel_);
        compiledModel_ = nullptr;
    }
    if (model_ != nullptr) {
        LiteRtDestroyModel(model_);
        model_ = nullptr;
    }
    if (env_ != nullptr) {
        LiteRtDestroyEnvironment(env_);
        env_ = nullptr;
    }
    modelBytes_.clear();
    inputW_ = inputH_ = 0;
}

bool LiteRtAhwbEngine::loadFromAsset(
    AAssetManager* mgr, const char* assetName, LiteRtDelegateMode mode) {
    close();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!mgr || !assetName) {
        return false;
    }

    AAsset* asset = AAssetManager_open(mgr, assetName, AASSET_MODE_BUFFER);
    if (!asset) {
        VV_LOGE("LiteRT failed to open asset %s", assetName);
        return false;
    }
    const off_t len = AAsset_getLength(asset);
    if (len <= 0) {
        AAsset_close(asset);
        return false;
    }
    modelBytes_.resize(static_cast<size_t>(len));
    const int readBytes = AAsset_read(asset, modelBytes_.data(), modelBytes_.size());
    AAsset_close(asset);
    if (readBytes != len) {
        VV_LOGE("LiteRT short read on asset %s", assetName);
        modelBytes_.clear();
        return false;
    }

    if (LiteRtCreateEnvironment(0, nullptr, &env_) != kLiteRtStatusOk) {
        VV_LOGE("LiteRtCreateEnvironment failed");
        return false;
    }

    if (LiteRtCreateModelFromBuffer(env_, modelBytes_.data(), modelBytes_.size(), &model_) !=
        kLiteRtStatusOk) {
        VV_LOGE("LiteRtCreateModelFromBuffer failed for %s", assetName);
        return false;
    }

    if (!inspectModelShapes()) {
        VV_LOGE("LiteRT failed to inspect model tensor shapes for %s", assetName);
        return false;
    }

    LiteRtHwAcceleratorSet accel = kLiteRtHwAcceleratorCpu;
    switch (mode) {
        case LiteRtDelegateMode::CPU:
            accel = kLiteRtHwAcceleratorCpu;
            break;
        case LiteRtDelegateMode::GPU:
        case LiteRtDelegateMode::VULKAN:
            accel = kLiteRtHwAcceleratorGpu | kLiteRtHwAcceleratorCpu;
            break;
        case LiteRtDelegateMode::NPU:
            accel = kLiteRtHwAcceleratorNpu | kLiteRtHwAcceleratorGpu | kLiteRtHwAcceleratorCpu;
            break;
    }

    LiteRtOptions options = nullptr;
    if (LiteRtCreateOptions(&options) != kLiteRtStatusOk) {
        return false;
    }
    LiteRtSetOptionsHardwareAccelerators(options, accel);

    LiteRtStatus status = LiteRtCreateCompiledModel(env_, model_, options, &compiledModel_);
    LiteRtDestroyOptions(options);

    if (status != kLiteRtStatusOk && mode != LiteRtDelegateMode::CPU) {
        VV_LOGW("LiteRT accelerator compilation failed (%d) for %s, falling back to CPU",
                status, assetName);
        LiteRtOptions cpuOpts = nullptr;
        if (LiteRtCreateOptions(&cpuOpts) == kLiteRtStatusOk) {
            LiteRtSetOptionsHardwareAccelerators(cpuOpts, kLiteRtHwAcceleratorCpu);
            status = LiteRtCreateCompiledModel(env_, model_, cpuOpts, &compiledModel_);
            LiteRtDestroyOptions(cpuOpts);
        }
    }
    if (status != kLiteRtStatusOk || !compiledModel_) {
        VV_LOGE("LiteRtCreateCompiledModel failed (%d) for %s", status, assetName);
        return false;
    }

    if (!createOutputBuffers()) {
        VV_LOGE("Failed to allocate LiteRT output buffers for %s", assetName);
        return false;
    }

    VV_LOGI("LiteRtAhwbEngine loaded %s (%ux%ux%u, outputs=%zu, mode=%d)",
            assetName, inputW_, inputH_, inputC_, outputBuffers_.size(), static_cast<int>(mode));
    return true;
}

bool LiteRtAhwbEngine::inspectModelShapes() {
    LiteRtSubgraph subgraph = nullptr;
    if (LiteRtGetModelSubgraph(model_, 0, &subgraph) != kLiteRtStatusOk || !subgraph) {
        return false;
    }
    LiteRtParamIndex numInputs = 0;
    if (LiteRtGetNumSubgraphInputs(subgraph, &numInputs) != kLiteRtStatusOk || numInputs == 0) {
        return false;
    }
    LiteRtTensor inputTensor = nullptr;
    if (LiteRtGetSubgraphInput(subgraph, 0, &inputTensor) != kLiteRtStatusOk) {
        return false;
    }
    if (LiteRtGetRankedTensorType(inputTensor, &inputType_) != kLiteRtStatusOk) {
        return false;
    }
    if (inputType_.layout.rank == 4) {
        inputH_ = static_cast<uint32_t>(inputType_.layout.dimensions[1]);
        inputW_ = static_cast<uint32_t>(inputType_.layout.dimensions[2]);
        inputC_ = static_cast<uint32_t>(inputType_.layout.dimensions[3]);
    } else if (inputType_.layout.rank == 3) {
        inputH_ = static_cast<uint32_t>(inputType_.layout.dimensions[0]);
        inputW_ = static_cast<uint32_t>(inputType_.layout.dimensions[1]);
        inputC_ = static_cast<uint32_t>(inputType_.layout.dimensions[2]);
    }
    return inputW_ > 0 && inputH_ > 0;
}

bool LiteRtAhwbEngine::createOutputBuffers() {
    LiteRtSubgraph subgraph = nullptr;
    if (LiteRtGetModelSubgraph(model_, 0, &subgraph) != kLiteRtStatusOk) {
        return false;
    }
    LiteRtParamIndex numOutputs = 0;
    if (LiteRtGetNumSubgraphOutputs(subgraph, &numOutputs) != kLiteRtStatusOk) {
        return false;
    }
    outputBuffers_.reserve(numOutputs);
    outputFloatCounts_.reserve(numOutputs);
    outputShapes_.clear();
    outputShapes_.reserve(numOutputs);
    for (LiteRtParamIndex i = 0; i < numOutputs; ++i) {
        LiteRtTensor outTensor = nullptr;
        LiteRtRankedTensorType outType{};
        if (LiteRtGetSubgraphOutput(subgraph, i, &outTensor) != kLiteRtStatusOk ||
            LiteRtGetRankedTensorType(outTensor, &outType) != kLiteRtStatusOk) {
            return false;
        }
        LiteRtTensorBufferRequirements req = nullptr;
        LiteRtTensorBuffer tb = nullptr;
        if (LiteRtGetCompiledModelOutputBufferRequirements(compiledModel_, 0, i, &req) ==
            kLiteRtStatusOk && req != nullptr) {
            if (LiteRtCreateManagedTensorBufferFromRequirements(env_, &outType, req, &tb) !=
                kLiteRtStatusOk) {
                tb = nullptr;
            }
        }
        size_t elemCount = 1;
        std::vector<int32_t> dims;
        dims.reserve(outType.layout.rank);
        for (unsigned int d = 0; d < outType.layout.rank; ++d) {
            dims.push_back(outType.layout.dimensions[d]);
            if (outType.layout.dimensions[d] > 0) {
                elemCount *= static_cast<size_t>(outType.layout.dimensions[d]);
            }
        }
        if (tb == nullptr) {
            const size_t bytes = elemCount * sizeof(float);
            if (LiteRtCreateManagedTensorBuffer(
                    env_, kLiteRtTensorBufferTypeHostMemory, &outType, bytes, &tb) !=
                kLiteRtStatusOk) {
                return false;
            }
        }
        outputBuffers_.push_back(tb);
        outputFloatCounts_.push_back(elemCount);
        outputShapes_.push_back(std::move(dims));
    }
    return true;
}

bool LiteRtAhwbEngine::runWithAhwbBlob(
    AHardwareBuffer* blobAhwb,
    int syncFenceFd,
    std::vector<OutputTensorData>& outTensors) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!compiledModel_ || !blobAhwb) {
        if (syncFenceFd >= 0) ::close(syncFenceFd);
        return false;
    }

    LiteRtTensorBuffer inputTb = nullptr;
    bool ownedFallback = false;
    LiteRtStatus status = LiteRtCreateTensorBufferFromAhwb(
        env_, &inputType_, blobAhwb, /*ahwb_offset=*/0, /*deallocator=*/nullptr, &inputTb);

    if (status == kLiteRtStatusOk && inputTb != nullptr) {
        if (syncFenceFd >= 0) {
            LiteRtEvent event = nullptr;
            if (LiteRtCreateEventFromSyncFenceFd(env_, syncFenceFd, /*owns_fd=*/true, &event) ==
                    kLiteRtStatusOk && event != nullptr) {
                if (LiteRtSetTensorBufferEvent(inputTb, event) != kLiteRtStatusOk) {
                    LiteRtDestroyEvent(event);
                }
            } else {
                ::close(syncFenceFd);
            }
            syncFenceFd = -1;
        }
    } else {
        if (syncFenceFd >= 0) {
            ::close(syncFenceFd);
            syncFenceFd = -1;
        }
        // Backend rejected raw AHWB directly -> copy via mapped AHardwareBuffer_lock fallback
        const size_t byteSize = static_cast<size_t>(inputW_) * inputH_ * inputC_ * sizeof(float);
        LiteRtTensorBufferRequirements req = nullptr;
        if (LiteRtGetCompiledModelInputBufferRequirements(compiledModel_, 0, 0, &req) ==
                kLiteRtStatusOk && req != nullptr) {
            LiteRtCreateManagedTensorBufferFromRequirements(env_, &inputType_, req, &inputTb);
        }
        if (inputTb == nullptr) {
            if (LiteRtCreateManagedTensorBuffer(
                    env_, kLiteRtTensorBufferTypeHostMemory, &inputType_, byteSize, &inputTb) !=
                kLiteRtStatusOk) {
                return false;
            }
        }
        ownedFallback = true;
        void* srcPtr = nullptr;
        void* dstPtr = nullptr;
        if (AHardwareBuffer_lock(blobAhwb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &srcPtr) == 0 &&
            LiteRtLockTensorBuffer(inputTb, &dstPtr, kLiteRtTensorBufferLockModeWrite) == kLiteRtStatusOk) {
            std::memcpy(dstPtr, srcPtr, byteSize);
            LiteRtUnlockTensorBuffer(inputTb);
            AHardwareBuffer_unlock(blobAhwb, nullptr);
        } else {
            LiteRtDestroyTensorBuffer(inputTb);
            return false;
        }
    }

    status = LiteRtRunCompiledModel(
        compiledModel_, /*signature_index=*/0,
        /*num_input_buffers=*/1, &inputTb,
        outputBuffers_.size(), outputBuffers_.data());

    LiteRtDestroyTensorBuffer(inputTb);
    (void)ownedFallback;

    if (status != kLiteRtStatusOk) {
        VV_LOGE("LiteRtRunCompiledModel failed: %d", status);
        return false;
    }

    outTensors.resize(outputBuffers_.size());
    for (size_t i = 0; i < outputBuffers_.size(); ++i) {
        void* ptr = nullptr;
        if (LiteRtLockTensorBuffer(outputBuffers_[i], &ptr, kLiteRtTensorBufferLockModeRead) !=
            kLiteRtStatusOk || !ptr) {
            return false;
        }
        const size_t count = outputFloatCounts_[i];
        outTensors[i].values.resize(count);
        outTensors[i].shape = (i < outputShapes_.size()) ? outputShapes_[i] : std::vector<int32_t>{};
        std::memcpy(outTensors[i].values.data(), ptr, count * sizeof(float));
        LiteRtUnlockTensorBuffer(outputBuffers_[i]);
    }
    return true;
}

}  // namespace vulkan_vision
