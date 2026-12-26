package com.example.detectionexample.telemetry

import com.example.detectionexample.config.DeviceType
import com.example.detectionexample.vulkan.NativeVisionBridge
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class PipelineTelemetryTest {

    private fun buildRawStats(
        acquire: Float = 0.4f,
        yuv: Float = 1.2f,
        preprocess: Float = 0.8f,
        inference: Float = 6.5f,
        postprocess: Float = 0.3f,
        agslCrop: Float = 0.9f,
        render: Float = 2.1f,
        total: Float = 12.2f,
    ): FloatArray {
        val raw = FloatArray(NativeVisionBridge.STAGE_COUNT * 4)
        val values = listOf(acquire, yuv, preprocess, inference, postprocess, agslCrop, render, total)
        values.forEachIndexed { idx, ms ->
            val base = idx * 4
            raw[base] = ms
            raw[base + 1] = ms * 1.2f
            raw[base + 2] = if (idx in listOf(1, 2, 6)) ms * 0.7f else -1f
            raw[base + 3] = 30f
        }
        return raw
    }

    @Test
    fun parseStats_computesStageSharesAndFps() {
        val snapshot = PipelineBenchmarkAdvisor.buildSnapshot(
            vulkanInfo = "Vulkan 1.3.283 | Adreno 750 | sync2=1 maint4=1 syncFd=1 ts=1",
            rawFlat = buildRawStats(),
            thermal = ThermalSnapshot(statusCode = 0, statusLabel = "NONE", headroomForecast5s = 0.25f)
        )
        assertEquals(NativeVisionBridge.STAGE_COUNT, snapshot.stages.size)
        assertEquals(12.2f, snapshot.totalAvgMs, 0.01f)
        assertTrue(snapshot.estimatedFps > 80f)
        val infer = snapshot.stages.first { it.stageId == NativeVisionBridge.STAGE_INFERENCE }
        assertEquals("inference", infer.stageName)
        assertTrue(infer.sharePercent in 50f..55f)
    }

    @Test
    fun recommend_whenThermalThrottling_prefersNpu() {
        val stages = PipelineBenchmarkAdvisor.parseStats(buildRawStats())
        val hot = ThermalSnapshot(statusCode = 3, statusLabel = "SEVERE", headroomForecast5s = 0.96f)
        assertTrue(hot.isThrottling)
        val rec = PipelineBenchmarkAdvisor.recommend(stages, hot, hasNpuAccelerator = true)
        assertEquals(DeviceType.NPU, rec.detectorBackend)
        assertEquals(DeviceType.NPU, rec.extractorBackend)
    }

    @Test
    fun recommend_whenThermalThrottlingWithoutNpu_prefersCpuSimd() {
        val stages = PipelineBenchmarkAdvisor.parseStats(buildRawStats())
        val hot = ThermalSnapshot(statusCode = 2, statusLabel = "MODERATE", headroomForecast5s = 0.92f)
        val rec = PipelineBenchmarkAdvisor.recommend(stages, hot, hasNpuAccelerator = false)
        assertEquals(DeviceType.CPU, rec.detectorBackend)
        assertEquals(DeviceType.CPU, rec.extractorBackend)
    }

    @Test
    fun recommend_whenTinyModelLatency_prefersCpuSimdDetector() {
        val stages = PipelineBenchmarkAdvisor.parseStats(buildRawStats(inference = 0.7f, total = 6.4f))
        val cool = ThermalSnapshot(statusCode = 0, statusLabel = "NONE", headroomForecast5s = 0.1f)
        assertFalse(cool.isThrottling)
        val rec = PipelineBenchmarkAdvisor.recommend(stages, cool, hasNpuAccelerator = true)
        assertEquals(DeviceType.CPU, rec.detectorBackend)
        assertEquals(DeviceType.VULKAN, rec.extractorBackend)
    }

    @Test
    fun recommend_whenInferenceDominates_prefersNpu() {
        val stages = PipelineBenchmarkAdvisor.parseStats(buildRawStats(inference = 24.0f, total = 35.0f))
        val cool = ThermalSnapshot(statusCode = 0, statusLabel = "NONE", headroomForecast5s = 0.3f)
        val rec = PipelineBenchmarkAdvisor.recommend(stages, cool, hasNpuAccelerator = true)
        assertEquals(DeviceType.NPU, rec.detectorBackend)
    }

    @Test
    fun recommend_whenBalancedWithin30Fps_keepsVulkan() {
        val stages = PipelineBenchmarkAdvisor.parseStats(buildRawStats(inference = 4.0f, total = 12.0f))
        val cool = ThermalSnapshot(statusCode = 0, statusLabel = "NONE", headroomForecast5s = 0.2f)
        val rec = PipelineBenchmarkAdvisor.recommend(stages, cool, hasNpuAccelerator = true)
        assertEquals(DeviceType.VULKAN, rec.detectorBackend)
        assertEquals(DeviceType.VULKAN, rec.extractorBackend)
    }
}
