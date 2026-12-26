package com.example.detectionexample.wear.ai

import androidx.test.core.app.ApplicationProvider
import kotlinx.coroutines.flow.toList
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34])
class WearFirebaseAiManagerTest {

    @Test
    fun defaultModel_and_supportedModels_excludeDeprecatedGemini20() {
        assertEquals("gemini-helium", WearFirebaseAiManager.DEFAULT_MODEL)
        assertTrue(WearFirebaseAiManager.SUPPORTED_MODELS.contains("gemini-helium"))
        assertTrue(WearFirebaseAiManager.SUPPORTED_MODELS.contains("gemini-4-hydrogen"))
        assertTrue(
            WearFirebaseAiManager.SUPPORTED_MODELS.none { it.startsWith("gemini-2.0") }
        )
    }

    @Test
    fun streamSecuritySummary_whenUnconfigured_emitsUnconfiguredMessage() = runTest {
        val context = ApplicationProvider.getApplicationContext<android.content.Context>()
        val manager = WearFirebaseAiManager(context)

        assertFalse(manager.isConfigured())
        val emissions = manager.streamSecuritySummary(enrolledCount = 4).toList()
        assertEquals(listOf(WearFirebaseAiManager.UNCONFIGURED_MESSAGE), emissions)
    }
}
