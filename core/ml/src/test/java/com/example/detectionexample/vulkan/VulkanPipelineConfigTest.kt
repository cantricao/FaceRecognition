package com.example.detectionexample.vulkan

import com.example.detectionexample.config.DeviceType
import com.example.detectionexample.config.ModelConfig
import com.example.detectionexample.litert.LiteRtEnvironment
import com.example.detectionexample.litert.NpuModelSelector
import com.example.detectionexample.litert.NpuVendor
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
        assertTrue(names.contains("NPU"))
        assertFalse(names.contains("NNAPI"))
    }

    @Test
    fun modelConfig_defaultsToVulkanAndRegistersNcnnScrfd() {
        assertEquals(DeviceType.VULKAN, ModelConfig.DETECTOR_DEFAULT_DEVICE)
        assertEquals(DeviceType.VULKAN, ModelConfig.EXTRACTOR_DEFAULT_DEVICE)
        assertEquals("ncnn_scrfd_vulkan", ModelConfig.NCNN_SCRFD_CODENAME)
    }

    @Test
    fun qairtEnv_buildsExpectedAdspLibraryPathAndBridgeDefaults() {
        val customPath = LiteRtEnvironment.buildAdspLibraryPath("/data/app/pkg/lib/arm64")
        assertTrue(customPath.startsWith("/data/app/pkg/lib/arm64;"))
        assertTrue(customPath.contains("/system/lib/rfsa/adsp"))
        assertTrue(customPath.contains("/vendor/lib/rfsa/adsp"))
        assertTrue(customPath.endsWith("/dsp"))

        val emptyPath = LiteRtEnvironment.buildAdspLibraryPath("   ")
        assertFalse(emptyPath.startsWith(";"))
        assertEquals("/system/lib/rfsa/adsp;/system/vendor/lib/rfsa/adsp;/dsp", emptyPath)

        assertEquals(3, NativeVisionBridge.DELEGATE_NPU)
        assertEquals("unloaded", NativeVisionBridge.getLiteRtDelegationSummary(0L))
    }

    @Test
    fun resolvePrimaryNpuVendor_handlesAllSupportedVendorsAndSamsungDispatchGate() {
        assertEquals(
            NpuVendor.QUALCOMM,
            LiteRtEnvironment.resolvePrimaryNpuVendor(true, true, true, true, true)
        )
        assertEquals(
            NpuVendor.MEDIATEK,
            LiteRtEnvironment.resolvePrimaryNpuVendor(false, true, false, false, false)
        )
        assertEquals(
            NpuVendor.GOOGLE_TENSOR,
            LiteRtEnvironment.resolvePrimaryNpuVendor(false, false, true, false, false)
        )
        assertEquals(
            NpuVendor.SAMSUNG,
            LiteRtEnvironment.resolvePrimaryNpuVendor(false, false, false, true, true)
        )
        assertEquals(
            NpuVendor.NONE,
            LiteRtEnvironment.resolvePrimaryNpuVendor(false, false, false, true, false)
        )
        assertEquals(
            NpuVendor.NONE,
            LiteRtEnvironment.resolvePrimaryNpuVendor(false, false, false, false, true)
        )
        val summary = LiteRtEnvironment.formatNpuStatusSummary()
        assertTrue(summary.contains("tensor="))
        assertTrue(summary.contains("dispatchBundled="))
    }

    @Test
    fun npuModelSelector_prefersAiPackAssetAndFallsBackToBase() {
        val base = "scrfd500m_480x640_float32.tflite"
        assertEquals(
            "models/$base",
            NpuModelSelector.resolveAssetPath(base) { it == "models/$base" }
        )
        assertEquals(
            base,
            NpuModelSelector.resolveAssetPath(base) { false }
        )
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
