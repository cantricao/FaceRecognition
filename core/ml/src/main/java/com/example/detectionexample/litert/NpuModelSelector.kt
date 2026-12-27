package com.example.detectionexample.litert

import android.content.Context

/**
 * Resolves a model asset path by preferring a Play AI Pack device-targeted AOT model
 * (`models/<fileName>`, delivered via `assets/models#group_<SoC>/` at install time) and
 * falling back cleanly to the base APK asset (`<fileName>`).
 */
object NpuModelSelector {
    const val AI_PACK_MODELS_DIR = "models"

    fun resolveAssetPath(
        baseModelAsset: String,
        aiPackAssetExists: (String) -> Boolean
    ): String {
        val candidate = "$AI_PACK_MODELS_DIR/$baseModelAsset"
        return if (aiPackAssetExists(candidate)) candidate else baseModelAsset
    }

    fun resolveAssetPath(context: Context, baseModelAsset: String): String =
        resolveAssetPath(baseModelAsset) { candidate ->
            runCatching {
                context.assets.open(candidate).use { }
                true
            }.getOrDefault(false)
        }
}
