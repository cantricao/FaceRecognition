package com.example.detectionexample.vulkan

import android.content.res.AssetManager
import android.graphics.Bitmap
import android.graphics.Color
import android.graphics.PointF
import android.graphics.RectF
import android.hardware.HardwareBuffer
import android.util.Log
import android.view.Surface
import com.example.detectionexample.models.Recognition
import com.example.detectionexample.models.TrackedRecognition

/**
 * Thread-safe JNI bridge to the unified C++20 Vulkan / AHardwareBuffer vision engine:
 * - CameraX SurfaceProcessor / ImageEffect renderer (Vulkan compute + VkSwapchainKHR)
 * - Vulkan YUV/PRIVATE -> RGBA8 -> BLOB tensor preprocessor with sync fence FD handoff
 * - LiteRT C++ CompiledModel with zero-copy AHardwareBuffer tensor binding
 * - OpenCV FaceDetectorYN locking AHardwareBuffer directly
 * - NCNN Vulkan SCRFD-500M-KPS importing AHardwareBuffer directly
 */
@Suppress("TooManyFunctions")
object NativeVisionBridge {
    private const val TAG = "NativeVisionBridge"
    const val DETECTION_STRIDE = 19
    const val OVERLAY_BOX_STRIDE = 32
    const val MAX_OVERLAY_BOXES = 32

    const val DELEGATE_CPU = 0
    const val DELEGATE_GPU = 1
    const val DELEGATE_VULKAN = 2
    const val DELEGATE_NPU = 3

    val isNativeLoaded: Boolean = try {
        System.loadLibrary("vulkan_vision_jni")
        true
    } catch (e: UnsatisfiedLinkError) {
        Log.w(TAG, "libvulkan_vision_jni not loaded (host JVM or unsupported ABI): ${e.message}")
        false
    } catch (e: SecurityException) {
        Log.w(TAG, "SecurityException loading libvulkan_vision_jni: ${e.message}")
        false
    }

    @Volatile
    private var vulkanInitialized = false

    fun ensureVulkanReady(): Boolean {
        if (!isNativeLoaded) return false
        if (vulkanInitialized) return true
        synchronized(this) {
            if (!vulkanInitialized) {
                vulkanInitialized = try {
                    nativeInitVulkan()
                } catch (e: UnsatisfiedLinkError) {
                    Log.w(TAG, "nativeInitVulkan unavailable: ${e.message}")
                    false
                }
            }
        }
        return vulkanInitialized
    }

    fun isVulkanReady(): Boolean {
        if (!isNativeLoaded || !vulkanInitialized) return false
        return try {
            nativeIsVulkanReady()
        } catch (_: UnsatisfiedLinkError) {
            false
        }
    }

    fun shutdownVulkan() {
        if (!isNativeLoaded) return
        synchronized(this) {
            if (vulkanInitialized) {
                nativeShutdownVulkan()
                vulkanInitialized = false
            }
        }
    }

    fun updateOverlayBoxes(
        trackedObjects: List<TrackedRecognition>,
        imageWidth: Float,
        imageHeight: Float,
        mirrorX: Boolean = false
    ) {
        if (!isVulkanReady() || imageWidth <= 0f || imageHeight <= 0f) return
        val count = trackedObjects.size.coerceAtMost(MAX_OVERLAY_BOXES)
        if (count == 0) {
            nativeUpdateOverlayBoxes(null, 0)
            return
        }
        val packed = FloatArray(count * OVERLAY_BOX_STRIDE)
        for (i in 0 until count) {
            val item = trackedObjects[i]
            val base = i * OVERLAY_BOX_STRIDE
            val rawLeft = (item.location.left / imageWidth).coerceIn(0f, 1f)
            val rawRight = (item.location.right / imageWidth).coerceIn(0f, 1f)
            packed[base + 0] = if (mirrorX) 1f - rawRight else rawLeft
            packed[base + 1] = (item.location.top / imageHeight).coerceIn(0f, 1f)
            packed[base + 2] = if (mirrorX) 1f - rawLeft else rawRight
            packed[base + 3] = (item.location.bottom / imageHeight).coerceIn(0f, 1f)

            packed[base + 4] = Color.red(item.color) / 255f
            packed[base + 5] = Color.green(item.color) / 255f
            packed[base + 6] = Color.blue(item.color) / 255f
            packed[base + 7] = (Color.alpha(item.color) / 255f).coerceAtLeast(0.85f)

            val conf01 = if (item.detectionConfidence > 1f) {
                item.detectionConfidence / 100f
            } else {
                item.detectionConfidence
            }
            val lmCount = item.landmark.size.coerceAtMost(10)
            packed[base + 8] = conf01.coerceIn(0f, 1f)
            packed[base + 9] = 3.0f
            packed[base + 10] = 14.0f
            packed[base + 11] = lmCount.toFloat()
            for (k in 0 until lmCount) {
                val pt = item.landmark[k]
                val rawX = (pt.x / imageWidth).coerceIn(0f, 1f)
                packed[base + 12 + k * 2] = if (mirrorX) 1f - rawX else rawX
                packed[base + 12 + k * 2 + 1] = (pt.y / imageHeight).coerceIn(0f, 1f)
            }
        }
        nativeUpdateOverlayBoxes(packed, count)
    }

    fun unpackDetections(
        packed: FloatArray?,
        labels: List<String> = emptyList(),
        defaultTitle: String = ""
    ): List<Recognition> {
        if (packed == null || packed.size < DETECTION_STRIDE) return emptyList()
        val count = packed.size / DETECTION_STRIDE
        val result = ArrayList<Recognition>(count)
        for (i in 0 until count) {
            val base = i * DETECTION_STRIDE
            val left = packed[base + 0]
            val top = packed[base + 1]
            val right = packed[base + 2]
            val bottom = packed[base + 3]
            val conf = packed[base + 4]
            val labelIdx = packed[base + 5].toInt()
            val lmCount = packed[base + 6].toInt().coerceIn(0, 6)
            val landmarks = ArrayList<PointF>(lmCount)
            for (k in 0 until lmCount) {
                landmarks.add(PointF(packed[base + 7 + k * 2], packed[base + 8 + k * 2]))
            }
            val title = labels.getOrNull(labelIdx) ?: defaultTitle
            result.add(
                Recognition(
                    id = "$i",
                    title = title,
                    confidence = conf,
                    location = RectF(left, top, right, bottom),
                    landmark = landmarks
                )
            )
        }
        return result
    }

    // --- CameraX Vulkan Renderer ---
    fun createCameraRenderer(): Long = if (ensureVulkanReady()) nativeCreateCameraRenderer() else 0L
    fun destroyCameraRenderer(handle: Long) {
        if (isNativeLoaded && handle != 0L) nativeDestroyCameraRenderer(handle)
    }

    fun registerOutputSurface(handle: Long, surface: Surface): Boolean =
        isNativeLoaded && handle != 0L && nativeRegisterOutputSurface(handle, surface)

    fun unregisterOutputSurface(handle: Long, surface: Surface) {
        if (isNativeLoaded && handle != 0L) nativeUnregisterOutputSurface(handle, surface)
    }

    fun renderCameraEffectAhwb(
        handle: Long,
        hardwareBuffer: HardwareBuffer,
        timestampNs: Long,
        transform16: FloatArray?,
        surface: Surface
    ): Boolean =
        isNativeLoaded && handle != 0L &&
            nativeRenderCameraEffectAhwb(handle, hardwareBuffer, timestampNs, transform16, surface)

    fun applyImageEffectAhwb(
        handle: Long,
        srcHb: HardwareBuffer,
        dstHb: HardwareBuffer,
        transform16: FloatArray? = null
    ): Boolean =
        isNativeLoaded && handle != 0L &&
            nativeApplyImageEffectAhwb(handle, srcHb, dstHb, transform16)

    // --- Camera AHardwareBuffer conversion ---
    fun convertCameraAhwbToRgba(
        srcHb: HardwareBuffer,
        rotationDegrees: Int,
        mirrorHorizontal: Boolean
    ): HardwareBuffer? =
        if (ensureVulkanReady()) {
            nativeConvertCameraAhwbToRgba(srcHb, rotationDegrees, mirrorHorizontal)
        } else {
            null
        }

    // --- LiteRT C++ AHardwareBuffer engine (with QAIRT/QNN NPU support) ---
    fun configureQairtPaths(nativeLibDir: String, compilerCacheDir: String) {
        if (!isNativeLoaded) return
        try {
            nativeConfigureQairtPaths(nativeLibDir, compilerCacheDir)
        } catch (e: UnsatisfiedLinkError) {
            Log.w(TAG, "nativeConfigureQairtPaths unavailable: ${e.message}")
        }
    }

    fun createLiteRtEngine(assetManager: AssetManager, modelName: String, delegateMode: Int): Long =
        if (ensureVulkanReady()) nativeCreateLiteRtEngine(assetManager, modelName, delegateMode) else 0L

    fun getLiteRtDelegationSummary(handle: Long): String =
        if (isNativeLoaded && handle != 0L) {
            try {
                nativeGetLiteRtDelegationSummary(handle)
            } catch (_: UnsatisfiedLinkError) {
                "unavailable"
            }
        } else {
            "unloaded"
        }

    fun destroyLiteRtEngine(handle: Long) {
        if (isNativeLoaded && handle != 0L) nativeDestroyLiteRtEngine(handle)
    }

    fun detectLiteRtAhwb(
        handle: Long,
        rgbaHb: HardwareBuffer,
        isScrfd: Boolean,
        scoreThreshold: Float
    ): FloatArray? =
        if (isVulkanReady() && handle != 0L) {
            nativeDetectLiteRtAhwb(handle, rgbaHb, isScrfd, scoreThreshold)
        } else {
            null
        }

    fun detectLiteRtExternalAhwb(
        handle: Long,
        srcCameraHb: HardwareBuffer,
        rotationDegrees: Int,
        mirrorHorizontal: Boolean,
        isScrfd: Boolean,
        scoreThreshold: Float
    ): FloatArray? =
        if (isVulkanReady() && handle != 0L) {
            nativeDetectLiteRtExternalAhwb(
                handle, srcCameraHb, rotationDegrees, mirrorHorizontal, isScrfd, scoreThreshold
            )
        } else {
            null
        }

    fun extractLiteRtAhwb(handle: Long, faceRgbaHb: HardwareBuffer): FloatArray? =
        if (isVulkanReady() && handle != 0L) {
            nativeExtractLiteRtAhwb(handle, faceRgbaHb)
        } else {
            null
        }

    // --- OpenCV AHardwareBuffer detector ---
    fun createOpenCvDetector(onnxPath: String, scoreThreshold: Float = 0.7f): Long =
        if (isNativeLoaded) nativeCreateOpenCvDetector(onnxPath, scoreThreshold) else 0L

    fun destroyOpenCvDetector(handle: Long) {
        if (isNativeLoaded && handle != 0L) nativeDestroyOpenCvDetector(handle)
    }

    fun detectOpenCvAhwb(handle: Long, rgbaHb: HardwareBuffer): FloatArray? =
        if (isNativeLoaded && handle != 0L) nativeDetectOpenCvAhwb(handle, rgbaHb) else null

    // --- NCNN Vulkan AHardwareBuffer detector ---
    fun createNcnnDetector(assetManager: AssetManager, useVulkanGpu: Boolean = true): Long =
        if (isNativeLoaded) nativeCreateNcnnDetector(assetManager, useVulkanGpu) else 0L

    fun destroyNcnnDetector(handle: Long) {
        if (isNativeLoaded && handle != 0L) nativeDestroyNcnnDetector(handle)
    }

    fun detectNcnnAhwb(handle: Long, rgbaHb: HardwareBuffer, probThreshold: Float = 0.5f): FloatArray? =
        if (isNativeLoaded && handle != 0L) nativeDetectNcnnAhwb(handle, rgbaHb, probThreshold) else null

    fun getVulkanInfo(): String =
        if (isNativeLoaded) nativeGetVulkanInfo() else "Vulkan unavailable (host JVM)"

    fun recordStageTiming(stageId: Int, cpuMs: Float, gpuMs: Float = -1f) {
        if (isNativeLoaded) nativeRecordStageTiming(stageId, cpuMs, gpuMs)
    }

    fun getPipelineStats(): FloatArray =
        if (isNativeLoaded) nativeGetPipelineStats() else FloatArray(0)

    fun resetPipelineStats() {
        if (isNativeLoaded) nativeResetPipelineStats()
    }

    // --- Arch-generic C++20 CPU SIMD Optical Flow + NCC Tracker ---
    fun createCpuTracker(): Long =
        if (isNativeLoaded) nativeCreateCpuTracker() else 0L

    fun destroyCpuTracker(handle: Long) {
        if (isNativeLoaded && handle != 0L) nativeDestroyCpuTracker(handle)
    }

    fun resetCpuTracker(handle: Long) {
        if (isNativeLoaded && handle != 0L) nativeResetCpuTracker(handle)
    }

    fun packDetectionsForTracker(detections: List<Recognition>): FloatArray {
        val count = detections.size
        if (count == 0) return FloatArray(0)
        val out = FloatArray(count * DETECTION_STRIDE)
        for (i in 0 until count) {
            val det = detections[i]
            val base = i * DETECTION_STRIDE
            out[base + 0] = det.location.left
            out[base + 1] = det.location.top
            out[base + 2] = det.location.right
            out[base + 3] = det.location.bottom
            out[base + 4] = det.confidence
            out[base + 5] = 0f
            val lmCount = det.landmark.size.coerceAtMost(6)
            out[base + 6] = lmCount.toFloat()
            for (k in 0 until lmCount) {
                out[base + 7 + k * 2] = det.landmark[k].x
                out[base + 8 + k * 2] = det.landmark[k].y
            }
        }
        return out
    }

    fun setTrackerDetectionsAhwb(
        handle: Long,
        rgbaHb: HardwareBuffer,
        detections: List<Recognition>,
        timestampNs: Long
    ) {
        if (!isNativeLoaded || handle == 0L) return
        nativeSetTrackerDetectionsAhwb(handle, rgbaHb, packDetectionsForTracker(detections), timestampNs)
    }

    fun trackFacesAhwb(
        handle: Long,
        rgbaHb: HardwareBuffer,
        timestampNs: Long,
        labels: List<String> = emptyList(),
        defaultTitle: String = ""
    ): List<Recognition> {
        if (!isNativeLoaded || handle == 0L) return emptyList()
        return unpackDetections(nativeTrackFacesAhwb(handle, rgbaHb, timestampNs), labels, defaultTitle)
    }

    fun benchmarkSimdKernels(iterations: Int = 2000): FloatArray =
        if (isNativeLoaded) nativeBenchmarkSimdKernels(iterations) else FloatArray(0)

    // --- 3D Face Mesh UV + Vulkan 1.3 PBR Face Painting ---
    fun isFaceMeshPbrSupported(): Boolean =
        if (isNativeLoaded && isVulkanReady()) {
            try {
                nativeIsFaceMeshPbrSupported()
            } catch (_: UnsatisfiedLinkError) {
                false
            }
        } else {
            false
        }

    fun updateFaceMesh(
        xyz468: FloatArray?,
        active: Boolean,
        mirrorX: Boolean = false,
        imageWidth: Int = 0,
        imageHeight: Int = 0,
    ) {
        if (!isNativeLoaded || !isVulkanReady()) return
        try {
            nativeUpdateFaceMesh(xyz468, active, mirrorX, imageWidth, imageHeight)
        } catch (_: UnsatisfiedLinkError) {
            // Older native binary safety guard
        }
    }

    fun clearFaceMesh() {
        if (!isNativeLoaded || !isVulkanReady()) return
        try {
            nativeClearFaceMesh()
        } catch (_: UnsatisfiedLinkError) {
            // Ignore
        }
    }

    fun updateFaceMeshPbr(
        metallic: Float,
        roughness: Float,
        sparkleStrength: Float,
        opacity: Float,
        sparkleUvScale: Float = 7.0f,
    ) {
        if (!isNativeLoaded || !isVulkanReady()) return
        try {
            nativeUpdateFaceMeshPbr(metallic, roughness, sparkleStrength, opacity, sparkleUvScale)
        } catch (_: UnsatisfiedLinkError) {
            // Ignore
        }
    }

    fun updateFacePaintAlbedoBitmap(bitmap: Bitmap): Boolean =
        if (isNativeLoaded && isVulkanReady() && !bitmap.isRecycled) {
            try {
                nativeUpdateFacePaintAlbedoBitmap(bitmap)
            } catch (_: UnsatisfiedLinkError) {
                false
            }
        } else {
            false
        }

    fun updateFacePaintNormalBitmap(bitmap: Bitmap): Boolean =
        if (isNativeLoaded && isVulkanReady() && !bitmap.isRecycled) {
            try {
                nativeUpdateFacePaintNormalBitmap(bitmap)
            } catch (_: UnsatisfiedLinkError) {
                false
            }
        } else {
            false
        }

    const val STAGE_ACQUIRE_AHWB = 0
    const val STAGE_YUV_TO_RGBA = 1
    const val STAGE_PREPROCESS_BLOB = 2
    const val STAGE_INFERENCE = 3
    const val STAGE_POSTPROCESS = 4
    const val STAGE_AGSL_CROP = 5
    const val STAGE_CAMERA_EFFECT_RENDER = 6
    const val STAGE_TOTAL_END_TO_END = 7
    const val STAGE_COUNT = 8

    // External JNI declarations
    private external fun nativeInitVulkan(): Boolean
    private external fun nativeIsVulkanReady(): Boolean
    private external fun nativeShutdownVulkan()
    private external fun nativeUpdateOverlayBoxes(packedBoxes: FloatArray?, boxCount: Int)

    private external fun nativeCreateCameraRenderer(): Long
    private external fun nativeDestroyCameraRenderer(handle: Long)
    private external fun nativeRegisterOutputSurface(handle: Long, surface: Surface): Boolean
    private external fun nativeUnregisterOutputSurface(handle: Long, surface: Surface)
    private external fun nativeRenderCameraEffectAhwb(
        handle: Long,
        hardwareBuffer: HardwareBuffer,
        timestampNs: Long,
        transform16: FloatArray?,
        surface: Surface
    ): Boolean

    private external fun nativeApplyImageEffectAhwb(
        handle: Long,
        srcHb: HardwareBuffer,
        dstHb: HardwareBuffer,
        transform16: FloatArray?
    ): Boolean

    private external fun nativeConvertCameraAhwbToRgba(
        srcHb: HardwareBuffer,
        rotationDegrees: Int,
        mirrorHorizontal: Boolean
    ): HardwareBuffer?

    private external fun nativeConfigureQairtPaths(
        nativeLibDir: String,
        compilerCacheDir: String
    )

    private external fun nativeCreateLiteRtEngine(
        assetManager: AssetManager,
        modelName: String,
        delegateMode: Int
    ): Long

    private external fun nativeGetLiteRtDelegationSummary(handle: Long): String
    private external fun nativeDestroyLiteRtEngine(handle: Long)
    private external fun nativeDetectLiteRtAhwb(
        handle: Long,
        rgbaHb: HardwareBuffer,
        isScrfd: Boolean,
        scoreThreshold: Float
    ): FloatArray?

    private external fun nativeDetectLiteRtExternalAhwb(
        handle: Long,
        srcCameraHb: HardwareBuffer,
        rotationDegrees: Int,
        mirrorHorizontal: Boolean,
        isScrfd: Boolean,
        scoreThreshold: Float
    ): FloatArray?

    private external fun nativeExtractLiteRtAhwb(handle: Long, faceRgbaHb: HardwareBuffer): FloatArray?

    private external fun nativeCreateOpenCvDetector(onnxPath: String, scoreThreshold: Float): Long
    private external fun nativeDestroyOpenCvDetector(handle: Long)
    private external fun nativeDetectOpenCvAhwb(handle: Long, rgbaHb: HardwareBuffer): FloatArray?

    private external fun nativeCreateNcnnDetector(assetManager: AssetManager, useVulkanGpu: Boolean): Long
    private external fun nativeDestroyNcnnDetector(handle: Long)
    private external fun nativeDetectNcnnAhwb(
        handle: Long,
        rgbaHb: HardwareBuffer,
        probThreshold: Float
    ): FloatArray?

    private external fun nativeGetVulkanInfo(): String
    private external fun nativeRecordStageTiming(stageId: Int, cpuMs: Float, gpuMs: Float)
    private external fun nativeGetPipelineStats(): FloatArray
    private external fun nativeResetPipelineStats()

    private external fun nativeCreateCpuTracker(): Long
    private external fun nativeDestroyCpuTracker(handle: Long)
    private external fun nativeResetCpuTracker(handle: Long)
    private external fun nativeSetTrackerDetectionsAhwb(
        handle: Long,
        rgbaHb: HardwareBuffer,
        packedDetections: FloatArray,
        timestampNs: Long
    )

    private external fun nativeTrackFacesAhwb(
        handle: Long,
        rgbaHb: HardwareBuffer,
        timestampNs: Long
    ): FloatArray?

    private external fun nativeBenchmarkSimdKernels(iterations: Int): FloatArray

    private external fun nativeIsFaceMeshPbrSupported(): Boolean
    private external fun nativeUpdateFaceMesh(
        xyz468: FloatArray?,
        active: Boolean,
        mirrorX: Boolean,
        imageWidth: Int,
        imageHeight: Int
    )
    private external fun nativeClearFaceMesh()
    private external fun nativeUpdateFaceMeshPbr(
        metallic: Float,
        roughness: Float,
        sparkleStrength: Float,
        opacity: Float,
        sparkleUvScale: Float
    )

    private external fun nativeUpdateFacePaintAlbedoBitmap(bitmap: Bitmap): Boolean
    private external fun nativeUpdateFacePaintNormalBitmap(bitmap: Bitmap): Boolean
}
