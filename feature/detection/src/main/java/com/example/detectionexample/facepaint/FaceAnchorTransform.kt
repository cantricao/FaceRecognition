package com.example.detectionexample.facepaint

import android.graphics.Matrix as AndroidMatrix
import android.graphics.PointF
import android.graphics.RectF
import androidx.compose.ui.graphics.Matrix as ComposeMatrix
import com.example.detectionexample.models.TrackedRecognition
import kotlin.math.PI
import kotlin.math.atan2
import kotlin.math.cos
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.sin

/**
 * Maps screen pixels into a canonical 256x256 face-anchored coordinate space (analogous to the
 * UV texture space used by Apple's RealityKit FacePainting sample) so Jetpack Ink strokes follow
 * face translation, scale, and in-plane head roll while keeping brush sizes in comfortable units.
 */
data class FaceAnchorFrame(
    val centerX: Float,
    val centerY: Float,
    val faceSizePx: Float,
    val rollRadians: Float = 0f,
    val isLocked: Boolean = true,
) {
    val scaleFromCanonical: Float
        get() = max(faceSizePx, MIN_FACE_SIZE_PX) / CANONICAL_FACE_SIZE

    fun toFaceToScreenAndroidMatrix(out: AndroidMatrix = AndroidMatrix()): AndroidMatrix {
        out.reset()
        if (!isLocked) return out
        val half = CANONICAL_FACE_SIZE * 0.5f
        val scale = scaleFromCanonical
        val degrees = (rollRadians * 180.0 / PI).toFloat()
        out.postTranslate(-half, -half)
        out.postScale(scale, scale)
        out.postRotate(degrees)
        out.postTranslate(centerX, centerY)
        return out
    }

    fun toScreenToFaceAndroidMatrix(out: AndroidMatrix = AndroidMatrix()): AndroidMatrix {
        val faceToScreen = toFaceToScreenAndroidMatrix()
        if (!faceToScreen.invert(out)) {
            out.reset()
        }
        return out
    }

    fun toFaceToScreenComposeMatrix(): ComposeMatrix {
        val matrix = ComposeMatrix()
        if (!isLocked) return matrix
        val half = CANONICAL_FACE_SIZE * 0.5f
        val scale = scaleFromCanonical
        val c = cos(rollRadians) * scale
        val s = sin(rollRadians) * scale
        // Column-major 4x4 affine transform matching AndroidMatrix above:
        // x' = c*(x-half) - s*(y-half) + centerX
        // y' = s*(x-half) + c*(y-half) + centerY
        matrix.values[0] = c
        matrix.values[1] = s
        matrix.values[4] = -s
        matrix.values[5] = c
        matrix.values[12] = centerX - (c * half - s * half)
        matrix.values[13] = centerY - (s * half + c * half)
        return matrix
    }

    fun toScreenToFaceComposeMatrix(): ComposeMatrix {
        val matrix = ComposeMatrix()
        if (!isLocked) return matrix
        val half = CANONICAL_FACE_SIZE * 0.5f
        val invScale = 1f / scaleFromCanonical
        val c = cos(-rollRadians) * invScale
        val s = sin(-rollRadians) * invScale
        matrix.values[0] = c
        matrix.values[1] = s
        matrix.values[4] = -s
        matrix.values[5] = c
        matrix.values[12] = half - (c * centerX - s * centerY)
        matrix.values[13] = half - (s * centerX + c * centerY)
        return matrix
    }

    companion object {
        const val CANONICAL_FACE_SIZE = 256f
        const val MIN_FACE_SIZE_PX = 24f

        val UNLOCKED = FaceAnchorFrame(
            centerX = 0f,
            centerY = 0f,
            faceSizePx = CANONICAL_FACE_SIZE,
            rollRadians = 0f,
            isLocked = false,
        )

        /**
         * Derives a [FaceAnchorFrame] from a tracked face box and optional eye landmarks after
         * mapping source image coordinates through [frameToCanvasMatrix].
         */
        fun fromTrackedFace(
            face: TrackedRecognition?,
            frameToCanvasMatrix: AndroidMatrix,
        ): FaceAnchorFrame {
            if (face == null) return UNLOCKED

            val mappedRect = RectF(face.location)
            frameToCanvasMatrix.mapRect(mappedRect)
            if (mappedRect.width() < MIN_FACE_SIZE_PX || mappedRect.height() < MIN_FACE_SIZE_PX) {
                return UNLOCKED
            }

            val rollRad = estimateRollRadians(face.landmark, frameToCanvasMatrix)
            val faceSize = max(mappedRect.width(), mappedRect.height())
            return FaceAnchorFrame(
                centerX = mappedRect.centerX(),
                centerY = mappedRect.centerY(),
                faceSizePx = faceSize,
                rollRadians = rollRad,
                isLocked = true,
            )
        }

        internal fun estimateRollRadians(
            landmarks: List<PointF>,
            frameToCanvasMatrix: AndroidMatrix,
        ): Float {
            if (landmarks.size < 2) return 0f
            val pts = floatArrayOf(
                landmarks[0].x, landmarks[0].y,
                landmarks[1].x, landmarks[1].y,
            )
            frameToCanvasMatrix.mapPoints(pts)
            val p0x = pts[0]
            val p0y = pts[1]
            val p1x = pts[2]
            val p1y = pts[3]
            val dist = hypot(p1x - p0x, p1y - p0y)
            if (dist < 6f) return 0f

            // Always order left-to-right so flipped eye ordering never rotates strokes upside down.
            val dx = if (p1x >= p0x) p1x - p0x else p0x - p1x
            val dy = if (p1x >= p0x) p1y - p0y else p0y - p1y
            return atan2(dy, dx).coerceIn(-MAX_ROLL_RAD, MAX_ROLL_RAD)
        }

        private const val MAX_ROLL_RAD = (PI / 3.0).toFloat()
    }
}
