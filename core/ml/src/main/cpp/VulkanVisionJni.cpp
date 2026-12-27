#include <android/asset_manager_jni.h>
#include <android/bitmap.h>
#include <android/hardware_buffer_jni.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include "AhwbPipelineBuffers.h"
#include "LiteRtAhwbEngine.h"
#include "Log.h"
#include "NcnnVulkanAhwbDetector.h"
#include "OpenCvAhwbDetector.h"
#include "PostProcessor.h"
#include "VulkanCameraRenderer.h"
#include "VulkanComputeTracker.h"
#include "VulkanContext.h"
#include "VulkanFaceMeshState.h"
#include "VulkanOverlayState.h"
#include "tracking/CpuSimdObjectTracker.h"

#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

using namespace vulkan_vision;

namespace {

jfloatArray toJFloatArray(JNIEnv* env, const std::vector<float>& data) {
    jfloatArray arr = env->NewFloatArray(static_cast<jsize>(data.size()));
    if (arr != nullptr && !data.empty()) {
        env->SetFloatArrayRegion(arr, 0, static_cast<jsize>(data.size()), data.data());
    }
    return arr;
}

std::string jstringToString(JNIEnv* env, jstring js) {
    if (!js) return {};
    const char* utf = env->GetStringUTFChars(js, nullptr);
    if (!utf) return {};
    std::string out(utf);
    env->ReleaseStringUTFChars(js, utf);
    return out;
}

}  // namespace

extern "C" {

JNIEXPORT jboolean JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeInitVulkan(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    const bool ok = VulkanContext::instance().initialize() &&
                    AhwbPipelineBuffers::instance().initialize();
    if (ok) {
        // Optional zero-lock GPU optical-flow tracker; falls back to CPU SIMD if unsupported.
        (void)VulkanComputeTracker::instance().initialize();
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeIsVulkanReady(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    return VulkanContext::instance().isReady() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeShutdownVulkan(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    VulkanComputeTracker::instance().shutdown();
    AhwbPipelineBuffers::instance().shutdown();
    VulkanContext::instance().shutdown();
}

// --- Shared GPU overlay state ---
// Flat array layout per box: 19 floats:
// [leftNorm, topNorm, rightNorm, bottomNorm, r, g, b, a, conf01, strokePx, radiusPx, lmCount, x0, y0, x1, y1, x2, y2, ...]
// Wait: fixed 32 floats per box supports all 10 landmarks cleanly!
// [leftNorm, topNorm, rightNorm, bottomNorm, r, g, b, a, conf01, strokePx, radiusPx, lmCount, lm0x..lm9y (20 floats)] = 32 floats
JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeUpdateOverlayBoxes(
    JNIEnv* env, jobject /*thiz*/, jfloatArray packedBoxes, jint boxCount) {
    if (!packedBoxes || boxCount <= 0) {
        VulkanOverlayState::instance().updateBoxes({});
        return;
    }
    constexpr int kFloatsPerBox = 32;
    const jsize len = env->GetArrayLength(packedBoxes);
    const int safeCount = std::min<int>(
        boxCount, std::min<int>(static_cast<int>(kMaxOverlayBoxes), len / kFloatsPerBox));
    std::vector<float> buf(static_cast<size_t>(safeCount) * kFloatsPerBox);
    env->GetFloatArrayRegion(packedBoxes, 0, safeCount * kFloatsPerBox, buf.data());

    std::vector<GpuDetection> gpuBoxes;
    gpuBoxes.reserve(safeCount);
    for (int i = 0; i < safeCount; ++i) {
        const float* p = buf.data() + i * kFloatsPerBox;
        GpuDetection g{};
        std::memcpy(g.rectNorm, p + 0, sizeof(float) * 4);
        std::memcpy(g.color, p + 4, sizeof(float) * 4);
        std::memcpy(g.params, p + 8, sizeof(float) * 4);
        std::memcpy(g.landmarks, p + 12, sizeof(float) * 20);
        gpuBoxes.push_back(g);
    }
    VulkanOverlayState::instance().updateBoxes(gpuBoxes);
}

// --- CameraX Vulkan SurfaceProcessor & ImageEffect ---

JNIEXPORT jlong JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeCreateCameraRenderer(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    auto renderer = std::make_unique<VulkanCameraRenderer>();
    if (!renderer->initialize()) {
        return 0L;
    }
    return reinterpret_cast<jlong>(renderer.release());
}

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeDestroyCameraRenderer(
    JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    delete reinterpret_cast<VulkanCameraRenderer*>(handle);
}

JNIEXPORT jboolean JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeRegisterOutputSurface(
    JNIEnv* env, jobject /*thiz*/, jlong handle, jobject surface) {
    auto* renderer = reinterpret_cast<VulkanCameraRenderer*>(handle);
    if (!renderer || !surface) return JNI_FALSE;
    ANativeWindow* win = ANativeWindow_fromSurface(env, surface);
    if (!win) return JNI_FALSE;
    const bool ok = renderer->registerOutputWindow(win);
    ANativeWindow_release(win); // renderer retains its own ref
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeUnregisterOutputSurface(
    JNIEnv* env, jobject /*thiz*/, jlong handle, jobject surface) {
    auto* renderer = reinterpret_cast<VulkanCameraRenderer*>(handle);
    if (!renderer || !surface) return;
    ANativeWindow* win = ANativeWindow_fromSurface(env, surface);
    if (!win) return;
    renderer->unregisterOutputWindow(win);
    ANativeWindow_release(win);
}

JNIEXPORT jboolean JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeRenderCameraEffectAhwb(
    JNIEnv* env, jobject /*thiz*/, jlong handle, jobject hardwareBuffer,
    jlong timestampNs, jfloatArray transform16, jobject surface) {
    auto* renderer = reinterpret_cast<VulkanCameraRenderer*>(handle);
    if (!renderer || !hardwareBuffer || !surface) return JNI_FALSE;
    AHardwareBuffer* ahwb = AHardwareBuffer_fromHardwareBuffer(env, hardwareBuffer);
    if (!ahwb) return JNI_FALSE;
    ANativeWindow* win = ANativeWindow_fromSurface(env, surface);
    if (!win) return JNI_FALSE;

    float mat[16];
    float* matPtr = nullptr;
    if (transform16 && env->GetArrayLength(transform16) >= 16) {
        env->GetFloatArrayRegion(transform16, 0, 16, mat);
        matPtr = mat;
    }

    const bool ok = renderer->renderToWindow(ahwb, timestampNs, matPtr, win);
    ANativeWindow_release(win);
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeApplyImageEffectAhwb(
    JNIEnv* env, jobject /*thiz*/, jlong handle, jobject srcHb, jobject dstHb,
    jfloatArray transform16) {
    auto* renderer = reinterpret_cast<VulkanCameraRenderer*>(handle);
    if (!renderer || !srcHb || !dstHb) return JNI_FALSE;
    AHardwareBuffer* srcAhwb = AHardwareBuffer_fromHardwareBuffer(env, srcHb);
    AHardwareBuffer* dstAhwb = AHardwareBuffer_fromHardwareBuffer(env, dstHb);
    if (!srcAhwb || !dstAhwb) return JNI_FALSE;

    float mat[16];
    float* matPtr = nullptr;
    if (transform16 && env->GetArrayLength(transform16) >= 16) {
        env->GetFloatArrayRegion(transform16, 0, 16, mat);
        matPtr = mat;
    }
    return renderer->renderEffectToAhwb(srcAhwb, dstAhwb, matPtr) ? JNI_TRUE : JNI_FALSE;
}

// --- Convert camera AHardwareBuffer to upright RGBA HardwareBuffer (Vulkan compute) ---

JNIEXPORT jobject JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeConvertCameraAhwbToRgba(
    JNIEnv* env, jobject /*thiz*/, jobject srcHb, jint rotationDegrees, jboolean mirrorHorizontal) {
    if (!srcHb) return nullptr;
    AHardwareBuffer* src = AHardwareBuffer_fromHardwareBuffer(env, srcHb);
    if (!src) return nullptr;
    AHardwareBuffer* upright = AhwbPipelineBuffers::instance().convertCameraAhwbToUprightRgba(
        src, static_cast<uint32_t>(rotationDegrees < 0 ? 0 : rotationDegrees),
        mirrorHorizontal == JNI_TRUE);
    if (!upright) return nullptr;
    return AHardwareBuffer_toHardwareBuffer(env, upright);
}

// --- LiteRT C++ AHardwareBuffer Detector & Extractor ---

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeConfigureQairtPaths(
    JNIEnv* env, jobject /*thiz*/, jstring nativeLibDir, jstring compilerCacheDir) {
    LiteRtAhwbEngine::configureQairtPaths(
        jstringToString(env, nativeLibDir),
        jstringToString(env, compilerCacheDir));
}

JNIEXPORT jlong JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeCreateLiteRtEngine(
    JNIEnv* env, jobject /*thiz*/, jobject assetManager, jstring modelName, jint delegateMode) {
    AAssetManager* mgr = AAssetManager_fromJava(env, assetManager);
    const std::string name = jstringToString(env, modelName);
    auto engine = std::make_unique<LiteRtAhwbEngine>();
    if (!engine->loadFromAsset(mgr, name.c_str(), static_cast<LiteRtDelegateMode>(delegateMode))) {
        return 0L;
    }
    return reinterpret_cast<jlong>(engine.release());
}

JNIEXPORT jstring JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeGetLiteRtDelegationSummary(
    JNIEnv* env, jobject /*thiz*/, jlong handle) {
    auto* engine = reinterpret_cast<LiteRtAhwbEngine*>(handle);
    if (!engine) return env->NewStringUTF("unloaded");
    const std::string summary = engine->delegationSummary();
    return env->NewStringUTF(summary.c_str());
}

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeDestroyLiteRtEngine(
    JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    delete reinterpret_cast<LiteRtAhwbEngine*>(handle);
}

JNIEXPORT jfloatArray JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeDetectLiteRtAhwb(
    JNIEnv* env, jobject /*thiz*/, jlong handle, jobject rgbaHb,
    jboolean isScrfd, jfloat scoreThreshold) {
    auto* engine = reinterpret_cast<LiteRtAhwbEngine*>(handle);
    if (!engine || !rgbaHb) return nullptr;
    AHardwareBuffer* rgba = AHardwareBuffer_fromHardwareBuffer(env, rgbaHb);
    if (!rgba) return nullptr;

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(rgba, &desc);

    const float defaultScale = (isScrfd == JNI_TRUE) ? (1.0f / 128.0f) : (1.0f / 127.5f);
    float normMean = 127.5f;
    float normScale = defaultScale;
    engine->resolvePreprocessNorm(127.5f, defaultScale, normMean, normScale);
    PreprocessedBlobResult pre = AhwbPipelineBuffers::instance().preprocessRgbaToBlob(
        rgba, engine->inputWidth(), engine->inputHeight(), normMean, normScale,
        0.0f, 0.0f, 1.0f, 1.0f,
        engine->inputElementMode(), engine->inputQuantScale(), engine->inputQuantZeroPoint());
    if (!pre.blobAhwb) return nullptr;

    const auto inferStart = std::chrono::steady_clock::now();
    std::vector<OutputTensorData> outputs;
    const bool ok = engine->runWithAhwbBlob(pre.blobAhwb, pre.syncFenceFd, outputs);
    const float inferMs = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - inferStart).count();
    VulkanContext::instance().recordStageSample(PipelineStage::INFERENCE, inferMs);
    if (!ok || outputs.empty()) return nullptr;

    const auto postStart = std::chrono::steady_clock::now();
    std::vector<DetectionResult> dets;
    const float imgW = static_cast<float>(desc.width);
    const float imgH = static_cast<float>(desc.height);
    if (isScrfd == JNI_TRUE && outputs.size() >= 9) {
        std::vector<FloatTensorView> views;
        views.reserve(outputs.size());
        for (const auto& t : outputs) {
            size_t rows = 0;
            size_t cols = 0;
            if (t.shape.size() >= 2) {
                cols = static_cast<size_t>(std::max(0, t.shape.back()));
                rows = static_cast<size_t>(std::max(0, t.shape[t.shape.size() - 2]));
            } else if (t.shape.size() == 1) {
                rows = static_cast<size_t>(std::max(0, t.shape[0]));
                cols = 1;
            }
            views.push_back(FloatTensorView{t.values.data(), t.values.size(), rows, cols});
        }
        dets = PostProcessor::decodeScrfdTflite(
            views, engine->inputWidth(), engine->inputHeight(),
            imgW, imgH, scoreThreshold);
    } else if (outputs.size() >= 4) {
        dets = PostProcessor::decodeMobileNetSsd(
            outputs[0].values.data(), outputs[0].values.size(),
            outputs[1].values.data(), outputs[1].values.size(),
            outputs[2].values.data(), outputs[2].values.size(),
            outputs[3].values.data(), outputs[3].values.size(),
            imgW, imgH, scoreThreshold);
    }
    const float postMs = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - postStart).count();
    VulkanContext::instance().recordStageSample(PipelineStage::POSTPROCESS, postMs);

    VulkanOverlayState::instance().updateFromDetections(dets, imgW, imgH);
    return toJFloatArray(env, PostProcessor::packDetections(dets));
}

// Single-pass fused external YUV/PRIVATE camera AHardwareBuffer -> FP32/UINT8/INT8 BLOB -> LiteRT.
// Bypasses the intermediate full-res upright RGBA8 AHardwareBuffer write+read on detect-only frames.
JNIEXPORT jfloatArray JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeDetectLiteRtExternalAhwb(
    JNIEnv* env, jobject /*thiz*/, jlong handle, jobject srcCameraHb,
    jint rotationDegrees, jboolean mirrorHorizontal,
    jboolean isScrfd, jfloat scoreThreshold) {
    auto* engine = reinterpret_cast<LiteRtAhwbEngine*>(handle);
    if (!engine || !srcCameraHb) return nullptr;
    AHardwareBuffer* src = AHardwareBuffer_fromHardwareBuffer(env, srcCameraHb);
    if (!src) return nullptr;

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(src, &desc);
    const uint32_t rot = static_cast<uint32_t>((rotationDegrees % 360 + 360) % 360);
    const bool rotated = (rot == 90u || rot == 270u);
    const float imgW = static_cast<float>(rotated ? desc.height : desc.width);
    const float imgH = static_cast<float>(rotated ? desc.width : desc.height);

    const float defaultScale = (isScrfd == JNI_TRUE) ? (1.0f / 128.0f) : (1.0f / 127.5f);
    float normMean = 127.5f;
    float normScale = defaultScale;
    engine->resolvePreprocessNorm(127.5f, defaultScale, normMean, normScale);
    PreprocessedBlobResult pre = AhwbPipelineBuffers::instance().preprocessExternalAhwbToBlob(
        src, rot, mirrorHorizontal == JNI_TRUE,
        engine->inputWidth(), engine->inputHeight(), normMean, normScale,
        0.0f, 0.0f, 1.0f, 1.0f,
        engine->inputElementMode(), engine->inputQuantScale(), engine->inputQuantZeroPoint());
    if (!pre.blobAhwb) return nullptr;

    const auto inferStart = std::chrono::steady_clock::now();
    std::vector<OutputTensorData> outputs;
    const bool ok = engine->runWithAhwbBlob(pre.blobAhwb, pre.syncFenceFd, outputs);
    const float inferMs = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - inferStart).count();
    VulkanContext::instance().recordStageSample(PipelineStage::INFERENCE, inferMs);
    if (!ok || outputs.empty()) return nullptr;

    const auto postStart = std::chrono::steady_clock::now();
    std::vector<DetectionResult> dets;
    if (isScrfd == JNI_TRUE && outputs.size() >= 9) {
        std::vector<FloatTensorView> views;
        views.reserve(outputs.size());
        for (const auto& t : outputs) {
            size_t rows = 0;
            size_t cols = 0;
            if (t.shape.size() >= 2) {
                cols = static_cast<size_t>(std::max(0, t.shape.back()));
                rows = static_cast<size_t>(std::max(0, t.shape[t.shape.size() - 2]));
            } else if (t.shape.size() == 1) {
                rows = static_cast<size_t>(std::max(0, t.shape[0]));
                cols = 1;
            }
            views.push_back(FloatTensorView{t.values.data(), t.values.size(), rows, cols});
        }
        dets = PostProcessor::decodeScrfdTflite(
            views, engine->inputWidth(), engine->inputHeight(),
            imgW, imgH, scoreThreshold);
    } else if (outputs.size() >= 4) {
        dets = PostProcessor::decodeMobileNetSsd(
            outputs[0].values.data(), outputs[0].values.size(),
            outputs[1].values.data(), outputs[1].values.size(),
            outputs[2].values.data(), outputs[2].values.size(),
            outputs[3].values.data(), outputs[3].values.size(),
            imgW, imgH, scoreThreshold);
    }
    const float postMs = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - postStart).count();
    VulkanContext::instance().recordStageSample(PipelineStage::POSTPROCESS, postMs);

    VulkanOverlayState::instance().updateFromDetections(dets, imgW, imgH);
    return toJFloatArray(env, PostProcessor::packDetections(dets));
}

JNIEXPORT jfloatArray JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeExtractLiteRtAhwb(
    JNIEnv* env, jobject /*thiz*/, jlong handle, jobject faceRgbaHb) {
    auto* engine = reinterpret_cast<LiteRtAhwbEngine*>(handle);
    if (!engine || !faceRgbaHb) return nullptr;
    AHardwareBuffer* rgba = AHardwareBuffer_fromHardwareBuffer(env, faceRgbaHb);
    if (!rgba) return nullptr;

    const float defaultScale = 1.0f / 127.5f;
    float normMean = 127.5f;
    float normScale = defaultScale;
    engine->resolvePreprocessNorm(127.5f, defaultScale, normMean, normScale);
    PreprocessedBlobResult pre = AhwbPipelineBuffers::instance().preprocessRgbaToBlob(
        rgba, engine->inputWidth(), engine->inputHeight(), normMean, normScale,
        0.0f, 0.0f, 1.0f, 1.0f,
        engine->inputElementMode(), engine->inputQuantScale(), engine->inputQuantZeroPoint());
    if (!pre.blobAhwb) return nullptr;

    const auto inferStart = std::chrono::steady_clock::now();
    std::vector<OutputTensorData> outputs;
    const bool ok = engine->runWithAhwbBlob(pre.blobAhwb, pre.syncFenceFd, outputs);
    const float inferMs = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - inferStart).count();
    VulkanContext::instance().recordStageSample(PipelineStage::INFERENCE, inferMs);
    if (!ok || outputs.empty()) return nullptr;
    return toJFloatArray(env, outputs[0].values);
}

// --- OpenCV AHardwareBuffer Detector ---

JNIEXPORT jlong JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeCreateOpenCvDetector(
    JNIEnv* env, jobject /*thiz*/, jstring onnxPath, jfloat scoreThreshold) {
    auto det = std::make_unique<OpenCvAhwbDetector>();
    if (!det->init(jstringToString(env, onnxPath), scoreThreshold)) {
        return 0L;
    }
    return reinterpret_cast<jlong>(det.release());
}

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeDestroyOpenCvDetector(
    JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    delete reinterpret_cast<OpenCvAhwbDetector*>(handle);
}

JNIEXPORT jfloatArray JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeDetectOpenCvAhwb(
    JNIEnv* env, jobject /*thiz*/, jlong handle, jobject rgbaHb) {
    auto* det = reinterpret_cast<OpenCvAhwbDetector*>(handle);
    if (!det || !rgbaHb) return nullptr;
    AHardwareBuffer* rgba = AHardwareBuffer_fromHardwareBuffer(env, rgbaHb);
    if (!rgba) return nullptr;
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(rgba, &desc);
    const auto inferStart = std::chrono::steady_clock::now();
    auto results = det->detectFromAhwb(rgba);
    const float inferMs = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - inferStart).count();
    VulkanContext::instance().recordStageSample(PipelineStage::INFERENCE, inferMs);
    VulkanOverlayState::instance().updateFromDetections(
        results, static_cast<float>(desc.width), static_cast<float>(desc.height));
    return toJFloatArray(env, PostProcessor::packDetections(results));
}

// --- NCNN Vulkan AHardwareBuffer Detector ---

JNIEXPORT jlong JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeCreateNcnnDetector(
    JNIEnv* env, jobject /*thiz*/, jobject assetManager, jboolean useVulkanGpu) {
    AAssetManager* mgr = AAssetManager_fromJava(env, assetManager);
    auto det = std::make_unique<NcnnVulkanAhwbDetector>();
    if (!det->loadFromAsset(mgr, useVulkanGpu == JNI_TRUE)) {
        return 0L;
    }
    return reinterpret_cast<jlong>(det.release());
}

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeDestroyNcnnDetector(
    JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    delete reinterpret_cast<NcnnVulkanAhwbDetector*>(handle);
}

JNIEXPORT jfloatArray JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeDetectNcnnAhwb(
    JNIEnv* env, jobject /*thiz*/, jlong handle, jobject rgbaHb, jfloat probThreshold) {
    auto* det = reinterpret_cast<NcnnVulkanAhwbDetector*>(handle);
    if (!det || !rgbaHb) return nullptr;
    AHardwareBuffer* rgba = AHardwareBuffer_fromHardwareBuffer(env, rgbaHb);
    if (!rgba) return nullptr;
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(rgba, &desc);
    const auto inferStart = std::chrono::steady_clock::now();
    auto results = det->detectFromAhwb(rgba, probThreshold);
    const float inferMs = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - inferStart).count();
    VulkanContext::instance().recordStageSample(PipelineStage::INFERENCE, inferMs);
    VulkanOverlayState::instance().updateFromDetections(
        results, static_cast<float>(desc.width), static_cast<float>(desc.height));
    return toJFloatArray(env, PostProcessor::packDetections(results));
}

// --- Vulkan 1.3 info & Stage-by-Stage Pipeline Profiler ---

JNIEXPORT jstring JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeGetVulkanInfo(
    JNIEnv* env, jobject /*thiz*/) {
    const std::string info = VulkanContext::instance().buildInfoSummary();
    return env->NewStringUTF(info.c_str());
}

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeRecordStageTiming(
    JNIEnv* /*env*/, jobject /*thiz*/, jint stageId, jfloat cpuMs, jfloat gpuMs) {
    VulkanContext::instance().recordStageSample(
        static_cast<PipelineStage>(stageId), cpuMs, gpuMs);
}

JNIEXPORT jfloatArray JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeGetPipelineStats(
    JNIEnv* env, jobject /*thiz*/) {
    const auto stats = VulkanContext::instance().getStageStats();
    std::vector<float> flat;
    flat.reserve(stats.size() * 4);
    for (const auto& s : stats) {
        flat.push_back(s.avgCpuMs);
        flat.push_back(s.p95CpuMs);
        flat.push_back(s.avgGpuMs);
        flat.push_back(s.sampleCount);
    }
    return toJFloatArray(env, flat);
}

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeResetPipelineStats(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    VulkanContext::instance().resetStageStats();
}

// --- Arch-generic C++20 CPU SIMD Optical Flow + NCC Tracker ---

JNIEXPORT jlong JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeCreateCpuTracker(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    return reinterpret_cast<jlong>(new simd_tracking::CpuSimdObjectTracker());
}

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeDestroyCpuTracker(
    JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    delete reinterpret_cast<simd_tracking::CpuSimdObjectTracker*>(handle);
}

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeResetCpuTracker(
    JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    VulkanComputeTracker::instance().reset();
    auto* tracker = reinterpret_cast<simd_tracking::CpuSimdObjectTracker*>(handle);
    if (tracker) tracker->reset();
}

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeSetTrackerDetectionsAhwb(
    JNIEnv* env, jobject /*thiz*/, jlong handle, jobject rgbaHb,
    jfloatArray packedDetections, jlong timestampNs) {
    if (!rgbaHb || !packedDetections) return;
    AHardwareBuffer* rgba = AHardwareBuffer_fromHardwareBuffer(env, rgbaHb);
    if (!rgba) return;

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(rgba, &desc);
    const float imgW = static_cast<float>(std::max(1u, desc.width));
    const float imgH = static_cast<float>(std::max(1u, desc.height));

    constexpr int kStride = 19;
    const jsize len = env->GetArrayLength(packedDetections);
    const int count = len / kStride;
    std::vector<float> raw(static_cast<size_t>(count) * kStride);
    if (count > 0) {
        env->GetFloatArrayRegion(packedDetections, 0, count * kStride, raw.data());
    }

    // Prefer zero-AHardwareBuffer_lock Vulkan 1.3 compute tracker (GPU-to-GPU overlay SSBO)
    if (VulkanComputeTracker::instance().isReady()) {
        std::vector<GpuDetection> gpuBoxes;
        gpuBoxes.reserve(static_cast<size_t>(count));
        const OverlaySsboData prevOverlay = VulkanOverlayState::instance().snapshot();
        for (int i = 0; i < count; ++i) {
            const float* p = raw.data() + i * kStride;
            GpuDetection g{};
            g.rectNorm[0] = std::clamp(p[0] / imgW, 0.0f, 1.0f);
            g.rectNorm[1] = std::clamp(p[1] / imgH, 0.0f, 1.0f);
            g.rectNorm[2] = std::clamp(p[2] / imgW, 0.0f, 1.0f);
            g.rectNorm[3] = std::clamp(p[3] / imgH, 0.0f, 1.0f);
            if (static_cast<uint32_t>(i) < prevOverlay.count && prevOverlay.boxes[i].color[3] > 0.0f) {
                std::memcpy(g.color, prevOverlay.boxes[i].color, sizeof(g.color));
            } else {
                g.color[0] = 0.0f;
                g.color[1] = 0.90f;
                g.color[2] = 0.65f;
                g.color[3] = 0.95f;
            }
            const int lmCount = std::max(0, std::min(6, static_cast<int>(p[6])));
            g.params[0] = p[4];
            g.params[1] = 3.0f;
            g.params[2] = 14.0f;
            g.params[3] = static_cast<float>(lmCount);
            for (int k = 0; k < lmCount; ++k) {
                g.landmarks[k][0] = std::clamp(p[7 + k * 2] / imgW, 0.0f, 1.0f);
                g.landmarks[k][1] = std::clamp(p[8 + k * 2] / imgH, 0.0f, 1.0f);
            }
            gpuBoxes.push_back(g);
        }
        if (VulkanComputeTracker::instance().setDetectionsFromAhwb(
                rgba, gpuBoxes, static_cast<int64_t>(timestampNs))) {
            return;
        }
    }

    auto* tracker = reinterpret_cast<simd_tracking::CpuSimdObjectTracker*>(handle);
    if (!tracker) return;

    std::vector<simd_tracking::TrackedFaceBox> boxes;
    boxes.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        const float* p = raw.data() + i * kStride;
        simd_tracking::TrackedFaceBox b{};
        b.id = i + 1;
        b.left = p[0];
        b.top = p[1];
        b.right = p[2];
        b.bottom = p[3];
        b.confidence = p[4];
        b.labelIndex = static_cast<int>(p[5]);
        b.landmarkCount = std::max(0, std::min(6, static_cast<int>(p[6])));
        for (int k = 0; k < b.landmarkCount; ++k) {
            b.landmarks[static_cast<size_t>(k)] = simd_tracking::Point2f{p[7 + k * 2], p[8 + k * 2]};
        }
        boxes.push_back(b);
    }
    tracker->setDetectionsFromRgbaAhwb(boxes, rgba, static_cast<int64_t>(timestampNs));
}

JNIEXPORT jfloatArray JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeTrackFacesAhwb(
    JNIEnv* env, jobject /*thiz*/, jlong handle, jobject rgbaHb, jlong timestampNs) {
    if (!rgbaHb) return nullptr;
    AHardwareBuffer* rgba = AHardwareBuffer_fromHardwareBuffer(env, rgbaHb);
    if (!rgba) return nullptr;

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(rgba, &desc);

    // Preferred zero-lock path: Vulkan 1.3 compute pyramid + LK + NCC -> overlay SSBO
    if (VulkanComputeTracker::instance().isReady()) {
        std::vector<DetectionResult> gpuDets;
        if (VulkanComputeTracker::instance().trackFromAhwb(
                rgba, static_cast<int64_t>(timestampNs), gpuDets)) {
            return toJFloatArray(env, PostProcessor::packDetections(gpuDets));
        }
        return nullptr;
    }

    auto* tracker = reinterpret_cast<simd_tracking::CpuSimdObjectTracker*>(handle);
    if (!tracker) return nullptr;

    const auto trackStart = std::chrono::steady_clock::now();
    const auto tracked = tracker->trackFromRgbaAhwb(rgba, static_cast<int64_t>(timestampNs));
    const float trackMs = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - trackStart).count();
    VulkanContext::instance().recordStageSample(PipelineStage::POSTPROCESS, trackMs);

    if (tracked.empty()) return nullptr;

    std::vector<DetectionResult> dets;
    dets.reserve(tracked.size());
    for (const auto& t : tracked) {
        DetectionResult d{};
        d.left = t.left;
        d.top = t.top;
        d.right = t.right;
        d.bottom = t.bottom;
        d.confidence = t.confidence;
        d.labelIndex = t.labelIndex;
        d.landmarkCount = t.landmarkCount;
        for (int k = 0; k < t.landmarkCount && k < 6; ++k) {
            d.landmarks[k][0] = t.landmarks[static_cast<size_t>(k)].x;
            d.landmarks[k][1] = t.landmarks[static_cast<size_t>(k)].y;
        }
        dets.push_back(d);
    }
    VulkanOverlayState::instance().updateFromDetections(
        dets, static_cast<float>(desc.width), static_cast<float>(desc.height));
    return toJFloatArray(env, PostProcessor::packDetections(dets));
}

JNIEXPORT jfloatArray JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeBenchmarkSimdKernels(
    JNIEnv* env, jobject /*thiz*/, jint iterations) {
    const auto r = simd_tracking::CpuSimdObjectTracker::runSimdBenchmark(static_cast<int>(iterations));
    std::vector<float> out = {
        r.clangVectorMs,
        r.autoVecScalarMs,
        r.maxAbsDiff,
        static_cast<float>(r.vectorExtensionEnabled)
    };
    return toJFloatArray(env, out);
}

// --- 3D Face Mesh UV + Vulkan 1.3 PBR Face Painting ---

JNIEXPORT jboolean JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeIsFaceMeshPbrSupported(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    auto& vk = VulkanContext::instance();
    return (vk.isReady() && vk.hasGraphicsQueue()) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeUpdateFaceMesh(
    JNIEnv* env, jobject /*thiz*/, jfloatArray xyz468, jboolean active, jboolean mirrorX,
    jint imageWidth, jint imageHeight) {
    if (!xyz468) {
        VulkanFaceMeshState::instance().clearMesh();
        return;
    }
    const jsize len = env->GetArrayLength(xyz468);
    if (len < static_cast<jsize>(kFaceMeshLandmarkCount * 3u)) {
        VulkanFaceMeshState::instance().clearMesh();
        return;
    }
    std::vector<float> buf(kFaceMeshLandmarkCount * 3u);
    env->GetFloatArrayRegion(xyz468, 0, static_cast<jsize>(buf.size()), buf.data());
    VulkanFaceMeshState::instance().updateLandmarks(
        buf.data(), buf.size(), active == JNI_TRUE, mirrorX == JNI_TRUE,
        static_cast<uint32_t>(std::max(0, imageWidth)),
        static_cast<uint32_t>(std::max(0, imageHeight)));
}

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeClearFaceMesh(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    VulkanFaceMeshState::instance().clearMesh();
}

JNIEXPORT void JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeUpdateFaceMeshPbr(
    JNIEnv* /*env*/, jobject /*thiz*/, jfloat metallic, jfloat roughness,
    jfloat sparkleStrength, jfloat opacity, jfloat sparkleUvScale) {
    VulkanFaceMeshState::instance().updatePbrParams(
        metallic, roughness, sparkleStrength, opacity, sparkleUvScale);
}

static bool copyRgbaBitmapToState(JNIEnv* env, jobject bitmap, bool isAlbedo) {
    if (!bitmap) return false;
    AndroidBitmapInfo info{};
    if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS) {
        return false;
    }
    if (info.format != ANDROID_BITMAP_FORMAT_RGBA_8888 || info.width == 0 || info.height == 0) {
        return false;
    }
    void* pixels = nullptr;
    if (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS || !pixels) {
        return false;
    }
    const uint32_t rowBytes = info.width * 4u;
    std::vector<uint8_t> packed;
    const uint8_t* uploadPtr = static_cast<const uint8_t*>(pixels);
    if (info.stride != rowBytes) {
        packed.resize(static_cast<size_t>(rowBytes) * static_cast<size_t>(info.height));
        for (uint32_t y = 0; y < info.height; ++y) {
            std::memcpy(packed.data() + static_cast<size_t>(y) * rowBytes,
                        static_cast<const uint8_t*>(pixels) + static_cast<size_t>(y) * info.stride,
                        rowBytes);
        }
        uploadPtr = packed.data();
    }
    if (isAlbedo) {
        VulkanFaceMeshState::instance().updateAlbedoRgba(uploadPtr, info.width, info.height);
    } else {
        VulkanFaceMeshState::instance().updateNormalMapRgba(uploadPtr, info.width, info.height);
    }
    AndroidBitmap_unlockPixels(env, bitmap);
    return true;
}

JNIEXPORT jboolean JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeUpdateFacePaintAlbedoBitmap(
    JNIEnv* env, jobject /*thiz*/, jobject bitmap) {
    return copyRgbaBitmapToState(env, bitmap, /*isAlbedo=*/true) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_example_detectionexample_vulkan_NativeVisionBridge_nativeUpdateFacePaintNormalBitmap(
    JNIEnv* env, jobject /*thiz*/, jobject bitmap) {
    return copyRgbaBitmapToState(env, bitmap, /*isAlbedo=*/false) ? JNI_TRUE : JNI_FALSE;
}

}  // extern "C"
