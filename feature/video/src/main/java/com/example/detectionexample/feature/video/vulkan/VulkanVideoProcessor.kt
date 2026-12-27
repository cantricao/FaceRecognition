package com.example.detectionexample.feature.video.vulkan

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.ImageFormat
import android.hardware.HardwareBuffer
import android.media.ImageReader
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.os.Process
import android.util.Log
import android.view.Surface
import androidx.media3.common.Player
import androidx.media3.common.Tracks
import androidx.media3.common.VideoSize
import androidx.media3.common.util.UnstableApi
import androidx.media3.exoplayer.ExoPlayer
import com.example.detectionexample.config.ModelConfig
import com.example.detectionexample.litert.LiteRtEnvironment
import com.example.detectionexample.litert.NpuModelSelector
import com.example.detectionexample.vulkan.NativeVisionBridge
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import java.io.Closeable

data class VulkanVideoStatus(
    val vulkanReady: Boolean = false,
    val detectorLoaded: Boolean = false,
    val detectedFaceCount: Int = 0,
    val videoWidth: Int = 0,
    val videoHeight: Int = 0,
    val rotationDegrees: Int = 0,
    val framesProcessed: Long = 0L,
    val delegationSummary: String = "unloaded",
)

/**
 * Pure Kotlin helpers for Media3 -> Vulkan AHardwareBuffer coordinate transforms and cadence.
 */
object VulkanVideoConfig {
    const val DEFAULT_MAX_IMAGES = 4
    const val DEFAULT_DETECT_EVERY_N_FRAMES = 3
    const val DEFAULT_SCORE_THRESHOLD = 0.5f

    /**
     * Normalizes an arbitrary degree angle to one of `{0, 90, 180, 270}`.
     */
    fun normalizeRotationDegrees(rotationDegrees: Int): Int {
        val mod = ((rotationDegrees % 360) + 360) % 360
        return when {
            mod < 45 || mod >= 315 -> 0
            mod < 135 -> 90
            mod < 225 -> 180
            else -> 270
        }
    }

    /**
     * Writes the column-major 4x4 inverse UV matrix mapping upright destination UV `[0, 1]`
     * back to unrotated source MediaCodec buffer UV, matching `camera_yuv_to_rgba.comp`.
     */
    fun computeVideoTransformMatrix(rotationDegrees: Int, out16: FloatArray) {
        require(out16.size >= 16) { "out16 must hold at least 16 floats" }
        out16.fill(0f, 0, 16)
        when (normalizeRotationDegrees(rotationDegrees)) {
            90 -> {
                // srcUv = (u', v') = (v, 1 - u)
                out16[1] = -1f
                out16[4] = 1f
                out16[10] = 1f
                out16[13] = 1f
                out16[15] = 1f
            }
            180 -> {
                // srcUv = (1 - u, 1 - v)
                out16[0] = -1f
                out16[5] = -1f
                out16[10] = 1f
                out16[12] = 1f
                out16[13] = 1f
                out16[15] = 1f
            }
            270 -> {
                // srcUv = (1 - v, u)
                out16[1] = 1f
                out16[4] = -1f
                out16[10] = 1f
                out16[12] = 1f
                out16[15] = 1f
            }
            else -> {
                out16[0] = 1f
                out16[5] = 1f
                out16[10] = 1f
                out16[15] = 1f
            }
        }
    }

    fun shouldRunDetection(frameIndex: Long, detectEveryNFrames: Int): Boolean {
        if (frameIndex < 0L) return false
        val interval = detectEveryNFrames.coerceAtLeast(1)
        return frameIndex % interval == 0L
    }

    fun resolveVideoAspectRatio(
        width: Int,
        height: Int,
        rotationDegrees: Int,
        pixelWidthHeightRatio: Float = 1f,
    ): Float {
        if (width <= 0 || height <= 0) return 16f / 9f
        val rot = normalizeRotationDegrees(rotationDegrees)
        val safePar = if (pixelWidthHeightRatio.isFinite() && pixelWidthHeightRatio > 0f) {
            pixelWidthHeightRatio
        } else {
            1f
        }
        val rawW = width * safePar
        val rawH = height.toFloat()
        return if (rot == 90 || rot == 270) {
            (rawH / rawW).coerceIn(0.25f, 4f)
        } else {
            (rawW / rawH).coerceIn(0.25f, 4f)
        }
    }

    fun countDetectedFaces(packed: FloatArray?): Int {
        if (packed == null || packed.size < NativeVisionBridge.DETECTION_STRIDE) return 0
        return packed.size / NativeVisionBridge.DETECTION_STRIDE
    }
}

/**
 * Connects Media3 [ExoPlayer] directly to the pure Vulkan 1.3 / `AHardwareBuffer` pipeline:
 *
 * `ExoPlayer (MediaCodec HW decode) -> ImageReader (PRIVATE, USAGE_GPU_SAMPLED_IMAGE)`
 * `-> image.hardwareBuffer -> NativeVisionBridge.detectLiteRtExternalAhwb(...)`
 * `-> VulkanCameraRenderer::renderToWindow(...) -> AndroidExternalSurface (VkSwapchainKHR)`.
 *
 * All native Vulkan operations run serially on a dedicated display-priority handler thread,
 * while all `ExoPlayer` surface mutations run on the player's application looper.
 */
@UnstableApi
class VulkanVideoProcessor(
    context: Context,
    private val detectEveryNFrames: Int = VulkanVideoConfig.DEFAULT_DETECT_EVERY_N_FRAMES,
    private val scoreThreshold: Float = VulkanVideoConfig.DEFAULT_SCORE_THRESHOLD,
) : ImageReader.OnImageAvailableListener, Closeable {

    private val appContext = context.applicationContext
    private val vulkanThread = HandlerThread(THREAD_NAME, Process.THREAD_PRIORITY_DISPLAY)
    private val vulkanHandler: Handler

    private val _status = MutableStateFlow(VulkanVideoStatus())
    val status: StateFlow<VulkanVideoStatus> = _status.asStateFlow()

    @Volatile
    private var isReleased = false

    @Volatile
    private var currentRotationDegrees = 0

    @Volatile
    private var currentVideoWidth = 0

    @Volatile
    private var currentVideoHeight = 0

    @Volatile
    private var attachedPlayer: ExoPlayer? = null

    @Volatile
    private var activeInputSurface: Surface? = null

    // Touched only on vulkanThread.
    private var rendererHandle = 0L
    private var detectorHandle = 0L
    private var inputImageReader: ImageReader? = null
    private var outputSurface: Surface? = null
    private var frameCounter = 0L
    private var lastFaceCount = 0
    private val transformMatrix = FloatArray(16)

    private val playerListener = object : Player.Listener {
        override fun onVideoSizeChanged(videoSize: VideoSize) {
            val player = attachedPlayer ?: return
            val rotation = player.videoFormat?.rotationDegrees ?: 0
            applyVideoFormat(videoSize.width, videoSize.height, rotation)
        }

        override fun onTracksChanged(tracks: Tracks) {
            val player = attachedPlayer ?: return
            val size = player.videoSize
            val rotation = player.videoFormat?.rotationDegrees ?: 0
            applyVideoFormat(size.width, size.height, rotation)
        }
    }

    init {
        vulkanThread.start()
        vulkanHandler = Handler(vulkanThread.looper)
        vulkanHandler.post { initializeNative() }
    }

    private fun initializeNative() {
        if (isReleased) return
        val vulkanReady = Build.VERSION.SDK_INT >= Build.VERSION_CODES.P &&
            NativeVisionBridge.ensureVulkanReady()
        if (!vulkanReady) {
            Log.w(TAG, "Vulkan unavailable (API ${Build.VERSION.SDK_INT}); video effect bypassed")
            _status.value = _status.value.copy(vulkanReady = false, delegationSummary = "unavailable")
            return
        }

        rendererHandle = NativeVisionBridge.createCameraRenderer()
        if (rendererHandle == 0L) {
            Log.w(TAG, "Failed to create native VulkanCameraRenderer")
            _status.value = _status.value.copy(vulkanReady = false, delegationSummary = "renderer-error")
            return
        }

        try {
            LiteRtEnvironment.initialize(appContext)
            val resolvedModel = NpuModelSelector.resolveAssetPath(
                appContext,
                ModelConfig.SCRFD_TFLITE_MODEL_NAME
            )
            detectorHandle = NativeVisionBridge.createLiteRtEngine(
                appContext.assets,
                resolvedModel,
                NativeVisionBridge.DELEGATE_VULKAN
            )
        } catch (t: Throwable) {
            Log.w(TAG, "LiteRT detector init failed; continuing with tone-map only: ${t.message}")
            detectorHandle = 0L
        }

        val summary = if (detectorHandle != 0L) {
            NativeVisionBridge.getLiteRtDelegationSummary(detectorHandle)
        } else {
            "tone-map-only"
        }
        Log.i(TAG, "VulkanVideoProcessor initialized (detector=$detectorHandle, $summary)")
        _status.value = _status.value.copy(
            vulkanReady = true,
            detectorLoaded = detectorHandle != 0L,
            delegationSummary = summary,
        )
    }

    /**
     * Redirects [player]'s decoded frames into this processor's `ImageReader` (`AHardwareBuffer`).
     * Must be invoked from the main / player application thread.
     */
    fun attachToPlayer(player: ExoPlayer) {
        if (isReleased) return
        if (attachedPlayer === player) return
        detachFromPlayer()
        attachedPlayer = player
        player.addListener(playerListener)
        val initialSize = player.videoSize
        val initialRot = player.videoFormat?.rotationDegrees ?: 0
        applyVideoFormat(initialSize.width, initialSize.height, initialRot)
    }

    fun detachFromPlayer() {
        val player = attachedPlayer ?: return
        attachedPlayer = null
        val surfaceToClear = activeInputSurface
        activeInputSurface = null
        runOnPlayerThread(player) {
            player.removeListener(playerListener)
            if (surfaceToClear != null) {
                player.clearVideoSurface(surfaceToClear)
            }
        }
    }

    fun onOutputSurfaceAvailable(surface: Surface) {
        if (isReleased) return
        vulkanHandler.post {
            if (isReleased || rendererHandle == 0L) return@post
            val prev = outputSurface
            if (prev === surface) return@post
            if (prev != null) {
                NativeVisionBridge.unregisterOutputSurface(rendererHandle, prev)
            }
            if (NativeVisionBridge.registerOutputSurface(rendererHandle, surface)) {
                outputSurface = surface
            } else {
                outputSurface = null
                Log.w(TAG, "registerOutputSurface failed for video surface")
            }
        }
    }

    fun onOutputSurfaceDestroyed(surface: Surface) {
        vulkanHandler.post {
            if (rendererHandle != 0L) {
                NativeVisionBridge.unregisterOutputSurface(rendererHandle, surface)
            }
            if (outputSurface === surface) {
                outputSurface = null
            }
        }
    }

    private fun applyVideoFormat(width: Int, height: Int, rotationDegrees: Int) {
        val normalizedRot = VulkanVideoConfig.normalizeRotationDegrees(rotationDegrees)
        currentRotationDegrees = normalizedRot
        if (width <= 0 || height <= 0) {
            _status.value = _status.value.copy(rotationDegrees = normalizedRot)
            return
        }
        val sizeChanged = (width != currentVideoWidth || height != currentVideoHeight)
        currentVideoWidth = width
        currentVideoHeight = height
        _status.value = _status.value.copy(
            videoWidth = width,
            videoHeight = height,
            rotationDegrees = normalizedRot,
        )
        if (!sizeChanged && activeInputSurface != null) return
        vulkanHandler.post { recreateInputReader(width, height) }
    }

    @SuppressLint("WrongConstant")
    private fun recreateInputReader(width: Int, height: Int) {
        if (isReleased || rendererHandle == 0L || width <= 0 || height <= 0) return
        val newReader = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            ImageReader.newInstance(
                width,
                height,
                ImageFormat.PRIVATE,
                VulkanVideoConfig.DEFAULT_MAX_IMAGES,
                HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE
            )
        } else {
            ImageReader.newInstance(
                width,
                height,
                ImageFormat.PRIVATE,
                VulkanVideoConfig.DEFAULT_MAX_IMAGES
            )
        }
        newReader.setOnImageAvailableListener(this, vulkanHandler)
        val oldReader = inputImageReader
        inputImageReader = newReader
        val newSurface = newReader.surface

        val player = attachedPlayer
        if (player == null || isReleased) {
            inputImageReader = oldReader
            newReader.setOnImageAvailableListener(null, null)
            newReader.close()
            return
        }
        runOnPlayerThread(player) {
            val attached = (!isReleased && attachedPlayer === player)
            if (attached) {
                activeInputSurface = newSurface
                player.setVideoSurface(newSurface)
            }
            // Close the previous reader only after ExoPlayer stops targeting its Surface,
            // or close newReader if we were detached/released before setVideoSurface ran.
            vulkanHandler.post {
                if (oldReader != null && oldReader !== inputImageReader) {
                    oldReader.setOnImageAvailableListener(null, null)
                    oldReader.close()
                }
                if (!attached) {
                    newReader.setOnImageAvailableListener(null, null)
                    newReader.close()
                    if (inputImageReader === newReader) {
                        inputImageReader = null
                    }
                }
            }
        }
    }

    override fun onImageAvailable(reader: ImageReader) {
        if (isReleased || reader !== inputImageReader) return
        val image = try {
            reader.acquireLatestImage()
        } catch (e: IllegalStateException) {
            Log.w(TAG, "acquireLatestImage failed: ${e.message}")
            null
        } ?: return

        image.use(::processVideoFrame)
    }

    private fun processVideoFrame(image: android.media.Image) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P || rendererHandle == 0L) return
        val hb = image.hardwareBuffer ?: return
        hb.use { buffer ->
            val rot = currentRotationDegrees
            val idx = frameCounter++
            if (detectorHandle != 0L &&
                VulkanVideoConfig.shouldRunDetection(idx, detectEveryNFrames)
            ) {
                val packed = NativeVisionBridge.detectLiteRtExternalAhwb(
                    handle = detectorHandle,
                    srcCameraHb = buffer,
                    rotationDegrees = rot,
                    mirrorHorizontal = false,
                    isScrfd = true,
                    scoreThreshold = scoreThreshold,
                )
                lastFaceCount = VulkanVideoConfig.countDetectedFaces(packed)
            }

            val dstSurface = outputSurface
            if (dstSurface != null) {
                VulkanVideoConfig.computeVideoTransformMatrix(rot, transformMatrix)
                NativeVisionBridge.renderCameraEffectAhwb(
                    handle = rendererHandle,
                    hardwareBuffer = buffer,
                    timestampNs = image.timestamp,
                    transform16 = transformMatrix,
                    surface = dstSurface,
                )
            }

            if (idx % STATUS_PUBLISH_INTERVAL == 0L || idx == 0L) {
                _status.value = _status.value.copy(
                    detectedFaceCount = lastFaceCount,
                    framesProcessed = idx + 1L,
                )
            }
        }
    }

    private fun runOnPlayerThread(player: ExoPlayer, action: () -> Unit) {
        val looper = player.applicationLooper
        if (Looper.myLooper() == looper) {
            action()
        } else {
            Handler(looper).post(action)
        }
    }

    override fun close() {
        if (isReleased) return
        isReleased = true
        detachFromPlayer()
        vulkanHandler.post {
            inputImageReader?.setOnImageAvailableListener(null, null)
            inputImageReader?.close()
            inputImageReader = null

            val dst = outputSurface
            outputSurface = null
            if (rendererHandle != 0L) {
                if (dst != null) {
                    NativeVisionBridge.unregisterOutputSurface(rendererHandle, dst)
                }
                NativeVisionBridge.updateOverlayBoxes(emptyList(), 1f, 1f)
                NativeVisionBridge.destroyCameraRenderer(rendererHandle)
                rendererHandle = 0L
            }
            if (detectorHandle != 0L) {
                NativeVisionBridge.destroyLiteRtEngine(detectorHandle)
                detectorHandle = 0L
            }
            vulkanThread.quitSafely()
        }
    }

    companion object {
        private const val TAG = "VulkanVideoProcessor"
        private const val THREAD_NAME = "VulkanVideoEffect"
        private const val STATUS_PUBLISH_INTERVAL = 3L
    }
}
