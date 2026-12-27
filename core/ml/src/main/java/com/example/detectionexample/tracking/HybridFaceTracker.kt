package com.example.detectionexample.tracking

import android.hardware.HardwareBuffer
import com.example.detectionexample.models.Recognition
import com.example.detectionexample.vulkan.NativeVisionBridge
import java.io.Closeable

/**
 * Hybrid Detect-then-Track coordinator inspired by Apple Vision's VNDetectFaceRectanglesRequest +
 * VNTrackObjectRequest loop and TensorFlow's object_tracking (`kDetectEveryNFrames = 4`).
 *
 * Full SCRFD/LiteRT/NPU detection runs only on cold start, every [detectIntervalFrames], or when
 * the arch-generic C++20 SIMD optical-flow + NCC tracker loses faces / drops confidence.
 */
class HybridFaceTracker(
    private val detectIntervalFrames: Int = DEFAULT_DETECT_INTERVAL_FRAMES
) : Closeable {

    private var nativeHandle: Long = 0L
    private var framesSinceDetection: Int = detectIntervalFrames
    private var lastTrackedCount: Int = 0
    private var lastTitles: List<String> = emptyList()

    private fun ensureHandle(): Long {
        if (nativeHandle == 0L && NativeVisionBridge.isNativeLoaded) {
            nativeHandle = NativeVisionBridge.createCpuTracker()
        }
        return nativeHandle
    }

    fun shouldRunDetection(): Boolean =
        shouldRunDetection(
            framesSinceDetection = framesSinceDetection,
            activeTrackCount = lastTrackedCount,
            detectIntervalFrames = detectIntervalFrames
        )

    fun onDetectionResults(
        rgbaHb: HardwareBuffer,
        detections: List<Recognition>,
        timestampNs: Long
    ) {
        framesSinceDetection = 0
        lastTrackedCount = detections.size
        lastTitles = detections.map { it.title }
        val handle = ensureHandle()
        if (handle != 0L) {
            NativeVisionBridge.setTrackerDetectionsAhwb(handle, rgbaHb, detections, timestampNs)
        }
    }

    /**
     * Attempts to track previously detected faces on [rgbaHb] using the CPU SIMD pyramidal
     * Lucas-Kanade + NCC tracker. Returns null when a fresh detector pass should run.
     */
    fun tryTrack(rgbaHb: HardwareBuffer, timestampNs: Long): List<Recognition>? {
        if (shouldRunDetection()) return null
        val handle = ensureHandle()
        if (handle == 0L) return null

        val tracked = NativeVisionBridge.trackFacesAhwb(handle, rgbaHb, timestampNs)
        if (tracked.isEmpty() || tracked.size < lastTrackedCount) {
            // Trigger immediate re-detection if any tracked face was lost or fell below NCC 0.40
            framesSinceDetection = detectIntervalFrames
            lastTrackedCount = 0
            return null
        }

        framesSinceDetection++
        return tracked.mapIndexed { idx, rec ->
            val preservedTitle = lastTitles.getOrElse(idx) { rec.title }
            rec.copy(title = preservedTitle)
        }
    }

    fun reset() {
        framesSinceDetection = detectIntervalFrames
        lastTrackedCount = 0
        lastTitles = emptyList()
        if (nativeHandle != 0L) {
            NativeVisionBridge.resetCpuTracker(nativeHandle)
        }
    }

    override fun close() {
        if (nativeHandle != 0L) {
            NativeVisionBridge.destroyCpuTracker(nativeHandle)
            nativeHandle = 0L
        }
        lastTrackedCount = 0
        lastTitles = emptyList()
        framesSinceDetection = detectIntervalFrames
    }

    companion object {
        const val DEFAULT_DETECT_INTERVAL_FRAMES = 4

        /**
         * Pure scheduling rule for Detect-then-Track:
         * run full detection when no tracks exist or once [detectIntervalFrames] have elapsed.
         */
        fun shouldRunDetection(
            framesSinceDetection: Int,
            activeTrackCount: Int,
            detectIntervalFrames: Int = DEFAULT_DETECT_INTERVAL_FRAMES
        ): Boolean =
            activeTrackCount <= 0 || framesSinceDetection >= detectIntervalFrames.coerceAtLeast(1)
    }
}
