package com.example.detectionexample.session

import com.example.detectionexample.config.OverlayViewConfig
import kotlinx.coroutines.Job
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34])
class VisionSessionCoordinatorTest {

    @Test
    fun startSession_cancelsPriorTokenAndInvokesCallbackOnce() {
        val coordinator = VisionSessionCoordinator()
        var cancelledCount = 0
        val firstJob = Job()
        val first = coordinator.startSession(VisionSessionMode.LIVE_RECOGNITION, firstJob)
        first.registerOnCancel { cancelledCount++ }

        assertTrue(coordinator.isCurrent(first))
        assertEquals(VisionSessionMode.LIVE_RECOGNITION, coordinator.activeMode.value)

        val second = coordinator.startSession(VisionSessionMode.ENROLLMENT)
        assertTrue(first.isCancelled)
        assertTrue(firstJob.isCancelled)
        assertFalse(coordinator.isCurrent(first))
        assertTrue(coordinator.isCurrent(second))
        assertEquals(VisionSessionMode.ENROLLMENT, coordinator.activeMode.value)
        assertEquals(1, cancelledCount)

        // Calling cancel again is idempotent
        first.cancel()
        assertEquals(1, cancelledCount)

        coordinator.cancelActiveSession()
        assertTrue(second.isCancelled)
        assertEquals(VisionSessionMode.IDLE, coordinator.activeMode.value)
    }

    @Test
    fun attachJob_cancelsImmediatelyWhenTokenAlreadySuperseded() {
        val coordinator = VisionSessionCoordinator()
        val old = coordinator.startSession(VisionSessionMode.AR_FACE_PAINT)
        coordinator.startSession(VisionSessionMode.LIVE_RECOGNITION)

        val staleJob = Job()
        coordinator.attachJob(old, staleJob)
        assertTrue(staleJob.isCancelled)
    }

    @Test
    fun overlayViewConfig_swaps270AndMirrorsDisplayOnly() {
        // 640x480 rotated 270 deg => upright 480x640
        OverlayViewConfig.setFrameConfiguration(width = 640, height = 480, sensorOrientation = 270)

        val unmirrored = OverlayViewConfig.getTransformationMatrix(960f, 1280f, mirrorX = false)
        val pt = floatArrayOf(120f, 160f)
        unmirrored.mapPoints(pt)
        assertEquals(240f, pt[0], 1e-3f)
        assertEquals(320f, pt[1], 1e-3f)

        val mirrored = OverlayViewConfig.getTransformationMatrix(960f, 1280f, mirrorX = true)
        val ptM = floatArrayOf(120f, 160f)
        mirrored.mapPoints(ptM)
        assertEquals(720f, ptM[0], 1e-3f)
        assertEquals(320f, ptM[1], 1e-3f)

        // Zero dimensions return identity instead of Infinity/NaN
        OverlayViewConfig.setFrameConfiguration(width = 0, height = 0, sensorOrientation = 0)
        val safe = OverlayViewConfig.getTransformationMatrix(960f, 1280f, mirrorX = true)
        assertTrue(safe.isIdentity)
    }
}
