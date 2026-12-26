package com.example.detectionexample.detector

import android.content.Context
import android.graphics.Bitmap
import android.hardware.HardwareBuffer
import android.os.Build
import android.os.SystemClock
import android.util.Log
import com.example.detectionexample.models.Recognition
import com.example.detectionexample.vulkan.NativeVisionBridge
import kotlinx.coroutines.flow.MutableStateFlow

/**
 * NCNN Vulkan SCRFD-500M-KPS face detector consuming AHardwareBuffer zero-copy in C++.
 */
class NcnnScrfdVulkanDetector(
    private val context: Context,
    private val objectDetectorListener: TfliteDetectorHelper.DetectorListener?,
    private val useVulkanGpu: Boolean = true,
    private val scoreThreshold: Float = 0.5f,
) : DetectorDataSource {

    @Volatile
    private var nativeHandle: Long = 0L

    init {
        nativeHandle = NativeVisionBridge.createNcnnDetector(context.assets, useVulkanGpu)
        if (nativeHandle == 0L) {
            Log.w(TAG, "NCNN Vulkan detector native handle unavailable (JVM test or missing model assets)")
        }
    }

    override fun detectInHardwareBuffer(
        hardwareBuffer: HardwareBuffer,
        rotationDegrees: Int,
        mirrorHorizontal: Boolean
    ): Pair<HardwareBuffer?, List<Recognition>>? {
        if (nativeHandle == 0L) return null
        val uprightHb = NativeVisionBridge.convertCameraAhwbToRgba(
            hardwareBuffer,
            rotationDegrees,
            mirrorHorizontal
        ) ?: return null

        val startMs = SystemClock.uptimeMillis()
        val packed = NativeVisionBridge.detectNcnnAhwb(nativeHandle, uprightHb, scoreThreshold)
        val elapsedMs = SystemClock.uptimeMillis() - startMs
        val detections = NativeVisionBridge.unpackDetections(packed, defaultTitle = "Face")

        val descW = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) uprightHb.width else 0
        val descH = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) uprightHb.height else 0
        objectDetectorListener?.onResults(
            MutableStateFlow(detections),
            elapsedMs,
            descH,
            descW
        )
        return uprightHb to detections
    }

    override fun detectInImage(image: Bitmap) {
        if (nativeHandle == 0L) {
            objectDetectorListener?.onError("NCNN Vulkan SCRFD detector is not initialized")
            return
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S && image.config == Bitmap.Config.HARDWARE) {
            image.hardwareBuffer.use { hb ->
                val startMs = SystemClock.uptimeMillis()
                val packed = NativeVisionBridge.detectNcnnAhwb(nativeHandle, hb, scoreThreshold)
                val elapsedMs = SystemClock.uptimeMillis() - startMs
                val detections = NativeVisionBridge.unpackDetections(packed, defaultTitle = "Face")
                objectDetectorListener?.onResults(
                    MutableStateFlow(detections),
                    elapsedMs,
                    image.height,
                    image.width
                )
            }
            return
        }
        // Allocate temporary RGBA AHardwareBuffer via Bitmap copy to HARDWARE config when available
        val hwBitmap = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            try {
                image.copy(Bitmap.Config.HARDWARE, false)
            } catch (_: Throwable) {
                null
            }
        } else {
            null
        }
        if (hwBitmap != null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            try {
                hwBitmap.hardwareBuffer.use { hb ->
                    val startMs = SystemClock.uptimeMillis()
                    val packed = NativeVisionBridge.detectNcnnAhwb(nativeHandle, hb, scoreThreshold)
                    val elapsedMs = SystemClock.uptimeMillis() - startMs
                    val detections = NativeVisionBridge.unpackDetections(packed, defaultTitle = "Face")
                    objectDetectorListener?.onResults(
                        MutableStateFlow(detections),
                        elapsedMs,
                        image.height,
                        image.width
                    )
                }
            } finally {
                hwBitmap.recycle()
            }
        } else {
            objectDetectorListener?.onResults(
                MutableStateFlow(emptyList()),
                0L,
                image.height,
                image.width
            )
        }
    }

    override fun clearObjectDetector() {
        val handle = nativeHandle
        nativeHandle = 0L
        NativeVisionBridge.destroyNcnnDetector(handle)
    }

    companion object {
        private const val TAG = "NcnnScrfdVulkanDetector"
    }
}
