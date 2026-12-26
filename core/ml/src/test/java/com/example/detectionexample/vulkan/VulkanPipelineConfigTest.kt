package com.example.detectionexample.vulkan

import com.example.detectionexample.config.DeviceType
import com.example.detectionexample.config.ModelConfig
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34])
class VulkanPipelineConfigTest {

    @Test
    fun deviceType_containsVulkanAndRemovesNnapi() {
        val names = DeviceType.entries.map { it.name }
        assertTrue(names.contains("VULKAN"))
        assertFalse(names.contains("NNAPI"))
    }

    @Test
    fun modelConfig_defaultsToVulkanAndRegistersNcnnScrfd() {
        assertEquals(DeviceType.VULKAN, ModelConfig.DETECTOR_DEFAULT_DEVICE)
        assertEquals(DeviceType.VULKAN, ModelConfig.EXTRACTOR_DEFAULT_DEVICE)
        assertEquals("ncnn_scrfd_vulkan", ModelConfig.NCNN_SCRFD_CODENAME)
    }

    @Test
    fun unpackDetections_decodesBoundingBoxScoreLabelAndLandmarks() {
        val packed = floatArrayOf(
            10f, 20f, 110f, 140f, // rect
            0.92f, // confidence
            0f, // label index
            6f, // landmark count
            30f, 50f, // lm0
            80f, 50f, // lm1
            55f, 80f, // lm2
            55f, 110f, // lm3
            20f, 65f, // lm4
            90f, 65f // lm5
        )
        val detections = NativeVisionBridge.unpackDetections(
            packed = packed,
            labels = listOf("Face"),
            defaultTitle = "Unknown"
        )
        assertEquals(1, detections.size)
        val det = detections[0]
        assertEquals("Face", det.title)
        assertEquals(0.92f, det.confidence, 1e-4f)
        assertEquals(10f, det.location.left, 1e-4f)
        assertEquals(140f, det.location.bottom, 1e-4f)
        assertEquals(6, det.landmark.size)
        assertEquals(80f, det.landmark[1].x, 1e-4f)
        assertEquals(110f, det.landmark[3].y, 1e-4f)
    }

    @Test
    fun unpackDetections_handlesNullAndShortBuffersSafely() {
        assertTrue(NativeVisionBridge.unpackDetections(null).isEmpty())
        assertTrue(NativeVisionBridge.unpackDetections(floatArrayOf(1f, 2f, 3f)).isEmpty())
    }
}
