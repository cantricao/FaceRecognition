package com.example.detectionexample.detector

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34])
class ScrfdTfliteDecodeTest {

    @Test
    fun decodeOutputs_handlesShuffledOnnx2TfOrderAndScalesBoxAndLandmarks() {
        val w = 640
        val h = 480
        val s8Scores = FloatArray(60 * 80 * 2)
        val s8Boxes = FloatArray(60 * 80 * 2 * 4)
        val s8Kps = FloatArray(60 * 80 * 2 * 10)
        val s16Scores = FloatArray(30 * 40 * 2)
        val s16Boxes = FloatArray(30 * 40 * 2 * 4)
        val s16Kps = FloatArray(30 * 40 * 2 * 10)
        val s32Scores = FloatArray(15 * 20 * 2)
        val s32Boxes = FloatArray(15 * 20 * 2 * 4)
        val s32Kps = FloatArray(15 * 20 * 2 * 10)

        // Place a high-confidence face on stride 16, grid (gx=10, gy=5), anchor 0
        val idx = (5 * 40 + 10) * 2
        s16Scores[idx] = 0.92f
        s16Boxes[idx * 4 + 0] = 2.0f // left = cx - 2*16 = 160 - 32 = 128
        s16Boxes[idx * 4 + 1] = 3.0f // top = cy - 3*16 = 80 - 48 = 32
        s16Boxes[idx * 4 + 2] = 4.0f // right = cx + 4*16 = 160 + 64 = 224
        s16Boxes[idx * 4 + 3] = 5.0f // bottom = cy + 5*16 = 80 + 80 = 160
        for (p in 0 until 5) {
            s16Kps[idx * 10 + p * 2] = p * 0.5f
            s16Kps[idx * 10 + p * 2 + 1] = -0.25f
        }

        // Match exact shuffled order observed in scrfd500m_480x640_float32.tflite FlatBuffers
        val shuffled = listOf(
            ScrfdOutputTensor(s16Scores, 2400, 1),
            ScrfdOutputTensor(s8Kps, 9600, 10),
            ScrfdOutputTensor(s32Scores, 600, 1),
            ScrfdOutputTensor(s16Kps, 2400, 10),
            ScrfdOutputTensor(s16Boxes, 2400, 4),
            ScrfdOutputTensor(s32Boxes, 600, 4),
            ScrfdOutputTensor(s32Kps, 600, 10),
            ScrfdOutputTensor(s8Boxes, 9600, 4),
            ScrfdOutputTensor(s8Scores, 9600, 1)
        )

        val dets = ScrfdTfliteDetector.decodeOutputs(
            outputs = shuffled,
            inputWidth = w,
            inputHeight = h,
            imgWidth = 1280f,
            imgHeight = 960f,
            scoreThreshold = 0.5f
        )

        assertEquals(1, dets.size)
        val face = dets[0]
        assertEquals(0.92f, face.confidence, 1e-4f)
        assertEquals(256f, face.location.left, 1e-3f)
        assertEquals(64f, face.location.top, 1e-3f)
        assertEquals(448f, face.location.right, 1e-3f)
        assertEquals(320f, face.location.bottom, 1e-3f)
        assertEquals(5, face.landmark.size)
        assertEquals(320f, face.landmark[0].x, 1e-3f)
        assertEquals(152f, face.landmark[0].y, 1e-3f)
    }

    @Test
    fun decodeOutputs_emptyWhenBelowThreshold() {
        val zeros = listOf(
            ScrfdOutputTensor(FloatArray(9600), 9600, 1),
            ScrfdOutputTensor(FloatArray(9600 * 4), 9600, 4),
            ScrfdOutputTensor(FloatArray(9600 * 10), 9600, 10),
            ScrfdOutputTensor(FloatArray(2400), 2400, 1),
            ScrfdOutputTensor(FloatArray(2400 * 4), 2400, 4),
            ScrfdOutputTensor(FloatArray(2400 * 10), 2400, 10),
            ScrfdOutputTensor(FloatArray(600), 600, 1),
            ScrfdOutputTensor(FloatArray(600 * 4), 600, 4),
            ScrfdOutputTensor(FloatArray(600 * 10), 600, 10)
        )
        assertTrue(ScrfdTfliteDetector.decodeOutputs(zeros, 640, 480, 640f, 480f).isEmpty())
    }
}
