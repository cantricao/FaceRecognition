package com.example.detectionexample.gpu

import android.graphics.Bitmap
import android.graphics.RectF
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34])
class AgslFaceCropperTest {

    @Test
    fun clampRect_clampsOutOfBoundsAndSubPixelRects() {
        val clamped = AgslFaceCropper.clampRect(RectF(-20f, -10f, -19.5f, 500f), 200f, 100f)
        assertEquals(0f, clamped.left, 1e-4f)
        assertEquals(0f, clamped.top, 1e-4f)
        assertTrue(clamped.width() >= 1f)
        assertEquals(100f, clamped.bottom, 1e-4f)
    }

    @Test
    fun cropToBitmap_returnsRequestedDimensionsForValidAndDegenerateRects() {
        val src = Bitmap.createBitmap(240, 180, Bitmap.Config.ARGB_8888)
        val cropped = AgslFaceCropper.cropToBitmap(src, RectF(20f, 15f, 140f, 135f), outWidth = 112, outHeight = 112)
        assertEquals(112, cropped.width)
        assertEquals(112, cropped.height)

        val degenerate = AgslFaceCropper.cropToBitmap(src, RectF(500f, 500f, 500f, 500f), outWidth = 0, outHeight = 0)
        assertEquals(1, degenerate.width)
        assertEquals(1, degenerate.height)

        val rotated = AgslFaceCropper.cropToBitmap(
            src,
            RectF(10f, 10f, 90f, 90f),
            outWidth = 64,
            outHeight = 64,
            rotate90 = true
        )
        assertEquals(64, rotated.width)
        assertEquals(64, rotated.height)

        src.recycle()
    }
}
