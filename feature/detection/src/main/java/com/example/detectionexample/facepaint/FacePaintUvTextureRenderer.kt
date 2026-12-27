package com.example.detectionexample.facepaint

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Matrix
import android.graphics.PorterDuff
import androidx.core.graphics.withSave
import androidx.ink.rendering.android.canvas.CanvasStrokeRenderer
import androidx.ink.strokes.Stroke
import com.example.detectionexample.vulkan.NativeVisionBridge

/**
 * Renders finalized UV-space Jetpack Ink strokes offscreen into a reusable 512x512 RGBA8 [Bitmap]
 * ONLY when strokes change (avoiding Apple's per-frame `PKDrawing.image(...)` re-rasterization),
 * then pushes the updated texture to Vulkan 1.3's Cook-Torrance GGX PBR shader via JNI.
 */
class FacePaintUvTextureRenderer(
    private val textureStore: FacePaintTextureStore,
    val textureSize: Int = UV_TEXTURE_SIZE,
) {
    private val bitmap: Bitmap = Bitmap.createBitmap(
        textureSize,
        textureSize,
        Bitmap.Config.ARGB_8888,
    )
    private val canvas = Canvas(bitmap)
    private val identityMatrix = Matrix()
    private var renderer: CanvasStrokeRenderer = CanvasStrokeRenderer.create(textureStore)
    private var lastCacheGen: Int = textureStore.generation.value
    private var normalUploaded = false

    fun uploadNormalMapIfNeeded() {
        if (normalUploaded) return
        val normalBmp = textureStore[FacePaintTextureStore.SPARKLY_NORMAL_TEXTURE_ID] ?: return
        val rgbaNormal = if (normalBmp.config == Bitmap.Config.ARGB_8888) {
            normalBmp
        } else {
            normalBmp.copy(Bitmap.Config.ARGB_8888, false) ?: return
        }
        if (NativeVisionBridge.updateFacePaintNormalBitmap(rgbaNormal)) {
            normalUploaded = true
        }
        if (rgbaNormal !== normalBmp) {
            rgbaNormal.recycle()
        }
    }

    /**
     * Re-renders [uvStrokes] onto the reusable 512x512 offscreen UV texture and uploads to Vulkan.
     * Note: `CanvasStrokeRenderer.create(textureStore)` automatically uses path rendering on
     * software `Canvas(bitmap)` per Jetpack Ink 1.0+ contract.
     */
    fun renderAndUpload(uvStrokes: List<Stroke>): Boolean {
        val currentGen = textureStore.generation.value
        if (currentGen != lastCacheGen) {
            renderer = CanvasStrokeRenderer.create(textureStore)
            lastCacheGen = currentGen
        }
        uploadNormalMapIfNeeded()

        canvas.drawColor(Color.TRANSPARENT, PorterDuff.Mode.CLEAR)
        uvStrokes.forEach { stroke ->
            canvas.withSave {
                renderer.draw(
                    canvas = this,
                    stroke = stroke,
                    strokeToScreenTransform = identityMatrix,
                )
            }
        }
        return NativeVisionBridge.updateFacePaintAlbedoBitmap(bitmap)
    }

    fun release() {
        if (!bitmap.isRecycled) {
            bitmap.recycle()
        }
    }

    companion object {
        const val UV_TEXTURE_SIZE = 512
    }
}
