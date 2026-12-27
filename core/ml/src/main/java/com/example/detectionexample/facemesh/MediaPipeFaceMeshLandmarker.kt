package com.example.detectionexample.facemesh

import android.content.Context
import android.graphics.Bitmap
import android.os.Build
import android.util.Log
import com.example.detectionexample.models.FaceMeshFrame
import com.google.mediapipe.framework.image.BitmapImageBuilder
import com.google.mediapipe.tasks.core.BaseOptions
import com.google.mediapipe.tasks.core.Delegate
import com.google.mediapipe.tasks.vision.core.RunningMode
import com.google.mediapipe.tasks.vision.facelandmarker.FaceLandmarker
import kotlin.math.atan2
import kotlin.math.hypot

/**
 * Wraps MediaPipe Face Landmarker (`com.google.mediapipe:tasks-vision:1.5.0`) to produce 468
 * normalized 3D surface landmarks matching [FaceMeshTopology] for AR UV face painting.
 *
 * Only runs when 3D AR Face Paint mode is active, leaving normal face-recognition latency untouched.
 * Falls back cleanly on API < 28, if `face_landmarker.task` is missing, or on a host JVM.
 */
class MediaPipeFaceMeshLandmarker(
    private val context: Context,
    private val modelAssetName: String = DEFAULT_MODEL_ASSET,
) {
    @Volatile
    private var landmarker: FaceLandmarker? = null

    @Volatile
    private var initAttempted = false

    val isAvailable: Boolean
        get() = landmarker != null

    fun ensureInitialized(): Boolean {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P) return false
        if (landmarker != null) return true
        if (initAttempted) return false
        synchronized(this) {
            if (landmarker != null) return true
            if (initAttempted) return false
            initAttempted = true
            if (!assetExists(modelAssetName)) {
                Log.w(TAG, "Missing asset $modelAssetName; 3D face mesh UV falls back to 2D anchor")
                return false
            }
            landmarker = createWithDelegate(Delegate.GPU) ?: createWithDelegate(Delegate.CPU)
            return landmarker != null
        }
    }

    private fun assetExists(name: String): Boolean = try {
        context.assets.open(name).use { true }
    } catch (_: Throwable) {
        false
    }

    private fun createWithDelegate(delegate: Delegate): FaceLandmarker? = try {
        val baseOptions = BaseOptions.builder()
            .setModelAssetPath(modelAssetName)
            .setDelegate(delegate)
            .build()
        val options = FaceLandmarker.FaceLandmarkerOptions.builder()
            .setBaseOptions(baseOptions)
            .setRunningMode(RunningMode.IMAGE)
            .setNumFaces(1)
            .setMinFaceDetectionConfidence(0.5f)
            .setMinFacePresenceConfidence(0.5f)
            .setMinTrackingConfidence(0.5f)
            .setOutputFacialTransformationMatrixes(false)
            .setOutputFaceBlendshapes(false)
            .build()
        FaceLandmarker.createFromOptions(context, options).also {
            Log.i(TAG, "MediaPipe FaceLandmarker initialized with $delegate delegate")
        }
    } catch (t: Throwable) {
        Log.w(TAG, "FaceLandmarker init failed on $delegate: ${t.message}")
        null
    }

    fun detect(bitmap: Bitmap, timestampNs: Long): FaceMeshFrame? {
        if (bitmap.isRecycled || bitmap.width <= 0 || bitmap.height <= 0) return null
        if (!ensureInitialized()) return null
        val detector = landmarker ?: return null
        return try {
            val softwareBitmap = if (bitmap.config == Bitmap.Config.HARDWARE) {
                bitmap.copy(Bitmap.Config.ARGB_8888, false)
            } else {
                bitmap
            }
            if (softwareBitmap == null) return null
            val mpImage = BitmapImageBuilder(softwareBitmap).build()
            val result = detector.detect(mpImage)
            if (softwareBitmap !== bitmap) {
                softwareBitmap.recycle()
            }
            val faceLandmarks = result.faceLandmarks().firstOrNull() ?: return null
            if (faceLandmarks.size < FaceMeshFrame.LANDMARK_COUNT) return null

            val packed = FloatArray(FaceMeshFrame.LANDMARK_COUNT * 3)
            for (i in 0 until FaceMeshFrame.LANDMARK_COUNT) {
                val lm = faceLandmarks[i]
                packed[i * 3 + 0] = lm.x()
                packed[i * 3 + 1] = lm.y()
                packed[i * 3 + 2] = lm.z()
            }

            // Lightweight head pose estimate from nose tip (1), eyes (33, 263), chin (152), forehead (10).
            val leftEyeX = packed[33 * 3]
            val leftEyeY = packed[33 * 3 + 1]
            val rightEyeX = packed[263 * 3]
            val rightEyeY = packed[263 * 3 + 1]
            val noseX = packed[1 * 3]
            val noseY = packed[1 * 3 + 1]
            val foreheadY = packed[10 * 3 + 1]
            val chinY = packed[152 * 3 + 1]

            val dx = rightEyeX - leftEyeX
            val dy = rightEyeY - leftEyeY
            val eyeDist = hypot(dx, dy).coerceAtLeast(1e-4f)
            val midEyeX = (leftEyeX + rightEyeX) * 0.5f
            val midFaceY = (foreheadY + chinY) * 0.5f
            val faceHeight = (chinY - foreheadY).coerceAtLeast(1e-4f)

            val rollRad = atan2(dy, dx)
            val yawRad = ((noseX - midEyeX) / eyeDist).coerceIn(-1.2f, 1.2f)
            val pitchRad = ((noseY - midFaceY) / faceHeight).coerceIn(-1.0f, 1.0f)

            FaceMeshFrame(
                landmarks468 = packed,
                imageWidth = bitmap.width,
                imageHeight = bitmap.height,
                timestampNs = timestampNs,
                yawRad = yawRad,
                pitchRad = pitchRad,
                rollRad = rollRad,
            )
        } catch (t: Throwable) {
            Log.w(TAG, "FaceLandmarker detect error: ${t.message}")
            null
        }
    }

    fun close() {
        synchronized(this) {
            try {
                landmarker?.close()
            } catch (_: Throwable) {
                // Ignore shutdown errors
            }
            landmarker = null
            initAttempted = false
        }
    }

    companion object {
        private const val TAG = "MediaPipeFaceMesh"
        const val DEFAULT_MODEL_ASSET = "face_landmarker.task"
    }
}
