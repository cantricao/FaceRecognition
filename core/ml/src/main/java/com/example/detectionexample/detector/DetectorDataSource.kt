package com.example.detectionexample.detector

import android.graphics.Bitmap
import android.hardware.HardwareBuffer
import com.example.detectionexample.models.Recognition

interface DetectorDataSource {
    fun detectInImage(image: Bitmap)

    /**
     * Zero-copy AHardwareBuffer detection path.
     * Returns pair of (uprightRGBAHardwareBuffer, detections) or null if native path is unavailable.
     */
    fun detectInHardwareBuffer(
        hardwareBuffer: HardwareBuffer,
        rotationDegrees: Int,
        mirrorHorizontal: Boolean
    ): Pair<HardwareBuffer?, List<Recognition>>? = null

    fun clearObjectDetector()
}
