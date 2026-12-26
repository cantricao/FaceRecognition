package com.example.detectionexample.firebaseai

import android.content.Context
import android.graphics.Bitmap
import com.example.detectionexample.genai.FaceAttributeAnalysis
import com.example.detectionexample.util.MainDispatcherRule
import io.mockk.mockk
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.flow
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34])
class FirebaseAiViewModelTest {

    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    private class FakeFirebaseAiLogicManager(
        context: Context,
    ) : FirebaseAiLogicManager(context) {
        var configured: Boolean = false
        var chunksToEmit: List<String> = emptyList()
        var nextAnalysisResult: Result<FaceAttributeAnalysis> =
            Result.failure(IllegalStateException("unset"))
        var lastResetModel: String? = null

        override fun isConfigured(): Boolean = configured

        override fun resetChat(modelName: String) {
            lastResetModel = modelName
            super.resetChat(modelName)
        }

        override fun streamChatMessage(prompt: String, image: Bitmap?): Flow<String> = flow {
            chunksToEmit.forEach { emit(it) }
        }

        override suspend fun analyzeFaceStructured(faceBitmap: Bitmap): Result<FaceAttributeAnalysis> =
            nextAnalysisResult
    }

    private lateinit var fakeManager: FakeFirebaseAiLogicManager
    private lateinit var viewModel: FirebaseAiViewModel

    @Before
    fun setUp() {
        val mockContext = mockk<Context>(relaxed = true)
        fakeManager = FakeFirebaseAiLogicManager(mockContext)
        viewModel = FirebaseAiViewModel(fakeManager)
    }

    @Test
    fun defaultModel_and_supportedModels_excludeDeprecatedGemini20() {
        assertEquals("gemini-helium", FirebaseAiLogicManager.DEFAULT_MODEL)
        assertEquals("gemini-helium", viewModel.uiState.value.selectedModel)
        assertTrue(FirebaseAiLogicManager.SUPPORTED_MODELS.contains("gemini-helium"))
        assertTrue(FirebaseAiLogicManager.SUPPORTED_MODELS.contains("gemini-4-hydrogen"))
        assertTrue(
            FirebaseAiLogicManager.SUPPORTED_MODELS.none { it.startsWith("gemini-2.0") }
        )
    }

    @Test
    fun selectModel_updatesSelectedModel_andClearsConversation() {
        viewModel.selectModel("gemini-3.8-flash")
        assertEquals("gemini-3.8-flash", fakeManager.lastResetModel)
        assertEquals("gemini-3.8-flash", viewModel.uiState.value.selectedModel)
        assertTrue(viewModel.uiState.value.messages.isEmpty())
        assertNull(viewModel.uiState.value.errorMessage)
    }

    @Test
    fun selectModel_unsupportedModel_fallsBackToDefault() {
        viewModel.selectModel("gemini-2.0-flash")
        assertEquals(FirebaseAiLogicManager.DEFAULT_MODEL, viewModel.uiState.value.selectedModel)
    }

    @Test
    fun sendMessage_whenUnconfigured_setsGracefulErrorMessage() = runTest {
        fakeManager.configured = false
        viewModel.sendMessage("Describe the camera pipeline")
        advanceUntilIdle()

        val state = viewModel.uiState.value
        assertFalse(state.isConfigured)
        assertFalse(state.isBusy)
        assertEquals(FirebaseAiLogicManager.UNCONFIGURED_MESSAGE, state.errorMessage)
        assertTrue(state.messages.isEmpty())
    }

    @Test
    fun sendMessage_whenConfigured_accumulatesStreamingChunks() = runTest {
        fakeManager.configured = true
        fakeManager.chunksToEmit = listOf("Vulkan ", "compute ", "active.")

        viewModel.sendMessage("Pipeline status?")
        advanceUntilIdle()

        val state = viewModel.uiState.value
        assertTrue(state.isConfigured)
        assertFalse(state.isBusy)
        assertEquals("", state.streamingReply)
        assertEquals(2, state.messages.size)
        assertEquals("user", state.messages[0].sender)
        assertEquals("Pipeline status?", state.messages[0].text)
        assertEquals("model", state.messages[1].sender)
        assertEquals("Vulkan compute active.", state.messages[1].text)
    }

    @Test
    fun analyzeFace_whenConfigured_storesStructuredResult() = runTest {
        val expected = FaceAttributeAnalysis(
            expression = "Smiling",
            ageGroup = "Young Adult",
            accessories = "Glasses",
            imageQuality = "Clear",
            summary = "Sharp well-lit portrait."
        )
        fakeManager.configured = true
        fakeManager.nextAnalysisResult = Result.success(expected)

        viewModel.analyzeFace(mockk(relaxed = true))
        advanceUntilIdle()

        val state = viewModel.uiState.value
        assertFalse(state.isBusy)
        assertNull(state.errorMessage)
        assertEquals(expected, state.lastAnalysis)
    }

    @Test
    fun analyzeFace_whenUnconfigured_setsGracefulErrorMessage() = runTest {
        fakeManager.configured = false
        viewModel.analyzeFace(mockk(relaxed = true))
        advanceUntilIdle()

        val state = viewModel.uiState.value
        assertFalse(state.isBusy)
        assertEquals(FirebaseAiLogicManager.UNCONFIGURED_MESSAGE, state.errorMessage)
        assertNull(state.lastAnalysis)
    }

    @Test
    fun parseFaceAttributeJson_validAndInvalidPayloads() {
        val validJson = """
            {
              "expression": "Neutral",
              "ageGroup": "Adult",
              "accessories": "None",
              "imageQuality": "Sharp",
              "summary": "Clear frontal face crop."
            }
        """.trimIndent()
        val parsed = FirebaseAiLogicManager.parseFaceAttributeJson(validJson)
        assertEquals("Neutral", parsed.expression)
        assertEquals("Adult", parsed.ageGroup)
        assertEquals("None", parsed.accessories)
        assertEquals("Sharp", parsed.imageQuality)
        assertEquals("Clear frontal face crop.", parsed.summary)

        val fallback = FirebaseAiLogicManager.parseFaceAttributeJson("plain text output")
        assertEquals("plain text output", fallback.summary)
    }
}
