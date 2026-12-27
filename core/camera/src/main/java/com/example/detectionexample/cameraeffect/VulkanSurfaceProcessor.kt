package com.example.detectionexample.cameraeffect

import android.annotation.SuppressLint
import android.graphics.ImageFormat
import android.hardware.HardwareBuffer
import android.media.ImageReader
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.Process
import android.util.Log
import android.view.Surface
import androidx.annotation.VisibleForTesting
import androidx.camera.core.SurfaceOutput
import androidx.camera.core.SurfaceProcessor
import androidx.camera.core.SurfaceRequest
import androidx.camera.core.impl.utils.executor.CameraXExecutors.newHandlerExecutor
import androidx.compose.runtime.State
import com.example.detectionexample.models.TrackedRecognition
import com.example.detectionexample.vulkan.NativeVisionBridge
import java.util.concurrent.Executor

/**
 * Pure Vulkan CameraX SurfaceProcessor replacing all OpenGL ES / EGL14 / SurfaceTexture paths.
 *
 * Receives CameraX frames into an ImageReader backed by AHardwareBuffer
 * (USAGE_GPU_SAMPLED_IMAGE), applies ACES tone-mapping and SDF face bounding-box/landmark overlays
 * in a single Vulkan compute pass, and presents directly onto SurfaceOutput's VkSwapchainKHR.
 */
@SuppressLint("RestrictedApi")
class VulkanSurfaceProcessor(
    private val trackedObjectsState: State<List<TrackedRecognition>>
) : SurfaceProcessor, ImageReader.OnImageAvailableListener {

    private val vulkanThread = HandlerThread(THREAD_NAME, Process.THREAD_PRIORITY_DISPLAY)
    private val vulkanHandler: Handler
    private val vulkanExecutor: Executor

    private var rendererHandle: Long = 0L
    private var inputImageReader: ImageReader? = null
    private val outputSurfaces: MutableMap<SurfaceOutput, Surface> = mutableMapOf()
    private val surfaceTransform = FloatArray(16)
    private var isReleased = false

    @Volatile
    var mirrorOverlayX: Boolean = false

    private var surfaceRequested = false
    private var outputSurfaceProvided = false
    private var inputWidth = 0
    private var inputHeight = 0

    init {
        vulkanThread.start()
        vulkanHandler = Handler(vulkanThread.looper)
        vulkanExecutor = newHandlerExecutor(vulkanHandler)
        vulkanExecutor.execute {
            rendererHandle = NativeVisionBridge.createCameraRenderer()
            if (rendererHandle == 0L) {
                Log.w(TAG, "Native Vulkan camera renderer unavailable (JVM host or non-Vulkan device)")
            }
        }
    }

    @SuppressLint("WrongConstant")
    override fun onInputSurface(surfaceRequest: SurfaceRequest) {
        if (isReleased) {
            surfaceRequest.willNotProvideSurface()
            return
        }
        surfaceRequested = true
        val res = surfaceRequest.resolution
        inputWidth = res.width
        inputHeight = res.height

        inputImageReader?.close()
        val reader = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            ImageReader.newInstance(
                res.width,
                res.height,
                ImageFormat.PRIVATE,
                MAX_IMAGES,
                HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE
            )
        } else {
            ImageReader.newInstance(res.width, res.height, ImageFormat.PRIVATE, MAX_IMAGES)
        }
        reader.setOnImageAvailableListener(this, vulkanHandler)
        inputImageReader = reader

        surfaceRequest.provideSurface(reader.surface, vulkanExecutor) {
            reader.setOnImageAvailableListener(null, null)
            reader.close()
            if (inputImageReader === reader) {
                inputImageReader = null
            }
        }
    }

    override fun onOutputSurface(surfaceOutput: SurfaceOutput) {
        outputSurfaceProvided = true
        if (isReleased) {
            surfaceOutput.close()
            return
        }
        val surface = surfaceOutput.getSurface(vulkanExecutor) {
            surfaceOutput.close()
            outputSurfaces.remove(surfaceOutput)?.let { removed ->
                NativeVisionBridge.unregisterOutputSurface(rendererHandle, removed)
            }
        }
        NativeVisionBridge.registerOutputSurface(rendererHandle, surface)
        outputSurfaces[surfaceOutput] = surface
    }

    override fun onImageAvailable(reader: ImageReader) {
        if (isReleased) return
        val image = try {
            reader.acquireLatestImage()
        } catch (e: IllegalStateException) {
            Log.w(TAG, "Failed to acquire latest camera image: ${e.message}")
            null
        } ?: return

        image.use(::processAcquiredImage)
    }

    private fun processAcquiredImage(image: android.media.Image) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P || rendererHandle == 0L) return
        val hb = image.hardwareBuffer ?: return
        hb.use { buffer ->
            // Keep Vulkan SSBO overlay boxes synchronized with latest recognized faces
            NativeVisionBridge.updateOverlayBoxes(
                trackedObjectsState.value,
                inputWidth.coerceAtLeast(1).toFloat(),
                inputHeight.coerceAtLeast(1).toFloat(),
                mirrorX = mirrorOverlayX
            )
            for ((surfaceOutput, surface) in outputSurfaces.entries) {
                surfaceOutput.updateTransformMatrix(surfaceTransform, IDENTITY_MATRIX)
                NativeVisionBridge.renderCameraEffectAhwb(
                    handle = rendererHandle,
                    hardwareBuffer = buffer,
                    timestampNs = image.timestamp,
                    transform16 = surfaceTransform,
                    surface = surface
                )
            }
        }
    }

    @VisibleForTesting
    fun isSurfaceRequestedAndProvided(): Boolean = surfaceRequested && outputSurfaceProvided

    fun getVulkanExecutor(): Executor = vulkanExecutor

    fun release() {
        vulkanExecutor.execute {
            if (!isReleased) {
                isReleased = true
                inputImageReader?.setOnImageAvailableListener(null, null)
                inputImageReader?.close()
                inputImageReader = null
                for (output in outputSurfaces.keys) {
                    output.close()
                }
                outputSurfaces.clear()
                NativeVisionBridge.destroyCameraRenderer(rendererHandle)
                rendererHandle = 0L
                vulkanThread.quitSafely()
            }
        }
    }

    companion object {
        private const val TAG = "VulkanSurfaceProcessor"
        private const val THREAD_NAME = "VulkanSurfaceProcessor"
        private const val MAX_IMAGES = 4
        private val IDENTITY_MATRIX = floatArrayOf(
            1f, 0f, 0f, 0f,
            0f, 1f, 0f, 0f,
            0f, 0f, 1f, 0f,
            0f, 0f, 0f, 1f
        )
    }
}
