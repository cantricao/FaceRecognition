package com.example.detectionexample.facepaint

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.ink.brush.TextureBitmapStore
import com.example.detectionexample.feature.detection.R
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update

/**
 * Provides tiled texture bitmaps to Jetpack Ink's [androidx.ink.rendering.android.canvas.CanvasStrokeRenderer]
 * and `InProgressStrokes`, exposing a reactive [generation] counter for bitmap-shader invalidation.
 */
class FacePaintTextureStore(context: Context) : TextureBitmapStore {
    private val resources = context.applicationContext.resources
    private val textureResources: Map<String, Int> = mapOf(
        SPARKLY_TEXTURE_ID to R.drawable.face_paint_sparkly,
        SPARKLY_NORMAL_TEXTURE_ID to R.drawable.face_paint_sparkly_normal,
    )
    private val loadedBitmaps = mutableMapOf<String, Bitmap>()

    private val _generation = MutableStateFlow(0)
    val generation: StateFlow<Int> = _generation.asStateFlow()

    override operator fun get(clientTextureId: String): Bitmap? {
        return synchronized(loadedBitmaps) {
            loadedBitmaps.getOrPut(clientTextureId) {
                textureResources[clientTextureId]?.let { resId ->
                    BitmapFactory.decodeResource(resources, resId)
                } ?: return null
            }
        }
    }

    fun registerTexture(textureId: String, bitmap: Bitmap) {
        synchronized(loadedBitmaps) {
            loadedBitmaps[textureId] = bitmap
        }
        _generation.update { it + 1 }
    }

    companion object {
        const val SPARKLY_TEXTURE_ID = "face-paint-sparkly"
        const val SPARKLY_NORMAL_TEXTURE_ID = "face-paint-sparkly-normal"
    }
}

val LocalFacePaintTextureStore = staticCompositionLocalOf<FacePaintTextureStore> {
    error("No FacePaintTextureStore provided")
}
