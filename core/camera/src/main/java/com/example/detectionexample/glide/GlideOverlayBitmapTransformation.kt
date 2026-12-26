package com.example.detectionexample.glide

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.ColorSpace
import android.hardware.HardwareBuffer
import android.os.Build
import androidx.compose.runtime.State
import com.bumptech.glide.load.engine.bitmap_recycle.BitmapPool
import com.bumptech.glide.load.resource.bitmap.BitmapTransformation
import com.example.detectionexample.models.TrackedRecognition
import com.example.detectionexample.views.DetectionDrawable
import com.example.detectionexample.vulkan.NativeVisionBridge
import java.security.MessageDigest

/**
 * Renders face detection overlay onto captured photo preview using Vulkan AHardwareBuffer
 * when available, falling back to [DetectionDrawable] on software hosts.
 */
class GlideOverlayBitmapTransformation(
    private val trackedObjectsState: State<List<TrackedRecognition>>
) : BitmapTransformation() {
    override fun updateDiskCacheKey(messageDigest: MessageDigest) {
        messageDigest.update((ID + trackedObjectsState.value.hashCode()).toByteArray(CHARSET))
    }

    override fun transform(
        pool: BitmapPool,
        toTransform: Bitmap,
        outWidth: Int,
        outHeight: Int
    ): Bitmap {
        tryTransformVulkan(toTransform)?.let { return it }

        val bitmap = pool[outWidth.coerceAtLeast(1), outHeight.coerceAtLeast(1), Bitmap.Config.ARGB_8888]
        bitmap.density = toTransform.density
        val canvas = Canvas(bitmap)
        canvas.drawBitmap(toTransform, 0f, 0f, null)
        val detectionDrawable = DetectionDrawable(trackedObjectsState, bitmap.width, bitmap.height)
        detectionDrawable.draw(canvas)
        return bitmap
    }

    private fun tryTransformVulkan(toTransform: Bitmap): Bitmap? {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.S || !NativeVisionBridge.ensureVulkanReady()) {
            return null
        }
        val renderer = NativeVisionBridge.createCameraRenderer()
        if (renderer == 0L) return null

        var srcHw: Bitmap? = null
        var dstHb: HardwareBuffer? = null
        return try {
            val width = toTransform.width.coerceAtLeast(1)
            val height = toTransform.height.coerceAtLeast(1)
            NativeVisionBridge.updateOverlayBoxes(
                trackedObjectsState.value,
                width.toFloat(),
                height.toFloat()
            )
            srcHw = if (toTransform.config == Bitmap.Config.HARDWARE) {
                toTransform
            } else {
                toTransform.copy(Bitmap.Config.HARDWARE, false)
            }
            val srcHb = srcHw?.hardwareBuffer ?: return null
            val outHb = HardwareBuffer.create(
                width,
                height,
                HardwareBuffer.RGBA_8888,
                1,
                HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE or HardwareBuffer.USAGE_GPU_COLOR_OUTPUT
            )
            dstHb = outHb
            val ok = srcHb.use { hb ->
                NativeVisionBridge.applyImageEffectAhwb(renderer, hb, outHb)
            }
            if (ok) {
                Bitmap.wrapHardwareBuffer(outHb, ColorSpace.get(ColorSpace.Named.SRGB))
            } else {
                null
            }
        } finally {
            dstHb?.close()
            if (srcHw != null && srcHw !== toTransform) srcHw.recycle()
            NativeVisionBridge.destroyCameraRenderer(renderer)
        }
    }

    override fun toString(): String = "GlideOverlayBitmapTransformation(count=${trackedObjectsState.value.size})"

    override fun equals(other: Any?): Boolean =
        other is GlideOverlayBitmapTransformation && other.trackedObjectsState == trackedObjectsState

    override fun hashCode(): Int = ID.hashCode() + trackedObjectsState.hashCode()

    companion object {
        private const val VERSION = 2
        private const val ID = "com.example.detectionexample.glide.vulkan.$VERSION"
    }
}
