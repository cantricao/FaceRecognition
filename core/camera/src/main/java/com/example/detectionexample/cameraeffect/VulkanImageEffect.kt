package com.example.detectionexample.cameraeffect

import android.annotation.SuppressLint
import android.graphics.Bitmap
import android.graphics.ColorSpace
import android.hardware.HardwareBuffer
import android.os.Build
import androidx.camera.core.CameraEffect
import androidx.camera.core.ImageProcessor
import androidx.camera.core.ImageProcessor.Response
import androidx.camera.core.ImageProxy
import androidx.camera.core.imagecapture.RgbaImageProxy
import androidx.camera.core.impl.utils.executor.CameraXExecutors.ioExecutor
import androidx.compose.runtime.State
import com.example.detectionexample.models.TrackedRecognition
import com.example.detectionexample.vulkan.NativeVisionBridge

/**
 * Vulkan AHardwareBuffer CameraX IMAGE_CAPTURE effect applying the same tone-mapping and
 * GPU face overlay compute shader as [VulkanSurfaceProcessor].
 */
@SuppressLint("RestrictedApi")
class VulkanImageEffect(
    trackedObjectsState: State<List<TrackedRecognition>>
) : CameraEffect(
    IMAGE_CAPTURE,
    ioExecutor(),
    VulkanImageProcessor(trackedObjectsState),
    {}
) {
    fun isInvoked(): Boolean = (imageProcessor as VulkanImageProcessor).processed

    private class VulkanImageProcessor(
        private val trackedObjectsState: State<List<TrackedRecognition>>
    ) : ImageProcessor {

        @Volatile
        var processed = false

        override fun process(request: ImageProcessor.Request): Response {
            processed = true
            val inputImage = request.inputImage as RgbaImageProxy
            val srcBitmap = inputImage.createBitmap()
            val outBitmap = applyVulkanEffect(srcBitmap)
            val outputImage = createOutputImage(outBitmap, inputImage)
            inputImage.close()
            return Response { outputImage }
        }

        private fun createOutputImage(newBitmap: Bitmap, imageIn: ImageProxy): ImageProxy {
            return RgbaImageProxy(
                newBitmap,
                imageIn.cropRect,
                imageIn.imageInfo.rotationDegrees,
                imageIn.imageInfo.sensorToBufferTransformMatrix,
                imageIn.imageInfo.timestamp
            )
        }

        private fun applyVulkanEffect(bitmap: Bitmap): Bitmap {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.S || !NativeVisionBridge.ensureVulkanReady()) {
                return bitmap
            }
            val rendererHandle = NativeVisionBridge.createCameraRenderer()
            if (rendererHandle == 0L) return bitmap

            var srcHwBitmap: Bitmap? = null
            var dstHwBuffer: HardwareBuffer? = null
            return try {
                NativeVisionBridge.updateOverlayBoxes(
                    trackedObjectsState.value,
                    bitmap.width.coerceAtLeast(1).toFloat(),
                    bitmap.height.coerceAtLeast(1).toFloat()
                )
                srcHwBitmap = if (bitmap.config == Bitmap.Config.HARDWARE) {
                    bitmap
                } else {
                    bitmap.copy(Bitmap.Config.HARDWARE, false)
                }
                val srcHb = srcHwBitmap?.hardwareBuffer ?: return bitmap
                dstHwBuffer = HardwareBuffer.create(
                    bitmap.width.coerceAtLeast(1),
                    bitmap.height.coerceAtLeast(1),
                    HardwareBuffer.RGBA_8888,
                    1,
                    HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE or HardwareBuffer.USAGE_GPU_COLOR_OUTPUT
                )
                val rendered = try {
                    NativeVisionBridge.applyImageEffectAhwb(rendererHandle, srcHb, dstHwBuffer)
                } finally {
                    srcHb.close()
                }
                if (rendered) {
                    val wrapped = Bitmap.wrapHardwareBuffer(
                        dstHwBuffer,
                        ColorSpace.get(ColorSpace.Named.SRGB)
                    )
                    wrapped?.copy(Bitmap.Config.ARGB_8888, false) ?: bitmap
                } else {
                    bitmap
                }
            } finally {
                dstHwBuffer?.close()
                if (srcHwBitmap != null && srcHwBitmap !== bitmap) {
                    srcHwBitmap.recycle()
                }
                NativeVisionBridge.destroyCameraRenderer(rendererHandle)
            }
        }
    }
}
