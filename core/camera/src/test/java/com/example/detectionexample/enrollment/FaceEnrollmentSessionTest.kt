package com.example.detectionexample.enrollment

import android.graphics.PointF
import android.graphics.RectF
import com.example.detectionexample.models.Recognition
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import kotlin.math.sqrt

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34])
class FaceEnrollmentSessionTest {

    private fun face(
        left: Float = 200f,
        top: Float = 200f,
        right: Float = 440f,
        bottom: Float = 440f,
        conf: Float = 0.92f,
        landmarks: List<PointF> = listOf(PointF(260f, 290f), PointF(380f, 290f)),
    ): Recognition = Recognition(
        id = "0",
        title = "face",
        confidence = conf,
        location = RectF(left, top, right, bottom),
        landmark = landmarks,
    )

    @Test
    fun evaluateFrameQuality_reportsSpecificAcquiredInfoHints() {
        val w = 640f
        val h = 640f
        assertEquals(FaceAcquiredInfo.NO_FACE, FaceEnrollmentSession.evaluateFrameQuality(emptyList(), w, h))
        assertEquals(FaceAcquiredInfo.MULTIPLE_FACES, FaceEnrollmentSession.evaluateFrameQuality(listOf(face(), face()), w, h))
        assertEquals(FaceAcquiredInfo.LOW_CONFIDENCE, FaceEnrollmentSession.evaluateFrameQuality(listOf(face(conf = 0.4f)), w, h))
        assertEquals(FaceAcquiredInfo.TOO_FAR, FaceEnrollmentSession.evaluateFrameQuality(listOf(face(290f, 290f, 350f, 350f)), w, h))
        assertEquals(FaceAcquiredInfo.TOO_CLOSE, FaceEnrollmentSession.evaluateFrameQuality(listOf(face(40f, 40f, 600f, 600f)), w, h))
        assertEquals(FaceAcquiredInfo.NOT_CENTERED, FaceEnrollmentSession.evaluateFrameQuality(listOf(face(0f, 0f, 200f, 200f)), w, h))
        assertEquals(
            FaceAcquiredInfo.TILT_HEAD,
            FaceEnrollmentSession.evaluateFrameQuality(
                listOf(face(landmarks = listOf(PointF(260f, 260f), PointF(380f, 340f)))),
                w, h
            )
        )
        assertEquals(
            FaceAcquiredInfo.TILT_HEAD,
            FaceEnrollmentSession.evaluateFrameQuality(
                listOf(face()), w, h,
                meshPose = HeadPoseSample(yawRad = 0.5f, pitchRad = 0f, rollRad = 0f)
            )
        )
        assertEquals(FaceAcquiredInfo.TOO_DARK, FaceEnrollmentSession.evaluateFrameQuality(listOf(face()), w, h, luma = 20f))
        assertEquals(FaceAcquiredInfo.TOO_BRIGHT, FaceEnrollmentSession.evaluateFrameQuality(listOf(face()), w, h, luma = 245f))
        assertEquals(FaceAcquiredInfo.BLURRY, FaceEnrollmentSession.evaluateFrameQuality(listOf(face()), w, h, sharpness = 2f))
        assertEquals(
            FaceAcquiredInfo.GOOD,
            FaceEnrollmentSession.evaluateFrameQuality(listOf(face()), w, h, luma = 128f, sharpness = 25f)
        )
    }

    @Test
    fun enrollmentSession_collectsGoodFramesAndProducesNormalizedCentroid() {
        val session = FaceEnrollmentSession(EnrollmentConfig(requiredGoodFrames = 3, enrollTimeoutMs = 30_000L))
        var embedCalls = 0
        session.start("Alice", nowMs = 1_000L)

        // Bad frame does not invoke embeddingProvider
        val bad = session.onFrame(
            faces = listOf(face(conf = 0.2f)),
            frameWidth = 640f,
            frameHeight = 640f,
            nowMs = 1_100L,
            embeddingProvider = { embedCalls++; floatArrayOf(1f, 0f) },
        )
        assertEquals(0, embedCalls)
        assertEquals(FaceAcquiredInfo.LOW_CONFIDENCE, bad.uiState.lastAcquired)
        assertNull(bad.finalizedEmbedding)

        val samples = listOf(
            floatArrayOf(1f, 0f, 0f),
            floatArrayOf(1f, 0.2f, 0f),
            floatArrayOf(1f, 0.1f, 0f),
        )
        var lastOutcome: EnrollmentFrameOutcome? = null
        samples.forEachIndexed { idx, vec ->
            lastOutcome = session.onFrame(
                faces = listOf(face()),
                frameWidth = 640f,
                frameHeight = 640f,
                nowMs = 1_200L + idx * 100L,
                embeddingProvider = { embedCalls++; vec },
            )
        }
        assertEquals(3, embedCalls)
        assertNotNull(lastOutcome?.finalizedEmbedding)
        val completed = lastOutcome!!
        assertEquals(EnrollmentPhase.COMPLETED, completed.uiState.phase)
        assertEquals(1f, completed.uiState.progress, 1e-5f)

        val emb = completed.finalizedEmbedding!!
        val norm = sqrt(emb.fold(0f) { acc, v -> acc + v * v })
        assertEquals(1f, norm, 1e-4f)
        assertTrue(emb[0] > emb[1])
    }

    @Test
    fun enrollmentSession_timesOutAfterConfiguredDuration() {
        val session = FaceEnrollmentSession(EnrollmentConfig(requiredGoodFrames = 5, enrollTimeoutMs = 30_000L))
        session.start("Bob", nowMs = 1_000L)
        val outcome = session.onFrame(
            faces = listOf(face()),
            frameWidth = 640f,
            frameHeight = 640f,
            nowMs = 31_500L,
            embeddingProvider = { floatArrayOf(1f, 0f) },
        )
        assertEquals(EnrollmentPhase.FAILED, outcome.uiState.phase)
        assertEquals(FaceAcquiredInfo.TIMEOUT, outcome.uiState.lastAcquired)
        assertNull(outcome.finalizedEmbedding)
    }

    @Test
    fun recognitionTimeoutTracker_tracksUnmatchedWindowAndResets() {
        val tracker = RecognitionTimeoutTracker(timeoutMs = 3_500L)
        assertFalse(tracker.update(hasFacePresent = true, hasRecognizedMatch = false, nowMs = 0L))
        assertFalse(tracker.update(hasFacePresent = true, hasRecognizedMatch = false, nowMs = 3_499L))
        assertTrue(tracker.update(hasFacePresent = true, hasRecognizedMatch = false, nowMs = 3_500L))
        // Resets once a match arrives
        assertFalse(tracker.update(hasFacePresent = true, hasRecognizedMatch = true, nowMs = 3_600L))
        assertFalse(tracker.update(hasFacePresent = true, hasRecognizedMatch = false, nowMs = 4_000L))
        // Resets when face leaves frame
        assertFalse(tracker.update(hasFacePresent = false, hasRecognizedMatch = false, nowMs = 8_000L))
    }
}
