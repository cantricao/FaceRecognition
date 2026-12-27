package com.example.detectionexample.models

/**
 * 3D canonical face mesh frame produced by MediaPipe Face Landmarker (468 surface vertices).
 *
 * [landmarks468] stores tightly packed `(x, y, z)` normalized coordinates (`468 * 3 = 1404` floats)
 * in upright camera image space (`x, y` in `[0, 1]`, `z` relative depth scaled like `x`).
 */
data class FaceMeshFrame(
    val landmarks468: FloatArray,
    val imageWidth: Int,
    val imageHeight: Int,
    val timestampNs: Long,
    val yawRad: Float = 0f,
    val pitchRad: Float = 0f,
    val rollRad: Float = 0f,
) {
    val isValid: Boolean
        get() = landmarks468.size >= LANDMARK_COUNT * 3

    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is FaceMeshFrame) return false
        return imageWidth == other.imageWidth &&
            imageHeight == other.imageHeight &&
            timestampNs == other.timestampNs &&
            yawRad == other.yawRad &&
            pitchRad == other.pitchRad &&
            rollRad == other.rollRad &&
            landmarks468.contentEquals(other.landmarks468)
    }

    override fun hashCode(): Int {
        var result = landmarks468.contentHashCode()
        result = 31 * result + imageWidth
        result = 31 * result + imageHeight
        result = 31 * result + timestampNs.hashCode()
        result = 31 * result + yawRad.hashCode()
        result = 31 * result + pitchRad.hashCode()
        result = 31 * result + rollRad.hashCode()
        return result
    }

    companion object {
        const val LANDMARK_COUNT = 468
    }
}
