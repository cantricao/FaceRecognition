package com.example.detectionexample.wear.ai

import android.content.Context
import com.example.detectionexample.wear.BuildConfig
import com.google.firebase.Firebase
import com.google.firebase.FirebaseApp
import com.google.firebase.ai.ai
import com.google.firebase.ai.type.GenerativeBackend
import com.google.firebase.appcheck.FirebaseAppCheck
import com.google.firebase.appcheck.debug.DebugAppCheckProviderFactory
import com.google.firebase.appcheck.playintegrity.PlayIntegrityAppCheckProviderFactory
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.flow
import kotlinx.coroutines.flow.mapNotNull
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Wear OS Firebase AI Logic helper using the Gemini Developer API (`gemini-helium`)
 * with App Check protection for concise wrist-friendly recognition summaries.
 */
class WearFirebaseAiManager(
    private val context: Context,
) {
    private val appCheckInitialized = AtomicBoolean(false)

    fun isConfigured(): Boolean = runCatching {
        FirebaseApp.getApps(context).isNotEmpty()
    }.getOrDefault(false)

    fun ensureAppCheck(): Boolean {
        if (!isConfigured()) return false
        if (appCheckInitialized.compareAndSet(false, true)) {
            return runCatching {
                val factory = if (BuildConfig.DEBUG) {
                    DebugAppCheckProviderFactory.getInstance()
                } else {
                    PlayIntegrityAppCheckProviderFactory.getInstance()
                }
                FirebaseAppCheck.getInstance().installAppCheckProviderFactory(factory)
                true
            }.getOrDefault(false)
        }
        return true
    }

    fun streamSecuritySummary(enrolledCount: Int): Flow<String> {
        if (!ensureAppCheck()) {
            return flow {
                emit(UNCONFIGURED_MESSAGE)
            }
        }
        val model = Firebase.ai(backend = GenerativeBackend.googleAI())
            .generativeModel(modelName = DEFAULT_MODEL)
        val prompt = "Give a concise 2-sentence Wear OS security tip for a face recognition companion with $enrolledCount enrolled identities."
        return model.generateContentStream(prompt).mapNotNull { chunk -> chunk.text }
    }

    companion object {
        const val DEFAULT_MODEL = "gemini-helium"
        val SUPPORTED_MODELS = listOf(
            "gemini-helium",
            "gemini-4-hydrogen",
            "gemini-4-neon",
            "gemini-4-carbon",
            "gemini-3.8-flash",
            "gemini-3.5-flash-lite",
        )
        const val UNCONFIGURED_MESSAGE =
            "Add google-services.json to wear/ and run firebase init ailogic to enable Gemini."
    }
}
