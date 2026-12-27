package com.example.detectionexample.feature.video

import android.content.Context
import androidx.media3.common.util.UnstableApi
import androidx.media3.exoplayer.ExoPlayer
import androidx.test.core.app.ApplicationProvider
import com.example.detectionexample.feature.video.vulkan.VulkanVideoConfig
import com.example.detectionexample.feature.video.vulkan.VulkanVideoProcessor
import com.example.detectionexample.vulkan.NativeVisionBridge
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@UnstableApi
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34])
class VulkanVideoProcessorTest {

    private fun applyMat4(m: FloatArray, u: Float, v: Float): Pair<Float, Float> {
        val x = m[0] * u + m[4] * v + m[12]
        val y = m[1] * u + m[5] * v + m[13]
        return x to y
    }

    @Test
    fun normalizeRotationDegrees_snapsAndWrapsAngles() {
        assertEquals(0, VulkanVideoConfig.normalizeRotationDegrees(0))
        assertEquals(90, VulkanVideoConfig.normalizeRotationDegrees(90))
        assertEquals(180, VulkanVideoConfig.normalizeRotationDegrees(180))
        assertEquals(270, VulkanVideoConfig.normalizeRotationDegrees(270))
        assertEquals(270, VulkanVideoConfig.normalizeRotationDegrees(-90))
        assertEquals(90, VulkanVideoConfig.normalizeRotationDegrees(450))
        assertEquals(0, VulkanVideoConfig.normalizeRotationDegrees(360))
    }

    @Test
    fun computeVideoTransformMatrix_matchesCameraYuvInverseMapping() {
        val mat = FloatArray(16)

        // 0 deg: (u, v) -> (u, v)
        VulkanVideoConfig.computeVideoTransformMatrix(0, mat)
        assertEquals(0.2f to 0.7f, applyMat4(mat, 0.2f, 0.7f))

        // 90 deg: (u, v) -> (v, 1 - u)
        VulkanVideoConfig.computeVideoTransformMatrix(90, mat)
        val p90 = applyMat4(mat, 0.2f, 0.7f)
        assertEquals(0.7f, p90.first, 1e-5f)
        assertEquals(0.8f, p90.second, 1e-5f)

        // 180 deg: (u, v) -> (1 - u, 1 - v)
        VulkanVideoConfig.computeVideoTransformMatrix(180, mat)
        val p180 = applyMat4(mat, 0.2f, 0.7f)
        assertEquals(0.8f, p180.first, 1e-5f)
        assertEquals(0.3f, p180.second, 1e-5f)

        // 270 deg: (u, v) -> (1 - v, u)
        VulkanVideoConfig.computeVideoTransformMatrix(270, mat)
        val p270 = applyMat4(mat, 0.2f, 0.7f)
        assertEquals(0.3f, p270.first, 1e-5f)
        assertEquals(0.2f, p270.second, 1e-5f)
    }

    @Test
    fun shouldRunDetection_respectsCadence() {
        assertTrue(VulkanVideoConfig.shouldRunDetection(0L, 3))
        assertFalse(VulkanVideoConfig.shouldRunDetection(1L, 3))
        assertFalse(VulkanVideoConfig.shouldRunDetection(2L, 3))
        assertTrue(VulkanVideoConfig.shouldRunDetection(3L, 3))
        assertTrue(VulkanVideoConfig.shouldRunDetection(1L, 0))
        assertFalse(VulkanVideoConfig.shouldRunDetection(-1L, 3))
    }

    @Test
    fun resolveVideoAspectRatio_handlesRotationAndFallbacks() {
        assertEquals(16f / 9f, VulkanVideoConfig.resolveVideoAspectRatio(0, 0, 0), 1e-5f)
        assertEquals(16f / 9f, VulkanVideoConfig.resolveVideoAspectRatio(1920, 1080, 0), 1e-4f)
        assertEquals(9f / 16f, VulkanVideoConfig.resolveVideoAspectRatio(1920, 1080, 90), 1e-4f)
        assertEquals(9f / 16f, VulkanVideoConfig.resolveVideoAspectRatio(1920, 1080, 270), 1e-4f)
        assertEquals(16f / 9f, VulkanVideoConfig.resolveVideoAspectRatio(1920, 1080, 180), 1e-4f)
    }

    @Test
    fun countDetectedFaces_usesDetectionStride() {
        assertEquals(0, VulkanVideoConfig.countDetectedFaces(null))
        assertEquals(0, VulkanVideoConfig.countDetectedFaces(FloatArray(NativeVisionBridge.DETECTION_STRIDE - 1)))
        assertEquals(1, VulkanVideoConfig.countDetectedFaces(FloatArray(NativeVisionBridge.DETECTION_STRIDE)))
        assertEquals(2, VulkanVideoConfig.countDetectedFaces(FloatArray(NativeVisionBridge.DETECTION_STRIDE * 2 + 3)))
    }

    @Test
    fun processor_attachesDetachesAndClosesSafelyOnJvmHost() {
        val context = ApplicationProvider.getApplicationContext<Context>()
        val player = ExoPlayer.Builder(context).build()
        val processor = VulkanVideoProcessor(context)
        try {
            processor.attachToPlayer(player)
            processor.detachFromPlayer()
        } finally {
            processor.close()
            player.release()
        }
        assertFalse(processor.status.value.vulkanReady)
    }
}
