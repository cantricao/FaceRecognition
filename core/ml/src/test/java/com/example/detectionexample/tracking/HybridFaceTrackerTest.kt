package com.example.detectionexample.tracking

import android.graphics.PointF
import android.graphics.RectF
import com.example.detectionexample.models.Recognition
import com.example.detectionexample.vulkan.NativeVisionBridge
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34])
class HybridFaceTrackerTest {

    @Test
    fun shouldRunDetection_triggersOnEmptyTracksOrInterval() {
        assertTrue(
            HybridFaceTracker.shouldRunDetection(
                framesSinceDetection = 0,
                activeTrackCount = 0,
                detectIntervalFrames = 4
            )
        )
        assertFalse(
            HybridFaceTracker.shouldRunDetection(
                framesSinceDetection = 0,
                activeTrackCount = 2,
                detectIntervalFrames = 4
            )
        )
        assertFalse(
            HybridFaceTracker.shouldRunDetection(
                framesSinceDetection = 3,
                activeTrackCount = 1,
                detectIntervalFrames = 4
            )
        )
        assertTrue(
            HybridFaceTracker.shouldRunDetection(
                framesSinceDetection = 4,
                activeTrackCount = 1,
                detectIntervalFrames = 4
            )
        )
    }

    @Test
    fun packDetectionsForTracker_roundTripsWithUnpackDetections() {
        val sample = listOf(
            Recognition(
                id = "0",
                title = "Alice",
                confidence = 0.94f,
                location = RectF(10f, 20f, 110f, 150f),
                landmark = listOf(PointF(30f, 60f), PointF(80f, 60f))
            )
        )
        val packed = NativeVisionBridge.packDetectionsForTracker(sample)
        assertEquals(NativeVisionBridge.DETECTION_STRIDE, packed.size)
        val unpacked = NativeVisionBridge.unpackDetections(packed, defaultTitle = "Alice")
        assertEquals(1, unpacked.size)
        assertEquals(10f, unpacked[0].location.left, 1e-4f)
        assertEquals(20f, unpacked[0].location.top, 1e-4f)
        assertEquals(110f, unpacked[0].location.right, 1e-4f)
        assertEquals(150f, unpacked[0].location.bottom, 1e-4f)
        assertEquals(0.94f, unpacked[0].confidence, 1e-4f)
        assertEquals(2, unpacked[0].landmark.size)
        assertEquals(30f, unpacked[0].landmark[0].x, 1e-4f)
        assertEquals(60f, unpacked[0].landmark[1].y, 1e-4f)
    }
}
