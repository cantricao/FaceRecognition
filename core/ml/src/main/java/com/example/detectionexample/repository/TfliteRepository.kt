package com.example.detectionexample.repository

import android.content.Context
import android.graphics.Bitmap
import android.hardware.HardwareBuffer
import com.example.detectionexample.config.DeviceType
import com.example.detectionexample.config.ModelConfig
import com.example.detectionexample.detector.DetectorDataSource
import com.example.detectionexample.detector.FaceMLDetector
import com.example.detectionexample.detector.FaceYuNetOpencvDetector
import com.example.detectionexample.detector.MobilenetSSDTfliteDetector
import com.example.detectionexample.detector.NcnnScrfdVulkanDetector
import com.example.detectionexample.detector.ScrfdTfliteDetector
import com.example.detectionexample.detector.TfliteDetectorHelper
import com.example.detectionexample.models.Recognition
import dagger.hilt.android.qualifiers.ApplicationContext
import java.io.Closeable
import javax.inject.Inject
import javax.inject.Singleton

@Singleton
class TfliteRepository @Inject constructor(
    @param:ApplicationContext val context: Context
) : DetectorRepository, Closeable {
    private var device: DeviceType = ModelConfig.DETECTOR_DEFAULT_DEVICE
    private var modelName = ModelConfig.DETECTOR_DEFAULT_MODEL
    private var _detector: DetectorDataSource? = null
    private var objectDetectorListener: TfliteDetectorHelper.DetectorListener? = null

    val currentDevice: DeviceType
        get() = device

    val currentModelName: String
        get() = modelName

    @Synchronized
    fun createModel() {
        _detector?.clearObjectDetector()
        _detector = when (modelName) {
            ModelConfig.SCRFD_TFLITE_MODEL_NAME -> ScrfdTfliteDetector(context, modelName, device, this.objectDetectorListener)
            ModelConfig.MLKIT_CODENAME -> FaceMLDetector(this.objectDetectorListener)
            ModelConfig.OPENCV_CODENAME -> FaceYuNetOpencvDetector(context, this.objectDetectorListener)
            ModelConfig.NCNN_SCRFD_CODENAME -> NcnnScrfdVulkanDetector(
                context = context,
                objectDetectorListener = this.objectDetectorListener,
                useVulkanGpu = device != DeviceType.CPU
            )
            else -> MobilenetSSDTfliteDetector(context, modelName, device, objectDetectorListener)
        }
    }

    fun init(objectDetectorListener: TfliteDetectorHelper.DetectorListener?) {
        this.objectDetectorListener = objectDetectorListener
        createModel()
    }

    @Synchronized
    override fun detectInImage(bitmap: Bitmap) {
        if (objectDetectorListener != null) {
            _detector?.detectInImage(bitmap)
        }
    }

    @Synchronized
    override fun detectInHardwareBuffer(
        hardwareBuffer: HardwareBuffer,
        rotationDegrees: Int,
        mirrorHorizontal: Boolean
    ): Pair<HardwareBuffer?, List<Recognition>>? {
        if (objectDetectorListener == null) return null
        return _detector?.detectInHardwareBuffer(hardwareBuffer, rotationDegrees, mirrorHorizontal)
    }

    override fun setFileModelName(filename: String) {
        modelName = filename
        createModel()
    }

    override fun setModelDevice(name: String) {
        device = when (name) {
            "CPU" -> DeviceType.CPU
            "GPU" -> DeviceType.GPU
            "NPU" -> DeviceType.NPU
            else -> DeviceType.VULKAN
        }
        createModel()
    }

    override fun close() {
        _detector?.clearObjectDetector()
    }
}
