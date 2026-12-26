package com.example.detectionexample.glide

import android.graphics.Bitmap
import android.graphics.RectF
import com.bumptech.glide.load.engine.bitmap_recycle.BitmapPool
import com.bumptech.glide.load.resource.bitmap.BitmapTransformation
import com.example.detectionexample.gpu.AgslFaceCropper
import java.security.MessageDigest

/**
 * Glide transformation performing face cropping on GPU via [AgslFaceCropper]
 * (AGSL RuntimeShader + HardwareRenderer + AHardwareBuffer on API 33+).
 */
class GlideCropBitmapTransformation(val rectF: RectF) : BitmapTransformation() {
    override fun updateDiskCacheKey(messageDigest: MessageDigest) {
        messageDigest.update((ID + rectF).toByteArray(CHARSET))
    }

    override fun transform(
        pool: BitmapPool,
        toTransform: Bitmap,
        outWidth: Int,
        outHeight: Int
    ): Bitmap {
        val width = rectF.width().toInt().coerceAtLeast(1)
        val height = rectF.height().toInt().coerceAtLeast(1)
        val cropped = AgslFaceCropper.cropToBitmap(
            srcBitmap = toTransform,
            cropRect = rectF,
            outWidth = width,
            outHeight = height,
            rotate90 = false
        )
        return cropped
    }

    override fun toString(): String = "GlideCropBitmapTransformation(rectF=${rectF.toShortString()})"

    override fun equals(other: Any?): Boolean =
        other is GlideCropBitmapTransformation && other.rectF == rectF

    override fun hashCode(): Int = ID.hashCode() + rectF.hashCode()

    companion object {
        private const val VERSION = 2
        private const val ID = "com.example.detectionexample.glide.agsl.$VERSION"
    }
}
