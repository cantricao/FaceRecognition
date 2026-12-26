package com.example.detectionexample.config

enum class DeviceType {
    CPU,
    GPU,
    VULKAN,
    NPU
}

object ModelConfig {
    const val SCRFD_LABEL_NAME = "face.txt"
    const val SCRFD_TFLITE_MODEL_NAME = "scrfd500m_480x640_float32.tflite"
    const val YUNET_MODEL_NAME = "face_detection_yunet_2026may.onnx"
    const val OPENCV_CODENAME = "CascadeClassifier"
    const val MLKIT_CODENAME = "face_mlkit"
    const val NCNN_SCRFD_CODENAME = "ncnn_scrfd_vulkan"
    const val NCNN_SCRFD_PARAM = "scrfd_2.5g_kps-opt2.param"
    const val NCNN_SCRFD_BIN = "scrfd_2.5g_kps-opt2.bin"

    const val COCO_LABEL_PATH = "coco.txt"
    const val MOBILE_FACENET_MODEL_NAME = "mobile_face_net.tflite"

    val EXTRACTOR_DEFAULT_DEVICE = DeviceType.VULKAN
    const val EXTRACTOR_DEFAULT_MODEL = MOBILE_FACENET_MODEL_NAME

    val DETECTOR_DEFAULT_DEVICE = DeviceType.VULKAN
    const val DETECTOR_DEFAULT_MODEL = SCRFD_TFLITE_MODEL_NAME
}
