package com.example.detectionexample.repository

import android.graphics.Bitmap
import android.hardware.HardwareBuffer
import com.example.detectionexample.models.Recognition
import javax.inject.Singleton

@Singleton
interface DetectorRepository {

    fun detectInImage(bitmap: Bitmap)

    fun detectInHardwareBuffer(
        hardwareBuffer: HardwareBuffer,
        rotationDegrees: Int,
        mirrorHorizontal: Boolean
    ): Pair<HardwareBuffer?, List<Recognition>>? = null

    fun setFileModelName(filename: String) {
    }

    fun setModelDevice(name: String) {
    }
}
