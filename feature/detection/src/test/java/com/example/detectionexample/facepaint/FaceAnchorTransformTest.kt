package com.example.detectionexample.facepaint

import android.graphics.Matrix
import android.graphics.PointF
import android.graphics.RectF
import com.example.detectionexample.models.TrackedRecognition
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import kotlin.math.PI

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34])
class FaceAnchorTransformTest {

    @Test
    fun `unlocked when face is null or too small`() {
        val identity = Matrix()
        assertFalse(FaceAnchorFrame.fromTrackedFace(null, identity).isLocked)

        val tiny = TrackedRecognition(
            location = RectF(10f, 10f, 20f, 20f),
            detectionConfidence = 0.9f,
            color = 0xFF00FF00.toInt(),
            title = "Tiny",
        )
        assertFalse(FaceAnchorFrame.fromTrackedFace(tiny, identity).isLocked)
    }

    @Test
    fun `screen to face and back round-trips with translation scale and roll`() {
        val face = TrackedRecognition(
            location = RectF(100f, 200f, 356f, 456f),
            detectionConfidence = 0.98f,
            color = 0xFF00E5A5.toInt(),
            title = "Alice",
            landmark = listOf(
                PointF(160f, 290f),
                PointF(296f, 320f),
            ),
        )
        val frameToCanvas = Matrix().apply { setScale(2f, 2f) }
        val anchor = FaceAnchorFrame.fromTrackedFace(face, frameToCanvas)

        assertTrue(anchor.isLocked)
        assertEquals(456f, anchor.centerX, 0.01f)
        assertEquals(656f, anchor.centerY, 0.01f)
        assertEquals(512f, anchor.faceSizePx, 0.01f)
        assertTrue(anchor.rollRadians > 0.1f && anchor.rollRadians < (PI / 4).toFloat())

        val f2s = anchor.toFaceToScreenAndroidMatrix()
        val s2f = anchor.toScreenToFaceAndroidMatrix()
        val pt = floatArrayOf(500f, 610f)
        val mapped = pt.copyOf()
        s2f.mapPoints(mapped)
        f2s.mapPoints(mapped)
        assertEquals(pt[0], mapped[0], 0.05f)
        assertEquals(pt[1], mapped[1], 0.05f)

        val composeF2s = anchor.toFaceToScreenComposeMatrix()
        val composeS2f = anchor.toScreenToFaceComposeMatrix()
        val facePt = composeS2f.map(androidx.compose.ui.geometry.Offset(500f, 610f))
        val backPt = composeF2s.map(facePt)
        assertEquals(500f, backPt.x, 0.05f)
        assertEquals(610f, backPt.y, 0.05f)
    }

    @Test
    fun `flipped eye landmark ordering does not invert orientation`() {
        val frameToCanvas = Matrix()
        val rollLR = FaceAnchorFrame.estimateRollRadians(
            listOf(PointF(100f, 100f), PointF(200f, 120f)),
            frameToCanvas,
        )
        val rollRL = FaceAnchorFrame.estimateRollRadians(
            listOf(PointF(200f, 120f), PointF(100f, 100f)),
            frameToCanvas,
        )
        assertEquals(rollLR, rollRL, 0.0001f)
    }
}
