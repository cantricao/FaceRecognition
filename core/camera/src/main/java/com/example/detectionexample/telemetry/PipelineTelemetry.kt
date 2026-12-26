package com.example.detectionexample.telemetry

import com.example.detectionexample.config.DeviceType
import com.example.detectionexample.vulkan.NativeVisionBridge

/**
 * Per-stage latency and GPU/CPU timing metric collected across the CameraX pipeline.
 */
data class PipelineStageMetric(
    val stageId: Int,
    val stageName: String,
    val avgCpuMs: Float,
    val p95CpuMs: Float,
    val avgGpuMs: Float,
    val sampleCount: Int,
    val sharePercent: Float,
)

/**
 * Device thermal status and headroom snapshot for backend throttling decisions.
 */
data class ThermalSnapshot(
    val statusCode: Int = 0,
    val statusLabel: String = "NONE",
    val headroomForecast5s: Float = Float.NaN,
    val skinTempCelsius: Float? = null,
) {
    val isThrottling: Boolean
        get() = statusCode >= THERMAL_MODERATE_CODE ||
            (!headroomForecast5s.isNaN() && headroomForecast5s >= HIGH_HEADROOM_THRESHOLD)

    companion object {
        const val THERMAL_MODERATE_CODE = 2
        const val HIGH_HEADROOM_THRESHOLD = 0.90f
    }
}

data class BackendRecommendation(
    val detectorBackend: DeviceType,
    val extractorBackend: DeviceType,
    val rationale: String,
)

data class PipelineTelemetrySnapshot(
    val vulkanInfo: String = "",
    val stages: List<PipelineStageMetric> = emptyList(),
    val totalAvgMs: Float = 0f,
    val estimatedFps: Float = 0f,
    val thermal: ThermalSnapshot = ThermalSnapshot(),
    val recommendation: BackendRecommendation = BackendRecommendation(
        detectorBackend = DeviceType.VULKAN,
        extractorBackend = DeviceType.VULKAN,
        rationale = "Collecting baseline CameraX frames..."
    ),
)

/**
 * Translates raw C++ `NativeVisionBridge.getPipelineStats()` arrays and thermal snapshots
 * into stage breakdowns and an evidence-based Vulkan GPU vs NPU vs CPU SIMD recommendation.
 */
object PipelineBenchmarkAdvisor {

    private const val FLOATS_PER_STAGE = 4
    private const val TARGET_30_FPS_MS = 33.3f
    private const val GPU_DISPATCH_OVERHEAD_THRESHOLD_MS = 1.5f
    private const val INFERENCE_BOTTLENECK_RATIO = 0.45f

    val STAGE_NAMES = listOf(
        "acquire_ahwb",
        "yuv_to_rgba",
        "preprocess_blob",
        "inference",
        "postprocess",
        "agsl_crop",
        "camera_effect_render",
        "total_end_to_end",
    )

    fun parseStats(rawFlat: FloatArray): List<PipelineStageMetric> {
        if (rawFlat.size < NativeVisionBridge.STAGE_COUNT * FLOATS_PER_STAGE) {
            return emptyList()
        }
        val totalIdx = NativeVisionBridge.STAGE_TOTAL_END_TO_END * FLOATS_PER_STAGE
        val totalMs = rawFlat[totalIdx].coerceAtLeast(0f).let { recorded ->
            if (recorded > 0f) recorded else sumSubStages(rawFlat)
        }

        return (0 until NativeVisionBridge.STAGE_COUNT).map { stageId ->
            val base = stageId * FLOATS_PER_STAGE
            val avgCpu = rawFlat[base].coerceAtLeast(0f)
            val p95Cpu = rawFlat[base + 1].coerceAtLeast(0f)
            val avgGpu = rawFlat[base + 2]
            val count = rawFlat[base + 3].toInt().coerceAtLeast(0)
            val share = if (totalMs > 0f && stageId != NativeVisionBridge.STAGE_TOTAL_END_TO_END) {
                (avgCpu / totalMs) * 100f
            } else {
                if (stageId == NativeVisionBridge.STAGE_TOTAL_END_TO_END && totalMs > 0f) 100f else 0f
            }
            PipelineStageMetric(
                stageId = stageId,
                stageName = STAGE_NAMES.getOrElse(stageId) { "stage_$stageId" },
                avgCpuMs = avgCpu,
                p95CpuMs = p95Cpu,
                avgGpuMs = avgGpu,
                sampleCount = count,
                sharePercent = share,
            )
        }
    }

    private fun sumSubStages(rawFlat: FloatArray): Float {
        var sum = 0f
        for (stageId in 0 until NativeVisionBridge.STAGE_TOTAL_END_TO_END) {
            sum += rawFlat[stageId * FLOATS_PER_STAGE].coerceAtLeast(0f)
        }
        return sum
    }

    fun recommend(
        stages: List<PipelineStageMetric>,
        thermal: ThermalSnapshot,
        hasNpuAccelerator: Boolean = true,
    ): BackendRecommendation {
        val totalMs = stages.find { it.stageId == NativeVisionBridge.STAGE_TOTAL_END_TO_END }?.avgCpuMs
            ?: stages.filter { it.stageId != NativeVisionBridge.STAGE_TOTAL_END_TO_END }.sumOf { it.avgCpuMs.toDouble() }.toFloat()
        val inferMs = stages.find { it.stageId == NativeVisionBridge.STAGE_INFERENCE }?.avgCpuMs ?: 0f
        val preprocessMs = stages.find { it.stageId == NativeVisionBridge.STAGE_PREPROCESS_BLOB }?.avgCpuMs ?: 0f
        val inferRatio = if (totalMs > 0f) inferMs / totalMs else 0f

        return when {
            thermal.isThrottling && hasNpuAccelerator -> BackendRecommendation(
                detectorBackend = DeviceType.NPU,
                extractorBackend = DeviceType.NPU,
                rationale = "Thermal pressure (${thermal.statusLabel}, headroom=${thermal.headroomForecast5s}): offload inference to NPU INT8 to cut GPU/SoC heat."
            )
            thermal.isThrottling -> BackendRecommendation(
                detectorBackend = DeviceType.CPU,
                extractorBackend = DeviceType.CPU,
                rationale = "Thermal pressure (${thermal.statusLabel}) without NPU: use CPU SIMD (XNNPACK/NEON FP16) with reduced thread count."
            )
            inferMs > 0f && inferMs < GPU_DISPATCH_OVERHEAD_THRESHOLD_MS -> BackendRecommendation(
                detectorBackend = DeviceType.CPU,
                extractorBackend = DeviceType.VULKAN,
                rationale = "Lightweight detector (${formatMs(
                    inferMs
                )} ms): CPU SIMD (XNNPACK/NEON) avoids Vulkan command submission overhead while GPU keeps color/overlay."
            )
            (totalMs > TARGET_30_FPS_MS || inferRatio >= INFERENCE_BOTTLENECK_RATIO) && hasNpuAccelerator -> BackendRecommendation(
                detectorBackend = DeviceType.NPU,
                extractorBackend = DeviceType.NPU,
                rationale = "Inference dominates (${(inferRatio * 100f).toInt()}%, total=${formatMs(
                    totalMs
                )} ms): move detector/extractor to LiteRT NPU delegate while keeping Vulkan 1.3 YUV->RGBA & effect."
            )
            preprocessMs > inferMs && inferMs > 0f -> BackendRecommendation(
                detectorBackend = DeviceType.VULKAN,
                extractorBackend = DeviceType.VULKAN,
                rationale = "Preprocess (${formatMs(
                    preprocessMs
                )} ms) exceeds inference (${formatMs(
                    inferMs
                )} ms): keep fused Vulkan 1.3 zero-copy AHardwareBuffer pipeline."
            )
            else -> BackendRecommendation(
                detectorBackend = DeviceType.VULKAN,
                extractorBackend = DeviceType.VULKAN,
                rationale = "Pipeline within 30 FPS budget (${formatMs(
                    totalMs
                )} ms): keep Vulkan 1.3 zero-copy GPU path."
            )
        }
    }

    fun buildSnapshot(
        vulkanInfo: String,
        rawFlat: FloatArray,
        thermal: ThermalSnapshot,
        hasNpuAccelerator: Boolean = true,
    ): PipelineTelemetrySnapshot {
        val stages = parseStats(rawFlat)
        val totalMs = stages.find { it.stageId == NativeVisionBridge.STAGE_TOTAL_END_TO_END }?.avgCpuMs ?: 0f
        val fps = if (totalMs > 0f) 1000f / totalMs else 0f
        return PipelineTelemetrySnapshot(
            vulkanInfo = vulkanInfo,
            stages = stages,
            totalAvgMs = totalMs,
            estimatedFps = fps,
            thermal = thermal,
            recommendation = recommend(stages, thermal, hasNpuAccelerator),
        )
    }

    private fun formatMs(value: Float): String = String.format(java.util.Locale.US, "%.2f", value)
}
