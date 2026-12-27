package com.example.detectionexample.cameraeffect

import androidx.camera.core.CameraEffect
import androidx.compose.runtime.State
import com.example.detectionexample.models.TrackedRecognition

/**
 * Vulkan compute tone-mapping & face overlay CameraEffect for Preview and VideoCapture.
 */
class VulkanSurfaceEffect(
    trackedObjectsState: State<List<TrackedRecognition>>,
    targets: Int = PREVIEW or VIDEO_CAPTURE,
    private val processor: VulkanSurfaceProcessor = VulkanSurfaceProcessor(trackedObjectsState)
) : CameraEffect(
    targets,
    processor.getVulkanExecutor(),
    processor,
    {}
) {
    var mirrorOverlayX: Boolean
        get() = processor.mirrorOverlayX
        set(value) {
            processor.mirrorOverlayX = value
        }

    fun release() {
        processor.release()
    }
}
