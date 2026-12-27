#include "LiteRtAhwbEngine.h"
#include "Log.h"

#include "litert/c/litert_environment_options.h"
#include "litert/c/litert_event.h"
#include "litert/c/litert_opaque_options.h"
#include "litert/c/litert_options.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <thread>
#include <unistd.h>

namespace vulkan_vision {

namespace {

std::mutex gQairtPathsMutex;
std::string gNativeLibDir;
std::string gCompilerCacheDir;

LiteRtEnvOption makeStringEnvOption(LiteRtEnvOptionTag tag, const char* value) {
    LiteRtAny any{};
    any.type = kLiteRtAnyTypeString;
    any.str_value = value;
    return LiteRtEnvOption{tag, any};
}

int selectBigCoreThreadCount() {
    const unsigned int hw = std::thread::hardware_concurrency();
    if (hw <= 2) return 2;
    return static_cast<int>(std::clamp(hw / 2u, 2u, 4u));
}

bool isValidTomlValueString(const std::string& s) {
    return !s.empty() && s.find('"') == std::string::npos &&
           s.find('\n') == std::string::npos && s.find('\r') == std::string::npos;
}

std::string sanitizeCacheStem(const char* assetName) {
    std::string out;
    if (!assetName) return "model";
    for (const char* p = assetName; *p != '\0'; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        out.push_back((std::isalnum(c) || c == '_' || c == '-') ? static_cast<char>(c) : '_');
    }
    return out.empty() ? "model" : out;
}

// Encodes LiteRT 2.5.0 CPU SIMD delegate options (identifier "xnnpack" per litert_cpu_options.cc).
// Enables YNNPACK ahead of XNNPACK when compiled into libLiteRt.so (litert-ynnpack:2.5.0)
// and pins thread count to big cores with persistent XNNPACK weight caching.
bool attachCpuSimdOptions(LiteRtOptions options, const char* assetName,
                          const std::string& cacheDir, int numThreads) {
    std::ostringstream oss;
    oss << "kernel_mode = \"delegate\"\n"
        << "enable_ynnpack = true\n"
        << "num_threads = " << numThreads << "\n";
    if (isValidTomlValueString(cacheDir)) {
        const std::string cachePath = cacheDir + "/xnnpack_" + sanitizeCacheStem(assetName) + ".cache";
        if (isValidTomlValueString(cachePath)) {
            oss << "weight_cache_file_path = \"" << cachePath << "\"\n";
        }
    }
    const std::string payloadStr = oss.str();
    char* payload = static_cast<char*>(std::malloc(payloadStr.size() + 1));
    if (!payload) return false;
    std::memcpy(payload, payloadStr.c_str(), payloadStr.size() + 1);

    LiteRtOpaqueOptions opaque = nullptr;
    if (LiteRtCreateOpaqueOptions("xnnpack", payload, &std::free, &opaque) != kLiteRtStatusOk ||
        !opaque) {
        std::free(payload);
        return false;
    }
    if (LiteRtAddOpaqueOptions(options, opaque) != kLiteRtStatusOk) {
        LiteRtDestroyOpaqueOptions(opaque);
        return false;
    }
    return true;
}

}  // namespace

std::string LiteRtAhwbEngine::buildAdspLibraryPath(const std::string& nativeLibDir) {
    if (nativeLibDir.empty()) {
        return "/system/lib/rfsa/adsp;/system/vendor/lib/rfsa/adsp;/dsp";
    }
    return nativeLibDir + ";/system/lib/rfsa/adsp;/system/vendor/lib/rfsa/adsp;/dsp";
}

void LiteRtAhwbEngine::configureQairtPaths(
    const std::string& nativeLibDir,
    const std::string& compilerCacheDir) {
    {
        std::lock_guard<std::mutex> lock(gQairtPathsMutex);
        gNativeLibDir = nativeLibDir;
        gCompilerCacheDir = compilerCacheDir;
    }
    if (!nativeLibDir.empty()) {
        const std::string adspPath = buildAdspLibraryPath(nativeLibDir);
        setenv("ADSP_LIBRARY_PATH", adspPath.c_str(), /*overwrite=*/1);
        VV_LOGI("Configured QAIRT paths (libDir=%s, cacheDir=%s)",
                nativeLibDir.c_str(), compilerCacheDir.c_str());
    }
}

std::string LiteRtAhwbEngine::delegationSummary() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return delegationSummary_;
}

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
    outputShapes_.clear();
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
    delegationSummary_.clear();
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

    std::string libDirCopy;
    std::string cacheDirCopy;
    {
        std::lock_guard<std::mutex> pathLock(gQairtPathsMutex);
        libDirCopy = gNativeLibDir;
        cacheDirCopy = gCompilerCacheDir;
    }

    std::vector<LiteRtEnvOption> envOpts;
    if (!libDirCopy.empty()) {
        envOpts.push_back(
            makeStringEnvOption(kLiteRtEnvOptionTagCompilerPluginLibraryDir, libDirCopy.c_str()));
        envOpts.push_back(
            makeStringEnvOption(kLiteRtEnvOptionTagDispatchLibraryDir, libDirCopy.c_str()));
    }
    if (!cacheDirCopy.empty()) {
        envOpts.push_back(
            makeStringEnvOption(kLiteRtEnvOptionTagCompilerCacheDir, cacheDirCopy.c_str()));
    }

    LiteRtStatus envStatus = LiteRtCreateEnvironment(
        static_cast<int>(envOpts.size()),
        envOpts.empty() ? nullptr : envOpts.data(),
        &env_);
    if (envStatus != kLiteRtStatusOk && !envOpts.empty()) {
        VV_LOGW("LiteRtCreateEnvironment with QAIRT options failed (%d), retrying default env",
                envStatus);
        envStatus = LiteRtCreateEnvironment(0, nullptr, &env_);
    }
    if (envStatus != kLiteRtStatusOk) {
        VV_LOGE("LiteRtCreateEnvironment failed (%d)", envStatus);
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

    const int cpuThreads = selectBigCoreThreadCount();
    auto tryCompile = [&](LiteRtHwAcceleratorSet accelSet) -> LiteRtStatus {
        LiteRtOptions options = nullptr;
        if (LiteRtCreateOptions(&options) != kLiteRtStatusOk) {
            return kLiteRtStatusErrorMemoryAllocationFailure;
        }
        LiteRtSetOptionsHardwareAccelerators(options, accelSet);
        if ((accelSet & kLiteRtHwAcceleratorCpu) != 0) {
            if (attachCpuSimdOptions(options, assetName, cacheDirCopy, cpuThreads)) {
                VV_LOGI("Configured LiteRT CPU SIMD options (XNNPACK+YNNPACK, threads=%d) for %s",
                        cpuThreads, assetName);
            }
        }
        const LiteRtStatus st = LiteRtCreateCompiledModel(env_, model_, options, &compiledModel_);
        LiteRtDestroyOptions(options);
        return st;
    };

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

    LiteRtStatus status = tryCompile(accel);
    if (status != kLiteRtStatusOk && mode == LiteRtDelegateMode::NPU) {
        VV_LOGW("LiteRT NPU/QAIRT compilation failed (%d) for %s, falling back to GPU|CPU",
                status, assetName);
        status = tryCompile(kLiteRtHwAcceleratorGpu | kLiteRtHwAcceleratorCpu);
    }
    if (status != kLiteRtStatusOk && mode != LiteRtDelegateMode::CPU) {
        VV_LOGW("LiteRT accelerator compilation failed (%d) for %s, falling back to CPU",
                status, assetName);
        status = tryCompile(kLiteRtHwAcceleratorCpu);
    }
    if (status != kLiteRtStatusOk || !compiledModel_) {
        VV_LOGE("LiteRtCreateCompiledModel failed (%d) for %s", status, assetName);
        return false;
    }

    if (!createOutputBuffers()) {
        VV_LOGE("Failed to allocate LiteRT output buffers for %s", assetName);
        return false;
    }

    recordDelegationMetrics(assetName, mode);
    VV_LOGI("LiteRtAhwbEngine loaded %s (%ux%ux%u, outputs=%zu, mode=%d, %s)",
            assetName, inputW_, inputH_, inputC_, outputBuffers_.size(),
            static_cast<int>(mode), delegationSummary_.c_str());
    return true;
}

void LiteRtAhwbEngine::recordDelegationMetrics(const char* assetName, LiteRtDelegateMode mode) {
    bool fullyAccel = false;
    bool nonCpuOnly = false;
    (void)LiteRtCompiledModelIsFullyAccelerated(compiledModel_, &fullyAccel);
    (void)LiteRtCompiledModelIsNonCpuFullyAccelerated(compiledModel_, &nonCpuOnly);

    std::ostringstream oss;
    oss << "mode=" << static_cast<int>(mode)
        << ", fullyAccel=" << (fullyAccel ? "true" : "false")
        << ", nonCpuOnly=" << (nonCpuOnly ? "true" : "false");

    LiteRtDelegationMetricsConst metrics = nullptr;
    if (LiteRtCompiledModelGetDelegationMetrics(compiledModel_, &metrics) == kLiteRtStatusOk &&
        metrics != nullptr) {
        int totalNodes = 0;
        LiteRtParamIndex numAccels = 0;
        (void)LiteRtGetDelegationMetricsTotalNodeCount(metrics, &totalNodes);
        (void)LiteRtGetNumDelegationMetricsAccelerators(metrics, &numAccels);
        oss << ", totalNodes=" << totalNodes << ", delegates=[";
        for (LiteRtParamIndex i = 0; i < numAccels; ++i) {
            LiteRtAcceleratorDelegationMetricsConst accelMetrics = nullptr;
            if (LiteRtGetDelegationMetricsAccelerator(metrics, i, &accelMetrics) != kLiteRtStatusOk ||
                accelMetrics == nullptr) {
                continue;
            }
            const char* name = "unknown";
            int delegatedNodes = 0;
            int partitions = 0;
            (void)LiteRtGetAcceleratorDelegationMetricsName(accelMetrics, &name);
            (void)LiteRtGetAcceleratorDelegationMetricsDelegatedNodeCount(accelMetrics, &delegatedNodes);
            (void)LiteRtGetAcceleratorDelegationMetricsPartitionCount(accelMetrics, &partitions);
            if (i > 0) oss << "; ";
            oss << (name ? name : "unknown") << ":" << delegatedNodes << "/" << totalNodes
                << " (" << partitions << " part)";
        }
        oss << "]";
    }
    delegationSummary_ = oss.str();
    (void)assetName;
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

    inputElementMode_ = TensorElementMode::FP32;
    inputHasQuantParams_ = false;
    inputQuantScale_ = 1.0f;
    inputQuantZeroPoint_ = 0.0f;
    if (inputType_.element_type == kLiteRtElementTypeUInt8) {
        inputElementMode_ = TensorElementMode::UINT8;
    } else if (inputType_.element_type == kLiteRtElementTypeInt8) {
        inputElementMode_ = TensorElementMode::INT8;
    }
    if (inputElementMode_ != TensorElementMode::FP32) {
        LiteRtQuantizationTypeId qType = kLiteRtQuantizationNone;
        if (LiteRtGetQuantizationTypeId(inputTensor, &qType) == kLiteRtStatusOk &&
            qType == kLiteRtQuantizationPerTensor) {
            LiteRtQuantizationPerTensor perTensor{};
            if (LiteRtGetPerTensorQuantization(inputTensor, &perTensor) == kLiteRtStatusOk &&
                perTensor.scale > 1e-8f) {
                inputHasQuantParams_ = true;
                inputQuantScale_ = perTensor.scale;
                inputQuantZeroPoint_ = static_cast<float>(perTensor.zero_point);
            }
        }
        const float qMin = (inputElementMode_ == TensorElementMode::UINT8) ? 0.0f : -128.0f;
        const float qMax = (inputElementMode_ == TensorElementMode::UINT8) ? 255.0f : 127.0f;
        if (!inputHasQuantParams_) {
            VV_LOGW("LiteRtAhwbEngine quantized input mode=%u missing per-tensor quant params; "
                    "using fallback scale=%f zp=%f",
                    static_cast<uint32_t>(inputElementMode_), inputQuantScale_, inputQuantZeroPoint_);
        } else {
            const float realMin = (qMin - inputQuantZeroPoint_) * inputQuantScale_;
            const float realMax = (qMax - inputQuantZeroPoint_) * inputQuantScale_;
            const bool isUnit01 = (realMin >= -0.05f && realMax >= 0.8f && realMax <= 1.2f);
            const bool isByte255 = (realMin >= -5.0f && realMax >= 200.0f && realMax <= 260.0f);
            const bool isSym11 = (realMin <= -0.8f && realMax >= 0.8f && realMax <= 1.2f);
            if (!isUnit01 && !isByte255 && !isSym11) {
                VV_LOGW("LiteRtAhwbEngine quantized input range [%.3f, %.3f] does not match "
                        "[0,1], [0,255], or [-1,1]; caller norm will be used as-is",
                        realMin, realMax);
            }
            VV_LOGI("LiteRtAhwbEngine detected quantized input mode=%u scale=%f zp=%f range=[%.3f, %.3f]",
                    static_cast<uint32_t>(inputElementMode_), inputQuantScale_, inputQuantZeroPoint_,
                    realMin, realMax);
        }
    }
    return inputW_ > 0 && inputH_ > 0;
}

void LiteRtAhwbEngine::resolvePreprocessNorm(
    float defaultMean, float defaultInvScale,
    float& outMean, float& outInvScale) const {
    outMean = defaultMean;
    outInvScale = defaultInvScale;
    if (inputElementMode_ == TensorElementMode::FP32) {
        return;
    }
    if (!inputHasQuantParams_) {
        if (inputElementMode_ == TensorElementMode::UINT8) {
            // Unannotated UINT8 input tensors typically expect raw [0, 255] bytes.
            outMean = 0.0f;
            outInvScale = 1.0f;
        }
        return;
    }
    const float qMin = (inputElementMode_ == TensorElementMode::UINT8) ? 0.0f : -128.0f;
    const float qMax = (inputElementMode_ == TensorElementMode::UINT8) ? 255.0f : 127.0f;
    const float realMin = (qMin - inputQuantZeroPoint_) * inputQuantScale_;
    const float realMax = (qMax - inputQuantZeroPoint_) * inputQuantScale_;
    if (realMin >= -0.05f && realMax >= 0.8f && realMax <= 1.2f) {
        // Quantized [0, 1] domain.
        outMean = 0.0f;
        outInvScale = 1.0f / 255.0f;
    } else if (realMin >= -5.0f && realMax >= 200.0f && realMax <= 260.0f) {
        // Quantized raw [0, 255] domain.
        outMean = 0.0f;
        outInvScale = 1.0f;
    }
    // Symmetric [-1, 1] or custom domains keep the caller's (defaultMean, defaultInvScale).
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
