package com.example.detectionexample.firebaseai

import android.content.Context
import android.graphics.Bitmap
import android.util.Log
import com.example.detectionexample.BuildConfig
import com.example.detectionexample.genai.FaceAttributeAnalysis
import com.google.firebase.Firebase
import com.google.firebase.FirebaseApp
import com.google.firebase.ai.Chat
import com.google.firebase.ai.GenerativeModel
import com.google.firebase.ai.ai
import com.google.firebase.ai.type.GenerativeBackend
import com.google.firebase.ai.type.Schema
import com.google.firebase.ai.type.content
import com.google.firebase.ai.type.generationConfig
import com.google.firebase.appcheck.FirebaseAppCheck
import com.google.firebase.appcheck.debug.DebugAppCheckProviderFactory
import com.google.firebase.appcheck.playintegrity.PlayIntegrityAppCheckProviderFactory
import com.google.firebase.remoteconfig.remoteConfig
import dagger.hilt.android.qualifiers.ApplicationContext
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.flow
import kotlinx.coroutines.flow.mapNotNull
import org.json.JSONObject
import java.util.concurrent.atomic.AtomicBoolean
import javax.inject.Inject
import javax.inject.Singleton

/**
 * Manages Firebase AI Logic (Gemini Developer API) integration with:
 * - Mandatory App Check provider setup (Debug in debug builds, Play Integrity in release builds)
 * - Firebase Remote Config dynamic model lookup (defaulting to current `gemini-helium`)
 * - Multi-turn streaming chat (text + multimodal image)
 * - Structured JSON Output (`Schema.obj`) matching [FaceAttributeAnalysis]
 */
@Singleton
open class FirebaseAiLogicManager @Inject constructor(
    @param:ApplicationContext private val context: Context,
) {
    private val appCheckInitialized = AtomicBoolean(false)
    private var activeChat: Chat? = null
    private var activeModel: GenerativeModel? = null

    @Volatile
    var selectedModelName: String = DEFAULT_MODEL
        private set

    open fun isConfigured(): Boolean = runCatching {
        FirebaseApp.getApps(context).isNotEmpty()
    }.getOrDefault(false)

    /**
     * Installs Firebase App Check when `google-services.json` is configured.
     * Safe no-op when Firebase is not yet provisioned so app startup never crashes.
     */
    fun initializeIfConfigured(): Boolean {
        if (!isConfigured()) {
            Log.i(TAG, "FirebaseApp not initialized yet (add google-services.json & run firebase init ailogic).")
            return false
        }
        if (appCheckInitialized.compareAndSet(false, true)) {
            runCatching {
                val providerFactory = if (BuildConfig.DEBUG) {
                    DebugAppCheckProviderFactory.getInstance()
                } else {
                    PlayIntegrityAppCheckProviderFactory.getInstance()
                }
                FirebaseAppCheck.getInstance().installAppCheckProviderFactory(providerFactory)
                Log.i(TAG, "Firebase App Check installed (debug=${BuildConfig.DEBUG}).")
            }.onFailure { error ->
                Log.w(TAG, "Failed to install Firebase App Check provider: ${error.message}")
            }
            resolveRemoteConfigModel()
        }
        return true
    }

    private fun resolveRemoteConfigModel() {
        runCatching {
            val remoteConfig = Firebase.remoteConfig
            remoteConfig.setDefaultsAsync(mapOf(REMOTE_CONFIG_MODEL_KEY to DEFAULT_MODEL))
            remoteConfig.fetchAndActivate()
            val remoteModel = remoteConfig.getString(REMOTE_CONFIG_MODEL_KEY)
            if (remoteModel.isNotBlank() && remoteModel in SUPPORTED_MODELS) {
                selectedModelName = remoteModel
            }
        }.onFailure { error ->
            Log.d(TAG, "Remote Config model resolution skipped: ${error.message}")
        }
    }

    open fun resetChat(modelName: String = selectedModelName) {
        val safeModel = if (modelName in SUPPORTED_MODELS) modelName else DEFAULT_MODEL
        selectedModelName = safeModel
        activeChat = null
        activeModel = null
    }

    private fun getOrCreateModel(modelName: String = selectedModelName): GenerativeModel {
        val existing = activeModel
        if (existing != null && selectedModelName == modelName) {
            return existing
        }
        val created = Firebase.ai(backend = GenerativeBackend.googleAI())
            .generativeModel(modelName = modelName)
        activeModel = created
        return created
    }

    private fun getOrCreateChat(): Chat {
        val existing = activeChat
        if (existing != null) return existing
        val created = getOrCreateModel(selectedModelName).startChat(
            history = listOf(
                content("user") {
                    text("You are an assistant inside an Android FaceRecognition app using Vulkan, AGSL, and LiteRT.")
                },
                content("model") {
                    text(
                        "Understood. I can answer questions about detected faces, image quality, and app features concisely."
                    )
                }
            )
        )
        activeChat = created
        return created
    }

    open fun streamChatMessage(prompt: String, image: Bitmap? = null): Flow<String> {
        if (!initializeIfConfigured()) {
            return flow {
                error(UNCONFIGURED_MESSAGE)
            }
        }
        val requestContent = content("user") {
            if (image != null) {
                image(image)
            }
            text(prompt)
        }
        return getOrCreateChat()
            .sendMessageStream(requestContent)
            .mapNotNull { chunk -> chunk.text }
    }

    open suspend fun analyzeFaceStructured(faceBitmap: Bitmap): Result<FaceAttributeAnalysis> {
        if (!initializeIfConfigured()) {
            return Result.failure(IllegalStateException(UNCONFIGURED_MESSAGE))
        }
        return try {
            val faceSchema = Schema.obj(
                properties = mapOf(
                    "expression" to Schema.string("Primary facial expression, e.g. Smiling, Neutral, Surprised"),
                    "ageGroup" to Schema.string("Generalized age bracket, e.g. Child, Young Adult, Adult, Senior"),
                    "accessories" to Schema.string("Visible accessories, e.g. Glasses, Sunglasses, Hat, Mask, or None"),
                    "imageQuality" to Schema.string("Image lighting and clarity, e.g. Clear, Dim, Overexposed, or Blurry"),
                    "summary" to Schema.string("Brief one-sentence objective summary of observable visual attributes")
                )
            )
            val structuredModel = Firebase.ai(backend = GenerativeBackend.googleAI()).generativeModel(
                modelName = selectedModelName,
                generationConfig = generationConfig {
                    responseMimeType = "application/json"
                    responseSchema = faceSchema
                }
            )
            val response = structuredModel.generateContent(
                content {
                    image(faceBitmap)
                    text(
                        "Analyze observable facial expression, age group, accessories, image quality, and provide a one-sentence summary."
                    )
                }
            )
            val rawJson = response.text?.trim().orEmpty()
            Result.success(parseFaceAttributeJson(rawJson))
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Log.e(TAG, "Firebase AI structured face analysis failed: ${e.message}", e)
            Result.failure(e)
        }
    }

    companion object {
        private const val TAG = "FirebaseAiLogicManager"
        const val REMOTE_CONFIG_MODEL_KEY = "firebase_ai_model_name"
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
            "Firebase AI Logic is not configured yet. Add google-services.json to app/ and run `npx -y firebase-tools@latest init ailogic`."

        fun parseFaceAttributeJson(rawJson: String): FaceAttributeAnalysis {
            return runCatching {
                val obj = JSONObject(rawJson)
                FaceAttributeAnalysis(
                    expression = obj.optString("expression", ""),
                    ageGroup = obj.optString("ageGroup", ""),
                    accessories = obj.optString("accessories", ""),
                    imageQuality = obj.optString("imageQuality", ""),
                    summary = obj.optString("summary", rawJson)
                )
            }.getOrElse {
                FaceAttributeAnalysis(summary = rawJson)
            }
        }
    }
}
