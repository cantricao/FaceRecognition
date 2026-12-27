package com.example.detectionexample.viewmodels

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.ColorSpace
import android.graphics.Matrix
import android.os.Build
import android.os.SystemClock
import android.util.Log
import androidx.camera.core.ImageAnalysis
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.example.detectionexample.config.ModelConfig
import com.example.detectionexample.config.OverlayViewConfig
import com.example.detectionexample.core.common.util.traceSection
import com.example.detectionexample.detector.TfliteDetectorHelper
import com.example.detectionexample.enrollment.EnrollmentConfig
import com.example.detectionexample.enrollment.EnrollmentPhase
import com.example.detectionexample.enrollment.FaceEnrollmentSession
import com.example.detectionexample.enrollment.FaceEnrollmentUiState
import com.example.detectionexample.enrollment.HeadPoseSample
import com.example.detectionexample.enrollment.RecognitionTimeoutTracker
import com.example.detectionexample.facemesh.MediaPipeFaceMeshLandmarker
import com.example.detectionexample.gpu.AgslFaceCropper
import com.example.detectionexample.models.FaceMeshFrame
import com.example.detectionexample.models.Person
import com.example.detectionexample.models.Recognition
import com.example.detectionexample.models.TrackedRecognition
import com.example.detectionexample.repository.ExtractorRepository
import com.example.detectionexample.repository.RecognizedPersonRepository
import com.example.detectionexample.repository.TfliteRepository
import com.example.detectionexample.repository.TrackedObjectRepository
import com.example.detectionexample.session.VisionSessionCoordinator
import com.example.detectionexample.session.VisionSessionMode
import com.example.detectionexample.telemetry.PipelineBenchmarkAdvisor
import com.example.detectionexample.telemetry.PipelineTelemetrySnapshot
import com.example.detectionexample.telemetry.ThermalMonitor
import com.example.detectionexample.tracking.HybridFaceTracker
import com.example.detectionexample.vulkan.NativeVisionBridge
import dagger.hilt.android.lifecycle.HiltViewModel
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.util.UUID
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import javax.inject.Inject

@HiltViewModel
class AnalysisViewModel @Inject constructor(
    private val trackedObjectRepository: TrackedObjectRepository,
    private val recognizedPersonRepository: RecognizedPersonRepository,
    private val extractorRepository: ExtractorRepository,
    private val tfliteRepository: TfliteRepository
) : ViewModel() {

    private val _trackedObjects: MutableStateFlow<List<TrackedRecognition>> =
        MutableStateFlow(emptyList())
    val trackedObserver: StateFlow<List<TrackedRecognition>> = _trackedObjects

    private val _faceMeshState = MutableStateFlow<FaceMeshFrame?>(null)
    val faceMeshState: StateFlow<FaceMeshFrame?> = _faceMeshState.asStateFlow()

    private val _telemetryState = MutableStateFlow(PipelineTelemetrySnapshot())
    val telemetryState: StateFlow<PipelineTelemetrySnapshot> = _telemetryState.asStateFlow()
    private val profiledFrameCount = AtomicLong(0L)
    private val hybridFaceTracker = HybridFaceTracker()

    val sessionCoordinator = VisionSessionCoordinator()
    private val enrollmentSession = FaceEnrollmentSession()
    private val matchTimeoutTracker = RecognitionTimeoutTracker()

    private val _enrollmentState = MutableStateFlow(FaceEnrollmentUiState())
    val enrollmentState: StateFlow<FaceEnrollmentUiState> = _enrollmentState.asStateFlow()

    private val _matchTimedOut = MutableStateFlow(false)
    val matchTimedOut: StateFlow<Boolean> = _matchTimedOut.asStateFlow()

    @Volatile
    private var activeObserveJob: Job? = null

    @Volatile
    private var activeFaceMeshJob: Job? = null

    @Volatile
    private var displayMirrorX: Boolean = false

    @Volatile
    private var lastIsFrontCamera: Boolean? = null

    @Volatile
    private var faceMeshLandmarker: MediaPipeFaceMeshLandmarker? = null

    @Volatile
    private var isFaceMeshEnabled: Boolean = false

    @Volatile
    private var faceMeshMirrorX: Boolean = false

    private val isFaceMeshDetecting = AtomicBoolean(false)

    private var modelFilename = ModelConfig.DETECTOR_DEFAULT_MODEL

    var isProcessingFrame by mutableStateOf(true)

    lateinit var processingBitmap: Bitmap
        private set

    // Software double-buffers retained only as fallback when Vulkan AHardwareBuffer is unavailable
    private var frontBitmap: Bitmap? = null
    private var backBitmap: Bitmap? = null
    private var bufferCanvas: Canvas? = null
    private val isAnalyzing = AtomicBoolean(false)
    private var processingMatrix = Matrix()

    @Volatile
    private var lastFrameWidth: Float = 1f

    @Volatile
    private var lastFrameHeight: Float = 1f

    var threshold by mutableStateOf(1F)

    private var detectedTime by mutableStateOf(0L)
    private var statedTime = System.currentTimeMillis()
    var needUpdateTrackerImageSourceInfo by mutableStateOf(true)

    /**
     * Updates display-only horizontal mirroring when camera lens changes.
     * Algorithm frames always remain un-mirrored; only preview overlays and raycasters mirror.
     */
    fun onCameraLensChanged(isFrontCamera: Boolean) {
        val previous = lastIsFrontCamera
        lastIsFrontCamera = isFrontCamera
        displayMirrorX = isFrontCamera
        faceMeshMirrorX = isFrontCamera
        if (previous != null && previous != isFrontCamera) {
            cancelActiveOperations()
            hybridFaceTracker.reset()
            matchTimeoutTracker.reset()
            _matchTimedOut.value = false
            needUpdateTrackerImageSourceInfo = true
            if (_enrollmentState.value.isActive) {
                _enrollmentState.value = enrollmentSession.cancel()
            }
            _trackedObjects.value = emptyList()
            _faceMeshState.value = null
            NativeVisionBridge.clearFaceMesh()
            NativeVisionBridge.updateOverlayBoxes(emptyList(), lastFrameWidth, lastFrameHeight, mirrorX = isFrontCamera)
            sessionCoordinator.startSession(VisionSessionMode.LIVE_RECOGNITION)
        } else if (sessionCoordinator.activeMode.value == VisionSessionMode.IDLE) {
            sessionCoordinator.startSession(VisionSessionMode.LIVE_RECOGNITION)
        }
    }

    fun startMultiFrameEnrollment(
        name: String,
        requiredFrames: Int = EnrollmentConfig.DEFAULT_REQUIRED_FRAMES,
    ) {
        val trimmed = name.trim()
        if (trimmed.isEmpty()) return
        cancelActiveOperations()
        hybridFaceTracker.reset()
        matchTimeoutTracker.reset()
        _matchTimedOut.value = false
        sessionCoordinator.startSession(VisionSessionMode.ENROLLMENT)
        _enrollmentState.value = enrollmentSession.start(
            personName = trimmed,
            nowMs = SystemClock.elapsedRealtime(),
            requiredFrames = requiredFrames,
        )
    }

    fun cancelEnrollment() {
        if (!_enrollmentState.value.isActive) {
            _enrollmentState.value = FaceEnrollmentUiState()
            return
        }
        cancelActiveOperations()
        _enrollmentState.value = enrollmentSession.cancel()
        sessionCoordinator.startSession(VisionSessionMode.LIVE_RECOGNITION)
    }

    fun dismissEnrollmentStatus() {
        if (!_enrollmentState.value.isActive) {
            _enrollmentState.value = FaceEnrollmentUiState()
        }
    }

    private fun cancelActiveOperations() {
        activeObserveJob?.cancel()
        activeObserveJob = null
        activeFaceMeshJob?.cancel()
        activeFaceMeshJob = null
    }

    /**
     * Enables or disables 468-vertex 3D MediaPipe Face Landmarker inference on camera frames.
     * Kept disabled unless AR Face Paint 3D mode is active so normal recognition incurs zero cost.
     */
    fun setFaceMeshEnabled(context: Context, enabled: Boolean, mirrorX: Boolean = false) {
        isFaceMeshEnabled = enabled
        faceMeshMirrorX = mirrorX
        displayMirrorX = mirrorX
        if (enabled) {
            if (faceMeshLandmarker == null) {
                faceMeshLandmarker = MediaPipeFaceMeshLandmarker(context.applicationContext)
            }
            if (!_enrollmentState.value.isActive) {
                sessionCoordinator.startSession(VisionSessionMode.AR_FACE_PAINT)
            }
        } else {
            activeFaceMeshJob?.cancel()
            activeFaceMeshJob = null
            _faceMeshState.value = null
            NativeVisionBridge.clearFaceMesh()
            if (sessionCoordinator.activeMode.value == VisionSessionMode.AR_FACE_PAINT) {
                sessionCoordinator.startSession(VisionSessionMode.LIVE_RECOGNITION)
            }
        }
    }

    private fun maybeRunFaceMesh(timestampNs: Long) {
        if (!isFaceMeshEnabled || !::processingBitmap.isInitialized || processingBitmap.isRecycled) {
            return
        }
        val landmarker = faceMeshLandmarker ?: return
        if (!isFaceMeshDetecting.compareAndSet(false, true)) return
        val frameBitmap = processingBitmap
        // Detach from the Vulkan ring-buffer AHardwareBuffer before Analyzer returns so newer
        // camera frames cannot overwrite the buffer while Dispatchers.Default runs MediaPipe.
        val inputBitmap = try {
            val targetConfig = if (frameBitmap.config == Bitmap.Config.HARDWARE) {
                Bitmap.Config.ARGB_8888
            } else {
                frameBitmap.config ?: Bitmap.Config.ARGB_8888
            }
            frameBitmap.copy(targetConfig, false)
        } catch (_: Throwable) {
            null
        }
        if (inputBitmap == null) {
            isFaceMeshDetecting.set(false)
            return
        }
        val mirrorX = faceMeshMirrorX
        val sessionGen = sessionCoordinator.activeGeneration
        activeFaceMeshJob = viewModelScope.launch(Dispatchers.Default) {
            try {
                val mesh = traceSection("CameraX:MediaPipeFaceMesh468") {
                    landmarker.detect(inputBitmap, timestampNs)
                }
                if (!isFaceMeshEnabled || !sessionCoordinator.isCurrentGeneration(sessionGen)) {
                    return@launch
                }
                _faceMeshState.value = mesh
                if (mesh != null) {
                    NativeVisionBridge.updateFaceMesh(
                        xyz468 = mesh.landmarks468,
                        active = true,
                        mirrorX = mirrorX,
                        imageWidth = mesh.imageWidth,
                        imageHeight = mesh.imageHeight,
                    )
                } else {
                    NativeVisionBridge.clearFaceMesh()
                }
            } finally {
                if (!inputBitmap.isRecycled) {
                    inputBitmap.recycle()
                }
                isFaceMeshDetecting.set(false)
            }
        }
    }

    fun observeTrackedObject(
        timestamp: Long,
        isRecognizedFace: Boolean,
        result: Flow<List<Recognition>>
    ) {
        val startGen = sessionCoordinator.activeGeneration
        activeObserveJob?.cancel()
        activeObserveJob = viewModelScope.launch(Dispatchers.Default) {
            if (enrollmentSession.currentState.isActive &&
                ::processingBitmap.isInitialized && !processingBitmap.isRecycled
            ) {
                val faces = result.first()
                if (!sessionCoordinator.isCurrentGeneration(startGen)) return@launch
                val mesh = _faceMeshState.value
                val pose = mesh?.let { HeadPoseSample(it.yawRad, it.pitchRad, it.rollRad) }
                val qualityMetrics = faces.firstOrNull()?.let {
                    FaceEnrollmentSession.computeFrameLumaAndSharpness(processingBitmap, it.location)
                }
                val outcome = enrollmentSession.onFrame(
                    faces = faces,
                    frameWidth = lastFrameWidth,
                    frameHeight = lastFrameHeight,
                    nowMs = SystemClock.elapsedRealtime(),
                    embeddingProvider = { face ->
                        runCatching { extractEmbeddingViaAgsl(face) }.getOrNull()
                    },
                    meshPose = pose,
                    luma = qualityMetrics?.first,
                    sharpness = qualityMetrics?.second,
                )
                if (!sessionCoordinator.isCurrentGeneration(startGen)) return@launch
                _enrollmentState.value = outcome.uiState
                val finalizedEmb = outcome.finalizedEmbedding
                if (finalizedEmb != null && outcome.uiState.phase == EnrollmentPhase.COMPLETED) {
                    val thumbRect = outcome.acceptedFaceRect ?: faces.first().location
                    val thumbnail = AgslFaceCropper.cropToBitmap(
                        srcBitmap = processingBitmap,
                        cropRect = thumbRect,
                        outWidth = 112,
                        outHeight = 112,
                        rotate90 = false,
                    )
                    val person = Person(
                        id = UUID.randomUUID().toString(),
                        timeStamp = System.currentTimeMillis(),
                        name = outcome.uiState.targetName,
                        embeddings = finalizedEmb,
                        face = thumbnail,
                    )
                    recognizedPersonRepository.savePerson(person)
                    sessionCoordinator.startSession(VisionSessionMode.LIVE_RECOGNITION)
                } else if (outcome.uiState.phase == EnrollmentPhase.FAILED) {
                    sessionCoordinator.startSession(VisionSessionMode.LIVE_RECOGNITION)
                }
                trackedObjectRepository.trackResults(MutableStateFlow(faces))
            } else if (isRecognizedFace && ::processingBitmap.isInitialized && !processingBitmap.isRecycled) {
                val resultWithRegister = traceSection("FaceRecognition:Pipeline") {
                    result.map { recognitions ->
                        coroutineScope {
                            recognitions.map { recognize ->
                                async {
                                    val emb = traceSection("FaceRecognition:AgslCropAndExtract") {
                                        extractEmbeddingViaAgsl(recognize)
                                    }
                                    val match = traceSection("FaceRecognition:AppSearchCosine") {
                                        recognizedPersonRepository.findNearestCosineViaAppSearch(
                                            emb = emb,
                                            threshold = threshold.coerceIn(0f, 2f)
                                        )
                                    }
                                    recognize.apply {
                                        match?.item?.name?.let { title = it }
                                        match?.distance?.let { confidence = it }
                                    }
                                }
                            }.awaitAll()
                        }
                    }
                }
                if (!sessionCoordinator.isCurrentGeneration(startGen)) return@launch
                trackedObjectRepository.trackResults(resultWithRegister)
            } else {
                trackedObjectRepository.trackResults(result)
            }
            if (!sessionCoordinator.isCurrentGeneration(startGen)) return@launch
            val trackedResult = trackedObjectRepository.trackedObjects.first()
            val hasMatch = trackedResult.any { it.title.isNotBlank() && it.title != "face" }
            _matchTimedOut.value = if (enrollmentSession.currentState.isActive) {
                false
            } else {
                matchTimeoutTracker.update(
                    hasFacePresent = trackedResult.isNotEmpty(),
                    hasRecognizedMatch = hasMatch,
                    nowMs = SystemClock.elapsedRealtime(),
                )
            }
            // Push display-mirrored boxes to Vulkan CameraEffect SSBO while domain objects stay un-mirrored
            NativeVisionBridge.updateOverlayBoxes(
                trackedResult,
                lastFrameWidth,
                lastFrameHeight,
                mirrorX = displayMirrorX
            )
            withContext(Dispatchers.Main.immediate) {
                if (!sessionCoordinator.isCurrentGeneration(startGen)) return@withContext
                _trackedObjects.value = trackedResult
                detectedTime = System.currentTimeMillis() - statedTime
                statedTime = System.currentTimeMillis()
            }
            Log.d(
                TAG,
                "Processing ${_trackedObjects.value.size} results from ${timestamp.toString(3)} in $detectedTime ms"
            )
        }
    }

    private fun extractEmbeddingViaAgsl(recognize: Recognition): FloatArray {
        val cropStartNs = System.nanoTime()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            val cropHb = AgslFaceCropper.cropToHardwareBuffer(
                srcBitmap = processingBitmap,
                cropRect = recognize.location,
                outWidth = 112,
                outHeight = 112,
                rotate90 = false
            )
            if (cropHb != null) {
                NativeVisionBridge.recordStageTiming(
                    NativeVisionBridge.STAGE_AGSL_CROP,
                    (System.nanoTime() - cropStartNs) * 1e-6f
                )
                try {
                    val zeroCopyEmb = extractorRepository.extractFromHardwareBuffer(cropHb)
                    if (zeroCopyEmb != null) {
                        return zeroCopyEmb
                    }
                } finally {
                    cropHb.close()
                }
            }
        }
        val faceBitmap = AgslFaceCropper.cropToBitmap(
            srcBitmap = processingBitmap,
            cropRect = recognize.location,
            outWidth = 112,
            outHeight = 112,
            rotate90 = false
        )
        NativeVisionBridge.recordStageTiming(
            NativeVisionBridge.STAGE_AGSL_CROP,
            (System.nanoTime() - cropStartNs) * 1e-6f
        )
        return try {
            extractorRepository.extractImage(faceBitmap)
        } finally {
            if (!faceBitmap.isRecycled && faceBitmap.config != Bitmap.Config.HARDWARE) {
                faceBitmap.recycle()
            }
        }
    }

    private fun maybeRefreshTelemetry() {
        val frame = profiledFrameCount.incrementAndGet()
        if (frame == 1L || frame % TELEMETRY_SAMPLE_INTERVAL_FRAMES == 0L) {
            val thermal = ThermalMonitor.sample(extractorRepository.context)
            _telemetryState.value = PipelineBenchmarkAdvisor.buildSnapshot(
                vulkanInfo = NativeVisionBridge.getVulkanInfo(),
                rawFlat = NativeVisionBridge.getPipelineStats(),
                thermal = thermal,
                hasNpuAccelerator = Build.VERSION.SDK_INT >= Build.VERSION_CODES.S
            )
        }
    }

    fun setModelName(filename: String) {
        modelFilename = filename
        cancelActiveOperations()
        hybridFaceTracker.reset()
        matchTimeoutTracker.reset()
        _matchTimedOut.value = false
        val token = sessionCoordinator.startSession(VisionSessionMode.LIVE_RECOGNITION)
        viewModelScope.launch(Dispatchers.Default) {
            if (!sessionCoordinator.isCurrent(token)) return@launch
            tfliteRepository.setFileModelName(filename)
            recognizedPersonRepository.clear()
        }
    }

    fun setModelDevice(name: String) {
        cancelActiveOperations()
        hybridFaceTracker.reset()
        matchTimeoutTracker.reset()
        _matchTimedOut.value = false
        val token = sessionCoordinator.startSession(VisionSessionMode.LIVE_RECOGNITION)
        viewModelScope.launch(Dispatchers.Default) {
            if (!sessionCoordinator.isCurrent(token)) return@launch
            tfliteRepository.setModelDevice(name)
        }
    }

    override fun onCleared() {
        sessionCoordinator.cancelActiveSession()
        cancelActiveOperations()
        isFaceMeshEnabled = false
        faceMeshLandmarker?.close()
        faceMeshLandmarker = null
        NativeVisionBridge.clearFaceMesh()
        hybridFaceTracker.close()
        if (::processingBitmap.isInitialized && !processingBitmap.isRecycled &&
            processingBitmap.config != Bitmap.Config.HARDWARE
        ) {
            processingBitmap.recycle()
        }
        frontBitmap?.recycle()
        backBitmap?.recycle()
        extractorRepository.close()
    }

    private val objectDetectorListener = object : TfliteDetectorHelper.DetectorListener {
        override fun onError(error: String) {
            viewModelScope.launch {
                _trackedObjects.value = listOf()
                NativeVisionBridge.updateOverlayBoxes(
                    emptyList(),
                    lastFrameWidth,
                    lastFrameHeight,
                    mirrorX = displayMirrorX
                )
            }
        }

        override fun onResults(
            results: Flow<List<Recognition>>,
            inferenceTime: Long,
            imageHeight: Int,
            imageWidth: Int
        ) {
            if (imageWidth > 0 && imageHeight > 0) {
                lastFrameWidth = imageWidth.toFloat()
                lastFrameHeight = imageHeight.toFloat()
            }
            observeTrackedObject(
                System.currentTimeMillis(),
                false,
                results
            )
        }
    }

    init {
        viewModelScope.launch(Dispatchers.Default) {
            tfliteRepository.init(objectDetectorListener)
        }
    }

    var analyzer = ImageAnalysis.Analyzer { imageProxy ->
        if (!isProcessingFrame) {
            imageProxy.close()
            return@Analyzer
        }

        if (!isAnalyzing.compareAndSet(false, true)) {
            imageProxy.close()
            return@Analyzer
        }

        val frameStartNs = System.nanoTime()
        val rotationDegrees = imageProxy.imageInfo.rotationDegrees
        val isRotated = rotationDegrees == 90 || rotationDegrees == 270
        val targetWidth = if (isRotated) imageProxy.height else imageProxy.width
        val targetHeight = if (isRotated) imageProxy.width else imageProxy.height

        if (needUpdateTrackerImageSourceInfo) {
            OverlayViewConfig.setFrameConfiguration(
                imageProxy.width,
                imageProxy.height,
                rotationDegrees
            )
            needUpdateTrackerImageSourceInfo = false
        }
        lastFrameWidth = targetWidth.toFloat()
        lastFrameHeight = targetHeight.toFloat()

        // Preferred path: Zero-copy AHardwareBuffer -> Vulkan 1.3 compute -> LiteRT 2.5 / OpenCV 5.1 / NCNN C++
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P && NativeVisionBridge.isVulkanReady()) {
            val acqStartNs = System.nanoTime()
            val hwBuffer = try {
                imageProxy.image?.hardwareBuffer
            } catch (_: Throwable) {
                null
            }
            NativeVisionBridge.recordStageTiming(
                NativeVisionBridge.STAGE_ACQUIRE_AHWB,
                (System.nanoTime() - acqStartNs) * 1e-6f
            )
            if (hwBuffer != null) {
                // Fast Detect-then-Track path: run arch-generic C++20 SIMD optical flow between detector frames
                if (!enrollmentSession.currentState.isActive && !hybridFaceTracker.shouldRunDetection()) {
                    val uprightTrackHb = NativeVisionBridge.convertCameraAhwbToRgba(
                        hwBuffer,
                        rotationDegrees,
                        false
                    )
                    if (uprightTrackHb != null) {
                        val tracked = traceSection("CameraX:CpuSimdOpticalFlowTrack") {
                            hybridFaceTracker.tryTrack(uprightTrackHb, frameStartNs)
                        }
                        if (tracked != null) {
                            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                                val colorSpace = ColorSpace.get(ColorSpace.Named.SRGB)
                                Bitmap.wrapHardwareBuffer(uprightTrackHb, colorSpace)?.let { wrapped ->
                                    processingBitmap = wrapped
                                }
                            }
                            maybeRunFaceMesh(frameStartNs)
                            lastFrameWidth = uprightTrackHb.width.toFloat()
                            lastFrameHeight = uprightTrackHb.height.toFloat()
                            observeTrackedObject(
                                timestamp = System.currentTimeMillis(),
                                isRecognizedFace = false,
                                result = MutableStateFlow(tracked)
                            )
                            hwBuffer.close()
                            imageProxy.close()
                            NativeVisionBridge.recordStageTiming(
                                NativeVisionBridge.STAGE_TOTAL_END_TO_END,
                                (System.nanoTime() - frameStartNs) * 1e-6f
                            )
                            maybeRefreshTelemetry()
                            isAnalyzing.set(false)
                            return@Analyzer
                        } else {
                            uprightTrackHb.close()
                        }
                    }
                }

                val detectionResult = try {
                    traceSection("CameraX:VulkanZeroCopyAhwb") {
                        tfliteRepository.detectInHardwareBuffer(
                            hardwareBuffer = hwBuffer,
                            rotationDegrees = rotationDegrees,
                            mirrorHorizontal = false
                        )
                    }
                } finally {
                    hwBuffer.close()
                    imageProxy.close()
                }
                if (detectionResult != null) {
                    val uprightHb = detectionResult.first
                    if (uprightHb != null) {
                        hybridFaceTracker.onDetectionResults(
                            uprightHb,
                            detectionResult.second,
                            frameStartNs
                        )
                        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                            val colorSpace = ColorSpace.get(ColorSpace.Named.SRGB)
                            Bitmap.wrapHardwareBuffer(uprightHb, colorSpace)?.let { wrapped ->
                                processingBitmap = wrapped
                            }
                        }
                        maybeRunFaceMesh(frameStartNs)
                    }
                    NativeVisionBridge.recordStageTiming(
                        NativeVisionBridge.STAGE_TOTAL_END_TO_END,
                        (System.nanoTime() - frameStartNs) * 1e-6f
                    )
                    maybeRefreshTelemetry()
                    isAnalyzing.set(false)
                    return@Analyzer
                }
            }
        }

        // Software fallback path for emulators / API < 28 / non-Vulkan backends
        if (backBitmap == null || backBitmap?.width != targetWidth || backBitmap?.height != targetHeight) {
            frontBitmap?.recycle()
            backBitmap?.recycle()
            frontBitmap = Bitmap.createBitmap(targetWidth, targetHeight, Bitmap.Config.ARGB_8888)
            backBitmap = Bitmap.createBitmap(targetWidth, targetHeight, Bitmap.Config.ARGB_8888)
            bufferCanvas = Canvas(backBitmap!!)
        }

        traceSection("CameraX:BitmapConversion") {
            val srcBitmap = imageProxy.toBitmap()
            processingMatrix.reset()
            if (rotationDegrees != 0) {
                processingMatrix.postRotate(rotationDegrees.toFloat())
                when (rotationDegrees) {
                    90 -> processingMatrix.postTranslate(targetWidth.toFloat(), 0f)
                    180 -> processingMatrix.postTranslate(targetWidth.toFloat(), targetHeight.toFloat())
                    270 -> processingMatrix.postTranslate(0f, targetHeight.toFloat())
                }
            }
            bufferCanvas?.drawBitmap(srcBitmap, processingMatrix, null)
            srcBitmap.recycle()
        }

        imageProxy.close()

        val currentBack = backBitmap!!
        backBitmap = frontBitmap
        frontBitmap = currentBack
        bufferCanvas?.setBitmap(backBitmap)
        processingBitmap = currentBack
        maybeRunFaceMesh(frameStartNs)

        viewModelScope.launch(Dispatchers.Default) {
            try {
                traceSection("CameraX:DetectInImage") {
                    tfliteRepository.detectInImage(currentBack)
                }
            } finally {
                isAnalyzing.set(false)
            }
        }
    }

    companion object {
        private const val TAG = "View Model"
        private const val TELEMETRY_SAMPLE_INTERVAL_FRAMES = 30L
    }
}
