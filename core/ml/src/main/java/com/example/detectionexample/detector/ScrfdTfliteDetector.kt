package com.example.detectionexample.detector

import android.content.Context
import android.graphics.PointF
import android.graphics.RectF
import com.example.detectionexample.config.DeviceType
import com.example.detectionexample.config.ModelConfig
import com.example.detectionexample.models.Recognition
import com.google.ai.edge.litert.TensorBuffer
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableStateFlow

data class ScrfdOutputTensor(
    val data: FloatArray,
    val rows: Int,
    val cols: Int
)

/**
 * LiteRT face detector powered by SCRFD-500M-KPS (480x640 RGB float32, 5 landmarks).
 * Output tensors are matched by explicit (rows, cols) shape so stride 16 scores [2400, 1]
 * can never collide with stride 32 boxes [600, 4], regardless of onnx2tf permutation.
 */
class ScrfdTfliteDetector(
    context: Context,
    modelPath: String,
    device: DeviceType,
    objectDetectorListener: DetectorListener?
) : TfliteDetectorHelper(
    context,
    modelPath,
    ModelConfig.SCRFD_LABEL_NAME,
    device,
    objectDetectorListener
) {

    override val imageSizeX = INPUT_WIDTH
    override val imageSizeY = INPUT_HEIGHT
    override val normalizeStd = 128.0f
    override val isScrfd = true

    override fun getResult(outputs: List<TensorBuffer>): Flow<List<Recognition>> {
        val scoreThresh = (threshold / 100f).coerceIn(MIN_SCORE_FALLBACK, 0.99f)
        val typed = outputs.mapIndexed { index, buffer ->
            val raw = buffer.readFloat()
            val cols = MODEL_OUTPUT_COLS.getOrElse(index) { 1 }
            ScrfdOutputTensor(data = raw, rows = raw.size / cols, cols = cols)
        }
        val detections = decodeOutputs(
            outputs = typed,
            inputWidth = imageSizeX,
            inputHeight = imageSizeY,
            imgWidth = imageWidth.toFloat(),
            imgHeight = imageHeight.toFloat(),
            scoreThreshold = scoreThresh,
            nmsThreshold = NMS_THRESHOLD
        )
        return MutableStateFlow(detections)
    }

    companion object {
        const val INPUT_WIDTH = 640
        const val INPUT_HEIGHT = 480
        private const val NUM_ANCHORS = 2
        private const val NUM_KEYPOINTS = 5
        private const val MIN_SCORE_FALLBACK = 0.50f
        private const val NMS_THRESHOLD = 0.40f
        private val STRIDES = intArrayOf(8, 16, 32)

        // Exact last-dimension sizes from scrfd500m_480x640_float32.tflite FlatBuffers output order:
        // [2400,1], [9600,10], [600,1], [2400,10], [2400,4], [600,4], [600,10], [9600,4], [9600,1]
        private val MODEL_OUTPUT_COLS = intArrayOf(1, 10, 1, 10, 4, 4, 10, 4, 1)

        fun decodeOutputs(
            outputs: List<ScrfdOutputTensor>,
            inputWidth: Int,
            inputHeight: Int,
            imgWidth: Float,
            imgHeight: Float,
            scoreThreshold: Float = 0.50f,
            nmsThreshold: Float = NMS_THRESHOLD
        ): List<Recognition> {
            if (outputs.size < 9 || inputWidth <= 0 || inputHeight <= 0 || imgWidth <= 0f || imgHeight <= 0f) {
                return emptyList()
            }
            val scaleX = imgWidth / inputWidth.toFloat()
            val scaleY = imgHeight / inputHeight.toFloat()
            val raw = mutableListOf<Recognition>()
            STRIDES.forEach { stride ->
                decodeStride(
                    outputs = outputs,
                    stride = stride,
                    inputWidth = inputWidth,
                    inputHeight = inputHeight,
                    scaleX = scaleX,
                    scaleY = scaleY,
                    scoreThreshold = scoreThreshold,
                    out = raw
                )
            }
            return if (raw.isEmpty()) emptyList() else greedyNms(raw, nmsThreshold)
        }

        private fun decodeStride(
            outputs: List<ScrfdOutputTensor>,
            stride: Int,
            inputWidth: Int,
            inputHeight: Int,
            scaleX: Float,
            scaleY: Float,
            scoreThreshold: Float,
            out: MutableList<Recognition>
        ) {
            val gridW = inputWidth / stride
            val gridH = inputHeight / stride
            if (gridW <= 0 || gridH <= 0) return
            val rows = gridW * gridH * NUM_ANCHORS

            val scores = outputs.firstOrNull { it.rows == rows && it.cols == 1 }?.data ?: return
            val bboxes = outputs.firstOrNull { it.rows == rows && it.cols == 4 }?.data ?: return
            val kps = outputs.firstOrNull { it.rows == rows && it.cols == 10 }?.data
            val fStride = stride.toFloat()

            for (idx in 0 until rows) {
                val score = scores[idx]
                if (score < scoreThreshold) continue
                val cell = idx / NUM_ANCHORS
                val cx = (cell % gridW) * fStride
                val cy = (cell / gridW) * fStride
                val bOff = idx * 4
                val location = RectF(
                    (cx - bboxes[bOff] * fStride) * scaleX,
                    (cy - bboxes[bOff + 1] * fStride) * scaleY,
                    (cx + bboxes[bOff + 2] * fStride) * scaleX,
                    (cy + bboxes[bOff + 3] * fStride) * scaleY
                )
                val landmarks = decodeLandmarks(kps, idx, cx, cy, fStride, scaleX, scaleY)
                out.add(Recognition(id = "", title = "", confidence = score, location = location, landmark = landmarks))
            }
        }

        private fun decodeLandmarks(
            kps: FloatArray?,
            idx: Int,
            cx: Float,
            cy: Float,
            stride: Float,
            scaleX: Float,
            scaleY: Float
        ): List<PointF> {
            if (kps == null) return emptyList()
            val kOff = idx * 10
            return List(NUM_KEYPOINTS) { p ->
                PointF(
                    (cx + kps[kOff + p * 2] * stride) * scaleX,
                    (cy + kps[kOff + p * 2 + 1] * stride) * scaleY
                )
            }
        }

        private fun greedyNms(detections: List<Recognition>, nmsThreshold: Float): List<Recognition> {
            val sorted = detections.sortedByDescending { it.confidence }
            val kept = mutableListOf<Recognition>()
            for (candidate in sorted) {
                if (kept.none { iou(candidate.location, it.location) > nmsThreshold }) {
                    kept.add(candidate)
                }
            }
            return kept
        }

        private fun iou(a: RectF, b: RectF): Float {
            val ix0 = maxOf(a.left, b.left)
            val iy0 = maxOf(a.top, b.top)
            val ix1 = minOf(a.right, b.right)
            val iy1 = minOf(a.bottom, b.bottom)
            if (ix1 <= ix0 || iy1 <= iy0) return 0f
            val inter = (ix1 - ix0) * (iy1 - iy0)
            val areaA = maxOf(0f, a.right - a.left) * maxOf(0f, a.bottom - a.top)
            val areaB = maxOf(0f, b.right - b.left) * maxOf(0f, b.bottom - b.top)
            val union = areaA + areaB - inter
            return if (union > 0f) inter / union else 0f
        }
    }
}
