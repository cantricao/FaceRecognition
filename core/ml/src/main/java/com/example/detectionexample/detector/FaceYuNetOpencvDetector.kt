package com.example.detectionexample.detector

import android.content.Context
import android.graphics.Bitmap
import android.graphics.PointF
import android.graphics.RectF
import android.hardware.HardwareBuffer
import android.os.Build
import android.os.SystemClock
import android.util.Log
import com.example.detectionexample.models.Recognition
import com.example.detectionexample.vulkan.NativeVisionBridge
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableStateFlow
import org.opencv.android.OpenCVLoader
import org.opencv.android.Utils
import org.opencv.core.Mat
import org.opencv.core.Size
import org.opencv.dnn.Dnn
import org.opencv.imgproc.Imgproc
import org.opencv.objdetect.FaceDetectorYN
import java.io.File
import java.io.FileOutputStream
import java.io.IOException

class FaceYuNetOpencvDetector(
    val context: Context,
    private val objectDetectorListener: TfliteDetectorHelper.DetectorListener?
) : DetectorDataSource {

    private var imageDetector: FaceDetectorYN? = null
    private val imageSize = Size(320.0, 320.0)
    private var nativeAhwbHandle: Long = 0L

    private val result: Mat = Mat()
    private var inputImage = Mat()
    private val listOfPoints = mutableListOf<PointF>()

    init {
        val yunet = getPath(
            com.example.detectionexample.config.ModelConfig.YUNET_MODEL_NAME,
            context
        ).orEmpty()
        if (yunet.isNotEmpty()) {
            nativeAhwbHandle = NativeVisionBridge.createOpenCvDetector(yunet, 0.7f)
            if (nativeAhwbHandle == 0L) {
                try {
                    imageDetector = FaceDetectorYN.create(
                        yunet, "", imageSize,
                        0.9f, 0.3f, 5000,
                        Dnn.DNN_BACKEND_OPENCV, Dnn.DNN_TARGET_OPENCL
                    )
                } catch (e: UnsatisfiedLinkError) {
                    Log.w(TAG, "OpenCV Java fallback unavailable: ${e.message}")
                }
            }
            Log.d(TAG, "Loaded YuNet 2026may model (nativeAhwb=${nativeAhwbHandle != 0L})")
        }
    }

    companion object {
        const val TAG = "YNetFace"
        init {
            try {
                if (!OpenCVLoader.initLocal()) {
                    Log.e("OpenCV", "Unable to load OpenCV!")
                } else {
                    Log.d("OpenCV", "OpenCV loaded Successfully!")
                }
            } catch (e: UnsatisfiedLinkError) {
                Log.w("OpenCV", "OpenCV native libs unavailable on host JVM: ${e.message}")
            }
        }
    }

    override fun detectInHardwareBuffer(
        hardwareBuffer: HardwareBuffer,
        rotationDegrees: Int,
        mirrorHorizontal: Boolean
    ): Pair<HardwareBuffer?, List<Recognition>>? {
        if (nativeAhwbHandle == 0L) return null
        val uprightHb = NativeVisionBridge.convertCameraAhwbToRgba(
            hardwareBuffer,
            rotationDegrees,
            mirrorHorizontal
        ) ?: return null
        val startMs = SystemClock.uptimeMillis()
        val packed = NativeVisionBridge.detectOpenCvAhwb(nativeAhwbHandle, uprightHb)
        val elapsedMs = SystemClock.uptimeMillis() - startMs
        val detections = NativeVisionBridge.unpackDetections(packed, defaultTitle = "Face")
        objectDetectorListener?.onResults(
            MutableStateFlow(detections),
            elapsedMs,
            uprightHb.height,
            uprightHb.width
        )
        return uprightHb to detections
    }

    override fun detectInImage(image: Bitmap) {
        if (nativeAhwbHandle != 0L && Build.VERSION.SDK_INT >= Build.VERSION_CODES.S &&
            image.config == Bitmap.Config.HARDWARE
        ) {
            val startMs = SystemClock.uptimeMillis()
            val detections = image.hardwareBuffer.use { hb ->
                NativeVisionBridge.unpackDetections(
                    NativeVisionBridge.detectOpenCvAhwb(nativeAhwbHandle, hb),
                    defaultTitle = "Face"
                )
            }
            val elapsedMs = SystemClock.uptimeMillis() - startMs
            objectDetectorListener?.onResults(
                MutableStateFlow(detections),
                elapsedMs,
                image.height,
                image.width
            )
            return
        }

        val detector = imageDetector ?: run {
            objectDetectorListener?.onResults(MutableStateFlow(emptyList()), 0L, image.height, image.width)
            return
        }
        var inferenceTime = SystemClock.uptimeMillis()
        val softwareBitmap = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O &&
            image.config == Bitmap.Config.HARDWARE
        ) {
            image.copy(Bitmap.Config.ARGB_8888, false)
        } else {
            image
        }
        try {
            Utils.bitmapToMat(softwareBitmap, inputImage)
            Imgproc.resize(inputImage, inputImage, imageSize)
            Imgproc.cvtColor(inputImage, inputImage, Imgproc.COLOR_BGRA2RGB)
            detector.detect(inputImage, result)
        } finally {
            if (softwareBitmap !== image) {
                softwareBitmap.recycle()
            }
        }
        listOfPoints.clear()
        inferenceTime = SystemClock.uptimeMillis() - inferenceTime

        objectDetectorListener?.onResults(
            getResult(image.height, image.width),
            inferenceTime,
            image.height,
            image.width
        )
    }

    override fun clearObjectDetector() {
        val handle = nativeAhwbHandle
        nativeAhwbHandle = 0L
        NativeVisionBridge.destroyOpenCvDetector(handle)
    }

    // Upload file to storage and return a path.
    private fun getPath(file: String, context: Context): String? {
        val outFile = File(context.filesDir, file)
        // Avoid redundant file copy if model is already extracted to internal storage
        if (outFile.exists() && outFile.length() > 0) {
            return outFile.absolutePath
        }
        val assetManager = context.assets
        try {
            assetManager.open(file).use { inputStream ->
                FileOutputStream(outFile).use { outputStream ->
                    inputStream.copyTo(outputStream)
                }
            }
            return outFile.absolutePath
        } catch (ex: IOException) {
            Log.e(TAG, "Failed to copy asset file $file to storage: ${ex.message}", ex)
        }
        return ""
    }

    private fun getResult(imageHeight: Int, imageWidth: Int): Flow<List<Recognition>> {
        listOfPoints.clear()

        return MutableStateFlow(
            (0 until result.rows()).map {
            for (i in 4..12 step 2) {
                listOfPoints.add(
                    PointF(
                        (result.get(it, i)[0] * imageWidth / imageSize.width).toFloat(),
                        (result.get(it, i + 1)[0] * imageHeight / imageSize.height).toFloat()
                    )
                )
            }
            Recognition(
                "$it",
                "",
                (result.get(it, 14)[0]).toFloat(),
                RectF(
                    (result.get(it, 0)[0] * imageWidth / imageSize.width).toFloat(),
                    (result.get(it, 1)[0] * imageHeight / imageSize.height).toFloat(),
                    ((result.get(it, 0)[0] + result.get(it, 2)[0]) * imageWidth / imageSize.width).toFloat(),
                    ((result.get(it, 1)[0] + result.get(it, 3)[0]) * imageHeight / imageSize.height).toFloat()
                ),
                listOfPoints
            )
        }
        )
    }
}
