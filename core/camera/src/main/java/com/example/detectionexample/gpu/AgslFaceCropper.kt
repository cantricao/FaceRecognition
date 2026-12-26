package com.example.detectionexample.gpu

import android.annotation.SuppressLint
import android.graphics.Bitmap
import android.graphics.BitmapShader
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.ColorSpace
import android.graphics.HardwareRenderer
import android.graphics.Matrix
import android.graphics.Paint
import android.graphics.PixelFormat
import android.graphics.RectF
import android.graphics.RenderNode
import android.graphics.RuntimeShader
import android.graphics.Shader
import android.hardware.HardwareBuffer
import android.media.ImageReader
import android.os.Build
import android.util.Log
import androidx.annotation.RequiresApi

/**
 * GPU-accelerated face cropper built on AGSL (RuntimeShader, API 33+) and RenderNode +
 * HardwareRenderer targeting an ImageReader-backed AHardwareBuffer (modeled on
 * RenderScriptMigrationSample/RenderEffectImageProcessor).
 *
 * Returns a zero-copy HardwareBuffer for MobileFaceNet LiteRT C++ AHardwareBuffer inference,
 * or Bitmap.wrapHardwareBuffer for zero-copy Compose/Glide rendering.
 * Falls back cleanly to BitmapShader on API < 33 or host JVM unit tests.
 */
object AgslFaceCropper {
    private const val TAG = "AgslFaceCropper"

    private const val AGSL_CROP_SHADER = """
        uniform shader inputImage;
        uniform float2 cropOrigin;
        uniform float2 cropScale;
        uniform float2 srcSize;
        uniform float rotate90;

        half4 main(float2 fragCoord) {
            float2 local = fragCoord * cropScale;
            float2 uv = cropOrigin + local;
            if (rotate90 > 0.5) {
                uv = float2(srcSize.y - uv.y, uv.x);
            }
            uv = clamp(uv, float2(0.0), max(srcSize - float2(1.0), float2(0.0)));
            return inputImage.eval(uv);
        }
    """

    /**
     * Crops [cropRect] from [srcBitmap] into a GPU-allocated RGBA_8888 [HardwareBuffer]
     * of size [outWidth] x [outHeight]. Caller owns and must close the returned [HardwareBuffer].
     * Returns null when hardware rendering is unavailable (API < 29 or host JVM).
     */
    fun cropToHardwareBuffer(
        srcBitmap: Bitmap,
        cropRect: RectF,
        outWidth: Int = 112,
        outHeight: Int = 112,
        rotate90: Boolean = false
    ): HardwareBuffer? {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) {
            return null
        }
        val safeW = outWidth.coerceAtLeast(1)
        val safeH = outHeight.coerceAtLeast(1)
        val srcW = srcBitmap.width.coerceAtLeast(1)
        val srcH = srcBitmap.height.coerceAtLeast(1)
        val clampedRect = clampRect(cropRect, srcW.toFloat(), srcH.toFloat())

        return try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                renderCropWithAgsl(srcBitmap, clampedRect, safeW, safeH, rotate90)
            } else {
                renderCropWithRenderNode(srcBitmap, clampedRect, safeW, safeH, rotate90)
            }
        } catch (e: Throwable) {
            Log.w(TAG, "Hardware crop unavailable, falling back: ${e.message}")
            null
        }
    }

    /**
     * Crops [cropRect] from [srcBitmap] returning a hardware-backed [Bitmap] via
     * [Bitmap.wrapHardwareBuffer] on API 29+ (AGSL on API 33+), falling back to software [BitmapShader].
     */
    fun cropToBitmap(
        srcBitmap: Bitmap,
        cropRect: RectF,
        outWidth: Int = cropRect.width().toInt().coerceAtLeast(1),
        outHeight: Int = cropRect.height().toInt().coerceAtLeast(1),
        rotate90: Boolean = false
    ): Bitmap {
        val safeW = outWidth.coerceAtLeast(1)
        val safeH = outHeight.coerceAtLeast(1)

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            val hb = cropToHardwareBuffer(srcBitmap, cropRect, safeW, safeH, rotate90)
            if (hb != null) {
                return try {
                    val colorSpace = ColorSpace.get(ColorSpace.Named.SRGB)
                    Bitmap.wrapHardwareBuffer(hb, colorSpace)
                        ?: cropSoftwareFallback(srcBitmap, cropRect, safeW, safeH, rotate90)
                } finally {
                    hb.close()
                }
            }
        }
        return cropSoftwareFallback(srcBitmap, cropRect, safeW, safeH, rotate90)
    }

    @RequiresApi(Build.VERSION_CODES.TIRAMISU)
    @SuppressLint("WrongConstant")
    private fun renderCropWithAgsl(
        srcBitmap: Bitmap,
        clampedRect: RectF,
        outW: Int,
        outH: Int,
        rotate90: Boolean
    ): HardwareBuffer? {
        val imageReader = ImageReader.newInstance(
            outW,
            outH,
            PixelFormat.RGBA_8888,
            2,
            HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE or HardwareBuffer.USAGE_GPU_COLOR_OUTPUT
        )
        val renderNode = RenderNode("AgslFaceCrop")
        val hardwareRenderer = HardwareRenderer()
        return try {
            hardwareRenderer.setSurface(imageReader.surface)
            hardwareRenderer.setContentRoot(renderNode)
            renderNode.setPosition(0, 0, outW, outH)

            val shader = RuntimeShader(AGSL_CROP_SHADER)
            val bitmapShader = BitmapShader(srcBitmap, Shader.TileMode.CLAMP, Shader.TileMode.CLAMP)
            shader.setInputShader("inputImage", bitmapShader)
            shader.setFloatUniform("cropOrigin", clampedRect.left, clampedRect.top)
            shader.setFloatUniform(
                "cropScale",
                clampedRect.width() / outW.toFloat(),
                clampedRect.height() / outH.toFloat()
            )
            shader.setFloatUniform("srcSize", srcBitmap.width.toFloat(), srcBitmap.height.toFloat())
            shader.setFloatUniform("rotate90", if (rotate90) 1f else 0f)

            val paint = Paint(Paint.FILTER_BITMAP_FLAG).apply { this.shader = shader }
            val canvas = renderNode.beginRecording()
            canvas.drawRect(0f, 0f, outW.toFloat(), outH.toFloat(), paint)
            renderNode.endRecording()

            hardwareRenderer.createRenderRequest()
                .setWaitForPresent(true)
                .syncAndDraw()

            val image = imageReader.acquireNextImage() ?: return null
            try {
                image.hardwareBuffer
            } finally {
                image.close()
            }
        } finally {
            renderNode.discardDisplayList()
            hardwareRenderer.destroy()
            imageReader.close()
        }
    }

    @RequiresApi(Build.VERSION_CODES.Q)
    @SuppressLint("WrongConstant")
    private fun renderCropWithRenderNode(
        srcBitmap: Bitmap,
        clampedRect: RectF,
        outW: Int,
        outH: Int,
        rotate90: Boolean
    ): HardwareBuffer? {
        val imageReader = ImageReader.newInstance(
            outW,
            outH,
            PixelFormat.RGBA_8888,
            2,
            HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE or HardwareBuffer.USAGE_GPU_COLOR_OUTPUT
        )
        val renderNode = RenderNode("GpuFaceCrop")
        val hardwareRenderer = HardwareRenderer()
        return try {
            hardwareRenderer.setSurface(imageReader.surface)
            hardwareRenderer.setContentRoot(renderNode)
            renderNode.setPosition(0, 0, outW, outH)

            val matrix = Matrix().apply {
                if (rotate90) setRotate(90f)
                postTranslate(-clampedRect.left, -clampedRect.top)
                postScale(outW / clampedRect.width(), outH / clampedRect.height())
            }
            val bitmapShader = BitmapShader(srcBitmap, Shader.TileMode.CLAMP, Shader.TileMode.CLAMP)
            bitmapShader.setLocalMatrix(matrix)
            val paint = Paint(Paint.FILTER_BITMAP_FLAG).apply { shader = bitmapShader }

            val canvas = renderNode.beginRecording()
            canvas.drawRect(0f, 0f, outW.toFloat(), outH.toFloat(), paint)
            renderNode.endRecording()

            hardwareRenderer.createRenderRequest()
                .setWaitForPresent(true)
                .syncAndDraw()

            val image = imageReader.acquireNextImage() ?: return null
            try {
                image.hardwareBuffer
            } finally {
                image.close()
            }
        } finally {
            renderNode.discardDisplayList()
            hardwareRenderer.destroy()
            imageReader.close()
        }
    }

    private fun cropSoftwareFallback(
        srcBitmap: Bitmap,
        cropRect: RectF,
        outW: Int,
        outH: Int,
        rotate90: Boolean
    ): Bitmap {
        val srcW = srcBitmap.width.coerceAtLeast(1)
        val srcH = srcBitmap.height.coerceAtLeast(1)
        val clamped = clampRect(cropRect, srcW.toFloat(), srcH.toFloat())
        val readableSrc = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O &&
            srcBitmap.config == Bitmap.Config.HARDWARE
        ) {
            srcBitmap.copy(Bitmap.Config.ARGB_8888, false)
        } else {
            srcBitmap
        }
        return try {
            val resultBitmap = Bitmap.createBitmap(outW, outH, Bitmap.Config.ARGB_8888)
            val resultCanvas = Canvas(resultBitmap)
            val matrix = Matrix().apply {
                if (rotate90) setRotate(90f)
                postTranslate(-clamped.left, -clamped.top)
                postScale(outW / clamped.width(), outH / clamped.height())
            }
            val shader = BitmapShader(readableSrc, Shader.TileMode.CLAMP, Shader.TileMode.CLAMP)
            shader.setLocalMatrix(matrix)
            val paint = Paint(Paint.FILTER_BITMAP_FLAG).apply {
                color = Color.WHITE
                this.shader = shader
            }
            resultCanvas.drawRect(0f, 0f, outW.toFloat(), outH.toFloat(), paint)
            resultBitmap
        } finally {
            if (readableSrc !== srcBitmap) {
                readableSrc.recycle()
            }
        }
    }

    internal fun clampRect(rect: RectF, maxW: Float, maxH: Float): RectF {
        val safeMaxW = maxW.coerceAtLeast(1f)
        val safeMaxH = maxH.coerceAtLeast(1f)
        val left = rect.left.coerceIn(0f, safeMaxW - 1f)
        val top = rect.top.coerceIn(0f, safeMaxH - 1f)
        val right = rect.right.coerceIn(left + 1f, safeMaxW)
        val bottom = rect.bottom.coerceIn(top + 1f, safeMaxH)
        return RectF(left, top, right, bottom)
    }
}
