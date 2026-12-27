package com.example.detectionexample.enrollment

import android.graphics.Bitmap
import android.graphics.Color
import android.graphics.RectF
import com.example.detectionexample.models.Recognition
import kotlin.math.abs
import kotlin.math.atan2
import kotlin.math.sqrt

/**
 * Per-frame enrollment quality feedback modelled after Android's biometric `AcquiredInfo`.
 */
enum class FaceAcquiredInfo(val userHint: String) {
    GOOD("Giữ yên khuôn mặt..."),
    NO_FACE("Đưa khuôn mặt vào khung hình"),
    MULTIPLE_FACES("Chỉ để 1 khuôn mặt trong khung hình"),
    LOW_CONFIDENCE("Đưa mặt rõ hơn vào camera"),
    TOO_FAR("Lại gần camera hơn"),
    TOO_CLOSE("Lùi xa camera một chút"),
    NOT_CENTERED("Đưa khuôn mặt vào giữa khung hình"),
    TILT_HEAD("Nhìn thẳng và giữ đầu thẳng"),
    TOO_DARK("Ánh sáng hơi tối — di chuyển nơi sáng hơn"),
    TOO_BRIGHT("Ánh sáng quá chói"),
    BLURRY("Ảnh hơi mờ — giữ máy chắc hơn"),
    TIMEOUT("Hết thời gian đăng ký — thử lại"),
}

enum class EnrollmentPhase {
    IDLE,
    CAPTURING,
    COMPLETED,
    FAILED,
    CANCELLED,
}

data class HeadPoseSample(
    val yawRad: Float,
    val pitchRad: Float,
    val rollRad: Float,
)

data class EnrollmentConfig(
    val requiredGoodFrames: Int = DEFAULT_REQUIRED_FRAMES,
    val enrollTimeoutMs: Long = DEFAULT_ENROLL_TIMEOUT_MS,
    val matchTimeoutMs: Long = DEFAULT_MATCH_TIMEOUT_MS,
    val minFaceRatio: Float = 0.18f,
    val maxFaceRatio: Float = 0.78f,
    val maxCenterOffset: Float = 0.28f,
    val minConfidence: Float = 0.65f,
    val maxRollDegrees: Float = 18f,
    val maxYawRad: Float = 0.38f,
    val maxPitchRad: Float = 0.32f,
    val maxMeshRollRad: Float = 0.32f,
    val minLuma: Float = 45f,
    val maxLuma: Float = 225f,
    val minSharpness: Float = 8f,
) {
    companion object {
        const val DEFAULT_REQUIRED_FRAMES = 5
        const val DEFAULT_ENROLL_TIMEOUT_MS = 30_000L
        const val DEFAULT_MATCH_TIMEOUT_MS = 3_500L
    }
}

data class FaceEnrollmentUiState(
    val phase: EnrollmentPhase = EnrollmentPhase.IDLE,
    val targetName: String = "",
    val acceptedSamples: Int = 0,
    val requiredSamples: Int = EnrollmentConfig.DEFAULT_REQUIRED_FRAMES,
    val lastAcquired: FaceAcquiredInfo = FaceAcquiredInfo.NO_FACE,
    val elapsedMs: Long = 0L,
    val timeoutMs: Long = EnrollmentConfig.DEFAULT_ENROLL_TIMEOUT_MS,
    val message: String = "",
) {
    val progress: Float
        get() = if (requiredSamples <= 0) 0f else (acceptedSamples.toFloat() / requiredSamples).coerceIn(0f, 1f)

    val isActive: Boolean
        get() = phase == EnrollmentPhase.CAPTURING
}

data class EnrollmentFrameOutcome(
    val uiState: FaceEnrollmentUiState,
    val finalizedEmbedding: FloatArray? = null,
    val acceptedFaceRect: RectF? = null,
)

/**
 * Tracks live recognition match timeout (`3.5s` default) without blocking frame throughput.
 */
class RecognitionTimeoutTracker(
    private val timeoutMs: Long = EnrollmentConfig.DEFAULT_MATCH_TIMEOUT_MS,
) {
    private var unmatchedSinceMs: Long? = null

    fun update(hasFacePresent: Boolean, hasRecognizedMatch: Boolean, nowMs: Long): Boolean {
        if (!hasFacePresent || hasRecognizedMatch) {
            unmatchedSinceMs = null
            return false
        }
        val start = unmatchedSinceMs ?: run {
            unmatchedSinceMs = nowMs
            return false
        }
        return (nowMs - start) >= timeoutMs
    }

    fun reset() {
        unmatchedSinceMs = null
    }
}

/**
 * Multi-frame face enrollment state machine with per-frame quality/pose gating, explicit timeout,
 * decoupled algorithm sample count vs. UI progress, and L2-normalized centroid embedding output.
 */
class FaceEnrollmentSession(
    private val config: EnrollmentConfig = EnrollmentConfig(),
) {
    private val lock = Any()
    private val collectedEmbeddings = mutableListOf<FloatArray>()
    private var startedAtMs: Long = 0L
    private var state: FaceEnrollmentUiState = FaceEnrollmentUiState(
        requiredSamples = config.requiredGoodFrames,
        timeoutMs = config.enrollTimeoutMs,
    )

    val currentState: FaceEnrollmentUiState
        get() = synchronized(lock) { state }

    fun start(
        personName: String,
        nowMs: Long,
        requiredFrames: Int = config.requiredGoodFrames,
    ): FaceEnrollmentUiState = synchronized(lock) {
        collectedEmbeddings.clear()
        startedAtMs = nowMs
        state = FaceEnrollmentUiState(
            phase = EnrollmentPhase.CAPTURING,
            targetName = personName.trim(),
            acceptedSamples = 0,
            requiredSamples = requiredFrames.coerceAtLeast(1),
            lastAcquired = FaceAcquiredInfo.NO_FACE,
            elapsedMs = 0L,
            timeoutMs = config.enrollTimeoutMs,
            message = FaceAcquiredInfo.NO_FACE.userHint,
        )
        state
    }

    fun cancel(): FaceEnrollmentUiState = synchronized(lock) {
        collectedEmbeddings.clear()
        state = state.copy(
            phase = EnrollmentPhase.CANCELLED,
            message = "Đã hủy đăng ký",
        )
        state
    }

    fun onFrame(
        faces: List<Recognition>,
        frameWidth: Float,
        frameHeight: Float,
        nowMs: Long,
        embeddingProvider: (Recognition) -> FloatArray?,
        meshPose: HeadPoseSample? = null,
        luma: Float? = null,
        sharpness: Float? = null,
    ): EnrollmentFrameOutcome {
        val required: Int
        val elapsed: Long
        synchronized(lock) {
            if (state.phase != EnrollmentPhase.CAPTURING) {
                return EnrollmentFrameOutcome(state)
            }
            required = state.requiredSamples
            elapsed = (nowMs - startedAtMs).coerceAtLeast(0L)
            if (elapsed >= config.enrollTimeoutMs) {
                collectedEmbeddings.clear()
                state = state.copy(
                    phase = EnrollmentPhase.FAILED,
                    lastAcquired = FaceAcquiredInfo.TIMEOUT,
                    elapsedMs = elapsed,
                    message = FaceAcquiredInfo.TIMEOUT.userHint,
                )
                return EnrollmentFrameOutcome(state)
            }
        }

        val acquired = evaluateFrameQuality(
            faces = faces,
            frameWidth = frameWidth,
            frameHeight = frameHeight,
            meshPose = meshPose,
            luma = luma,
            sharpness = sharpness,
            config = config,
        )
        if (acquired != FaceAcquiredInfo.GOOD) {
            val updated = synchronized(lock) {
                if (state.phase != EnrollmentPhase.CAPTURING) return EnrollmentFrameOutcome(state)
                state = state.copy(
                    lastAcquired = acquired,
                    elapsedMs = elapsed,
                    message = acquired.userHint,
                )
                state
            }
            return EnrollmentFrameOutcome(updated)
        }

        val face = faces.first()
        val emb = embeddingProvider(face)
        if (emb == null || emb.isEmpty()) {
            val updated = synchronized(lock) {
                if (state.phase != EnrollmentPhase.CAPTURING) return EnrollmentFrameOutcome(state)
                state = state.copy(
                    lastAcquired = FaceAcquiredInfo.LOW_CONFIDENCE,
                    elapsedMs = elapsed,
                    message = FaceAcquiredInfo.LOW_CONFIDENCE.userHint,
                )
                state
            }
            return EnrollmentFrameOutcome(updated)
        }

        synchronized(lock) {
            if (state.phase != EnrollmentPhase.CAPTURING) return EnrollmentFrameOutcome(state)
            collectedEmbeddings.add(emb.copyOf())
            val count = collectedEmbeddings.size
            if (count >= required) {
                val centroid = averageAndNormalizeEmbeddings(collectedEmbeddings)
                collectedEmbeddings.clear()
                state = state.copy(
                    phase = EnrollmentPhase.COMPLETED,
                    acceptedSamples = count,
                    lastAcquired = FaceAcquiredInfo.GOOD,
                    elapsedMs = elapsed,
                    message = "Đã đăng ký thành công ($count/$required)",
                )
                return EnrollmentFrameOutcome(
                    uiState = state,
                    finalizedEmbedding = centroid,
                    acceptedFaceRect = RectF(face.location),
                )
            }
            state = state.copy(
                acceptedSamples = count,
                lastAcquired = FaceAcquiredInfo.GOOD,
                elapsedMs = elapsed,
                message = "Đang lấy mẫu $count/$required — giữ yên khuôn mặt",
            )
            return EnrollmentFrameOutcome(
                uiState = state,
                acceptedFaceRect = RectF(face.location),
            )
        }
    }

    companion object {
        fun evaluateFrameQuality(
            faces: List<Recognition>,
            frameWidth: Float,
            frameHeight: Float,
            meshPose: HeadPoseSample? = null,
            luma: Float? = null,
            sharpness: Float? = null,
            config: EnrollmentConfig = EnrollmentConfig(),
        ): FaceAcquiredInfo {
            if (frameWidth <= 0f || frameHeight <= 0f || faces.isEmpty()) {
                return FaceAcquiredInfo.NO_FACE
            }
            if (faces.size > 1) {
                return FaceAcquiredInfo.MULTIPLE_FACES
            }
            val face = faces[0]
            val rawConf = face.confidence
            val conf01 = if (rawConf > 1f) rawConf / 100f else rawConf
            if (conf01 < config.minConfidence) {
                return FaceAcquiredInfo.LOW_CONFIDENCE
            }

            val loc = face.location
            val ratioW = loc.width() / frameWidth
            val ratioH = loc.height() / frameHeight
            val faceRatio = maxOf(ratioW, ratioH)
            if (faceRatio < config.minFaceRatio) {
                return FaceAcquiredInfo.TOO_FAR
            }
            if (faceRatio > config.maxFaceRatio) {
                return FaceAcquiredInfo.TOO_CLOSE
            }

            val offsetX = abs(loc.centerX() / frameWidth - 0.5f)
            val offsetY = abs(loc.centerY() / frameHeight - 0.5f)
            if (offsetX > config.maxCenterOffset || offsetY > config.maxCenterOffset) {
                return FaceAcquiredInfo.NOT_CENTERED
            }

            if (meshPose != null) {
                if (abs(meshPose.yawRad) > config.maxYawRad ||
                    abs(meshPose.pitchRad) > config.maxPitchRad ||
                    abs(meshPose.rollRad) > config.maxMeshRollRad
                ) {
                    return FaceAcquiredInfo.TILT_HEAD
                }
            } else if (face.landmark.size >= 2) {
                val leftEye = face.landmark[0]
                val rightEye = face.landmark[1]
                val dx = rightEye.x - leftEye.x
                val dy = rightEye.y - leftEye.y
                val absDeg = abs(Math.toDegrees(atan2(dy.toDouble(), dx.toDouble()))).toFloat()
                val rollDeg = if (absDeg > 90f) 180f - absDeg else absDeg
                if (rollDeg > config.maxRollDegrees) {
                    return FaceAcquiredInfo.TILT_HEAD
                }
            }

            if (luma != null) {
                if (luma < config.minLuma) return FaceAcquiredInfo.TOO_DARK
                if (luma > config.maxLuma) return FaceAcquiredInfo.TOO_BRIGHT
            }
            if (sharpness != null && sharpness < config.minSharpness) {
                return FaceAcquiredInfo.BLURRY
            }

            return FaceAcquiredInfo.GOOD
        }

        fun averageAndNormalizeEmbeddings(samples: List<FloatArray>): FloatArray {
            require(samples.isNotEmpty()) { "samples must not be empty" }
            val dim = samples[0].size
            require(dim > 0) { "embedding dimension must be positive" }
            val acc = FloatArray(dim)
            var validCount = 0
            for (vec in samples) {
                if (vec.size != dim) continue
                for (i in 0 until dim) {
                    acc[i] += vec[i]
                }
                validCount++
            }
            require(validCount > 0) { "no embeddings matched expected dimension $dim" }
            var normSq = 0.0
            for (i in 0 until dim) {
                val avg = acc[i] / validCount
                acc[i] = avg
                normSq += (avg * avg).toDouble()
            }
            val norm = sqrt(normSq).toFloat()
            if (norm > 1e-8f) {
                for (i in 0 until dim) {
                    acc[i] /= norm
                }
            }
            return acc
        }

        /**
         * Samples brightness (0..255) and simple gradient sharpness on a software bitmap crop.
         * Returns null for `HARDWARE` bitmaps to avoid readback stalls inside the camera loop.
         */
        fun computeFrameLumaAndSharpness(bitmap: Bitmap, rect: RectF): Pair<Float, Float>? {
            if (bitmap.isRecycled || bitmap.config == Bitmap.Config.HARDWARE) return null
            val w = bitmap.width
            val h = bitmap.height
            if (w < 4 || h < 4) return null
            val left = rect.left.toInt().coerceIn(0, w - 2)
            val top = rect.top.toInt().coerceIn(0, h - 2)
            val right = rect.right.toInt().coerceIn(left + 2, w)
            val bottom = rect.bottom.toInt().coerceIn(top + 2, h)
            val stepX = ((right - left) / 24).coerceAtLeast(1)
            val stepY = ((bottom - top) / 24).coerceAtLeast(1)

            var lumaSum = 0.0
            var gradSum = 0.0
            var count = 0
            var y = top
            while (y + stepY < bottom) {
                var x = left
                while (x + stepX < right) {
                    val p = bitmap.getPixel(x, y)
                    val px = bitmap.getPixel(x + stepX, y)
                    val py = bitmap.getPixel(x, y + stepY)
                    val l0 = 0.299f * Color.red(p) + 0.587f * Color.green(p) + 0.114f * Color.blue(p)
                    val lx = 0.299f * Color.red(px) + 0.587f * Color.green(px) + 0.114f * Color.blue(px)
                    val ly = 0.299f * Color.red(py) + 0.587f * Color.green(py) + 0.114f * Color.blue(py)
                    lumaSum += l0
                    gradSum += (abs(lx - l0) + abs(ly - l0))
                    count++
                    x += stepX
                }
                y += stepY
            }
            if (count == 0) return null
            return (lumaSum / count).toFloat() to (gradSum / count).toFloat()
        }
    }
}
