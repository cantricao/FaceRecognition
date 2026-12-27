package com.example.detectionexample.facepaint

import android.graphics.Matrix as AndroidMatrix
import androidx.compose.ui.graphics.Color
import androidx.ink.brush.Brush
import androidx.ink.brush.InputToolType
import androidx.ink.geometry.AffineTransform
import androidx.ink.geometry.Intersection.intersects
import androidx.ink.geometry.MutableParallelogram
import androidx.ink.geometry.MutableSegment
import androidx.ink.geometry.MutableVec
import androidx.ink.storage.encode
import androidx.ink.strokes.MutableStrokeInputBatch
import androidx.ink.strokes.Stroke
import androidx.lifecycle.ViewModel
import com.example.detectionexample.vulkan.NativeVisionBridge
import dagger.hilt.android.lifecycle.HiltViewModel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import java.io.ByteArrayOutputStream
import javax.inject.Inject

enum class PaintSpaceMode(val label: String) {
    FACE_MESH_3D_PBR("3D PBR"),
    FACE_LOCKED_2D("2D Face"),
    FREE_CANVAS("Free"),
}

/**
 * Immutable finished Ink stroke tagged with whether its coordinates live in canonical 256x256
 * 2D face-anchored space (`anchoredToFace = true`, `inUvSpace = false`), canonical 512x512
 * 3D mesh UV texture space (`inUvSpace = true`), or raw screen pixels.
 */
data class AnchoredFaceStroke(
    val stroke: Stroke,
    val anchoredToFace: Boolean,
    val inUvSpace: Boolean = false,
)

data class FacePaintUiState(
    val isPaintModeEnabled: Boolean = false,
    val isToolbarVisible: Boolean = true,
    val isEraserMode: Boolean = false,
    val spaceMode: PaintSpaceMode = PaintSpaceMode.FACE_MESH_3D_PBR,
    val isUvPadVisible: Boolean = false,
    val metallic: Float = 0.92f,
    val roughness: Float = 0.16f,
    val sparkleStrength: Float = 1.05f,
    val activeTool: FacePaintTool = FacePaintTool.SPARKLY,
    val activeColor: Color = FacePaintBrushes.palette.first(),
    val brushSize: Float = FacePaintBrushes.DEFAULT_SIZE,
    val strokes: List<AnchoredFaceStroke> = emptyList(),
    val uvTextureVersion: Long = 0L,
    val canUndo: Boolean = false,
    val canRedo: Boolean = false,
) {
    val useFaceAnchor: Boolean
        get() = spaceMode == PaintSpaceMode.FACE_LOCKED_2D

    val use3dMeshPbr: Boolean
        get() = spaceMode == PaintSpaceMode.FACE_MESH_3D_PBR

    val uvStrokes: List<Stroke>
        get() = strokes.filter { it.inUvSpace }.map { it.stroke }
}

/**
 * State holder for AR Face Painting using Jetpack Ink (`androidx.ink:1.1.0-alpha14`):
 * - Supports 3D Mesh UV + Vulkan Cook-Torrance GGX PBR normal-map mode (`FACE_MESH_3D_PBR`),
 *   2D affine face-locked mode (`FACE_LOCKED_2D`), and free screen canvas (`FREE_CANVAS`).
 * - Tracks `uvTextureVersion` so `FacePaintUvTextureRenderer` re-rasterizes the 512x512 offscreen
 *   Ink UV texture ONLY when strokes actually change (not every camera frame).
 * - Linear undo/redo history capped at 50 snapshots and `PartitionedMesh` geometry erasing.
 */
@HiltViewModel
class FacePaintViewModel @Inject constructor() : ViewModel() {

    private val _uiState = MutableStateFlow(FacePaintUiState())
    val uiState: StateFlow<FacePaintUiState> = _uiState.asStateFlow()

    @Volatile
    private var currentBrushRef: Brush = FacePaintBrushes.createBrush(
        tool = FacePaintTool.SPARKLY,
        color = FacePaintBrushes.palette.first(),
        size = FacePaintBrushes.DEFAULT_SIZE,
    )

    private val history = mutableListOf<List<AnchoredFaceStroke>>(emptyList())
    private var historyIndex = 0

    private var previousEraseScreenPoint: MutableVec? = null
    private var previousEraseUvPoint: MutableVec? = null

    private var liveRaycastBatch: MutableStrokeInputBatch? = null
    private var liveRaycastStartNs: Long = 0L

    fun currentBrush(): Brush = currentBrushRef

    fun togglePaintMode() {
        _uiState.update { state ->
            val enabled = !state.isPaintModeEnabled
            if (enabled && state.use3dMeshPbr) {
                NativeVisionBridge.updateFaceMeshPbr(
                    metallic = state.metallic,
                    roughness = state.roughness,
                    sparkleStrength = state.sparkleStrength,
                    opacity = 0.95f,
                )
            }
            state.copy(
                isPaintModeEnabled = enabled,
                isToolbarVisible = true,
                isEraserMode = if (enabled) state.isEraserMode else false,
            )
        }
    }

    fun setToolbarVisible(visible: Boolean) {
        _uiState.update { it.copy(isToolbarVisible = visible) }
    }

    fun cycleSpaceMode() {
        _uiState.update { state ->
            val next = when (state.spaceMode) {
                PaintSpaceMode.FACE_MESH_3D_PBR -> PaintSpaceMode.FACE_LOCKED_2D
                PaintSpaceMode.FACE_LOCKED_2D -> PaintSpaceMode.FREE_CANVAS
                PaintSpaceMode.FREE_CANVAS -> PaintSpaceMode.FACE_MESH_3D_PBR
            }
            state.copy(
                spaceMode = next,
                isUvPadVisible = if (next == PaintSpaceMode.FACE_MESH_3D_PBR) state.isUvPadVisible else false,
            )
        }
    }

    fun setSpaceMode(mode: PaintSpaceMode) {
        _uiState.update {
            it.copy(
                spaceMode = mode,
                isUvPadVisible = if (mode == PaintSpaceMode.FACE_MESH_3D_PBR) it.isUvPadVisible else false,
            )
        }
    }

    fun toggleUvPad() {
        _uiState.update { it.copy(isUvPadVisible = !it.isUvPadVisible) }
    }

    fun updatePbrMaterial(metallic: Float, sparkleStrength: Float) {
        val m = metallic.coerceIn(0f, 1f)
        val s = sparkleStrength.coerceIn(0f, 2f)
        val r = (0.42f - m * 0.28f).coerceIn(0.10f, 0.55f)
        NativeVisionBridge.updateFaceMeshPbr(
            metallic = m,
            roughness = r,
            sparkleStrength = s,
            opacity = 0.95f,
        )
        _uiState.update {
            it.copy(metallic = m, roughness = r, sparkleStrength = s)
        }
    }

    fun selectTool(tool: FacePaintTool) {
        currentBrushRef = FacePaintBrushes.switchTool(currentBrushRef, tool)
        _uiState.update {
            it.copy(
                activeTool = tool,
                isEraserMode = false,
            )
        }
    }

    fun selectColor(color: Color) {
        val state = _uiState.value
        currentBrushRef = FacePaintBrushes.createBrush(
            tool = state.activeTool,
            color = color,
            size = state.brushSize,
        )
        _uiState.update {
            it.copy(
                activeColor = color,
                isEraserMode = false,
            )
        }
    }

    fun updateBrushSize(size: Float) {
        val clamped = size.coerceIn(FacePaintBrushes.MIN_SIZE, FacePaintBrushes.MAX_SIZE)
        val state = _uiState.value
        currentBrushRef = FacePaintBrushes.createBrush(
            tool = state.activeTool,
            color = state.activeColor,
            size = clamped,
        )
        _uiState.update { it.copy(brushSize = clamped) }
    }

    fun setEraserMode(enabled: Boolean) {
        _uiState.update { it.copy(isEraserMode = enabled) }
    }

    fun onStrokesFinished(
        newStrokes: List<Stroke>,
        anchoredToFace: Boolean,
        inUvSpace: Boolean = false,
    ) {
        if (newStrokes.isEmpty()) return
        val wrapped = newStrokes.map { AnchoredFaceStroke(it, anchoredToFace, inUvSpace) }
        val current = history.getOrElse(historyIndex) { emptyList() }
        commitStrokes(current + wrapped, bumpUvVersion = inUvSpace)
    }

    // --- Direct 3D face raycast painting (mirrors Apple FacePaintingView.onUpdate) ---

    fun startUvRaycastStroke(u: Float, v: Float) {
        val texSize = FacePaintUvTextureRenderer.UV_TEXTURE_SIZE.toFloat()
        val batch = MutableStrokeInputBatch()
        liveRaycastStartNs = System.nanoTime()
        batch.add(
            InputToolType.TOUCH,
            (u * texSize).coerceIn(0f, texSize),
            (v * texSize).coerceIn(0f, texSize),
            0L,
        )
        liveRaycastBatch = batch
        val stroke = Stroke(currentBrushRef, batch.toImmutable())
        val current = history.getOrElse(historyIndex) { emptyList() }
        commitStrokes(current + AnchoredFaceStroke(stroke, anchoredToFace = true, inUvSpace = true), bumpUvVersion = true)
    }

    fun appendUvRaycastPoint(u: Float, v: Float) {
        val batch = liveRaycastBatch ?: run {
            startUvRaycastStroke(u, v)
            return
        }
        val texSize = FacePaintUvTextureRenderer.UV_TEXTURE_SIZE.toFloat()
        val elapsedMs = ((System.nanoTime() - liveRaycastStartNs) / 1_000_000L).coerceAtLeast(1L)
        batch.add(
            InputToolType.TOUCH,
            (u * texSize).coerceIn(0f, texSize),
            (v * texSize).coerceIn(0f, texSize),
            elapsedMs,
        )
        val updatedStroke = Stroke(currentBrushRef, batch.toImmutable())
        val current = history.getOrElse(historyIndex) { emptyList() }
        if (current.isNotEmpty() && current.last().inUvSpace) {
            val replaced = current.toMutableList()
            replaced[replaced.lastIndex] = AnchoredFaceStroke(updatedStroke, anchoredToFace = true, inUvSpace = true)
            history[historyIndex] = replaced
            _uiState.update {
                it.copy(
                    strokes = replaced,
                    uvTextureVersion = it.uvTextureVersion + 1L,
                )
            }
        }
    }

    fun endUvRaycastStroke() {
        liveRaycastBatch = null
    }

    fun startErase() {
        previousEraseScreenPoint = null
        previousEraseUvPoint = null
    }

    fun endErase() {
        previousEraseScreenPoint = null
        previousEraseUvPoint = null
    }

    fun eraseUvAt(u: Float, v: Float, radiusUvPx: Float = DEFAULT_UV_ERASER_RADIUS_PX) {
        val texSize = FacePaintUvTextureRenderer.UV_TEXTURE_SIZE.toFloat()
        val curr = MutableVec(u * texSize, v * texSize)
        val prev = previousEraseUvPoint ?: curr
        previousEraseUvPoint = curr

        val current = history.getOrElse(historyIndex) { emptyList() }
        if (current.isEmpty()) return

        val seg = MutableSegment(prev, curr)
        val swept = MutableParallelogram().populateFromSegmentAndPadding(seg, radiusUvPx)
        val filtered = current.filterNot { item ->
            item.inUvSpace && item.stroke.shape.intersects(swept, AffineTransform.IDENTITY)
        }
        if (filtered.size != current.size) {
            commitStrokes(filtered, bumpUvVersion = true)
        }
    }

    fun eraseAt(
        screenX: Float,
        screenY: Float,
        anchorFrame: FaceAnchorFrame,
        eraserRadiusPx: Float = DEFAULT_ERASER_RADIUS_PX,
    ) {
        val current = history.getOrElse(historyIndex) { emptyList() }
        val prev = previousEraseScreenPoint ?: MutableVec(screenX, screenY)
        val curr = MutableVec(screenX, screenY)
        previousEraseScreenPoint = curr

        if (current.isEmpty()) return

        val screenToFace = if (anchorFrame.isLocked) {
            anchorFrame.toScreenToFaceAndroidMatrix()
        } else {
            AndroidMatrix()
        }
        val facePoints = floatArrayOf(prev.x, prev.y, curr.x, curr.y)
        screenToFace.mapPoints(facePoints)

        val screenSegment = MutableSegment(prev, curr)
        val faceSegment = MutableSegment(
            MutableVec(facePoints[0], facePoints[1]),
            MutableVec(facePoints[2], facePoints[3]),
        )
        val screenPad = eraserRadiusPx
        val facePad = if (anchorFrame.isLocked) {
            eraserRadiusPx / anchorFrame.scaleFromCanonical
        } else {
            eraserRadiusPx
        }

        val screenParallelogram = MutableParallelogram()
            .populateFromSegmentAndPadding(screenSegment, screenPad)
        val faceParallelogram = MutableParallelogram()
            .populateFromSegmentAndPadding(faceSegment, facePad)

        val filtered = current.filterNot { item ->
            if (item.inUvSpace) {
                false
            } else if (item.anchoredToFace && !anchorFrame.isLocked) {
                false
            } else {
                val swept = if (item.anchoredToFace && anchorFrame.isLocked) {
                    faceParallelogram
                } else {
                    screenParallelogram
                }
                item.stroke.shape.intersects(swept, AffineTransform.IDENTITY)
            }
        }

        if (filtered.size != current.size) {
            commitStrokes(filtered, bumpUvVersion = false)
        }
    }

    fun undo() {
        if (historyIndex > 0) {
            val prevHadUv = history[historyIndex].any { it.inUvSpace }
            historyIndex--
            val nowHasUv = history[historyIndex].any { it.inUvSpace }
            syncStateFromHistory(bumpUvVersion = prevHadUv || nowHasUv)
        }
    }

    fun redo() {
        if (historyIndex < history.size - 1) {
            val prevHadUv = history[historyIndex].any { it.inUvSpace }
            historyIndex++
            val nowHasUv = history[historyIndex].any { it.inUvSpace }
            syncStateFromHistory(bumpUvVersion = prevHadUv || nowHasUv)
        }
    }

    fun clearAll() {
        if (_uiState.value.strokes.isNotEmpty()) {
            val hadUv = _uiState.value.strokes.any { it.inUvSpace }
            commitStrokes(emptyList(), bumpUvVersion = hadUv)
        }
    }

    fun encodeStrokeInputs(): List<Pair<Boolean, ByteArray>> =
        _uiState.value.strokes.map { anchored ->
            val bytes = ByteArrayOutputStream().use { out ->
                anchored.stroke.inputs.encode(out)
                out.toByteArray()
            }
            anchored.inUvSpace to bytes
        }

    private fun commitStrokes(next: List<AnchoredFaceStroke>, bumpUvVersion: Boolean) {
        if (historyIndex < history.size - 1) {
            history.subList(historyIndex + 1, history.size).clear()
        }
        history.add(next)
        historyIndex++
        while (history.size > MAX_HISTORY_SIZE) {
            history.removeAt(0)
            historyIndex--
        }
        syncStateFromHistory(bumpUvVersion = bumpUvVersion)
    }

    private fun syncStateFromHistory(bumpUvVersion: Boolean) {
        _uiState.update {
            it.copy(
                strokes = history[historyIndex],
                uvTextureVersion = if (bumpUvVersion) it.uvTextureVersion + 1L else it.uvTextureVersion,
                canUndo = historyIndex > 0,
                canRedo = historyIndex < history.size - 1,
            )
        }
    }

    companion object {
        const val MAX_HISTORY_SIZE = 50
        const val DEFAULT_ERASER_RADIUS_PX = 28f
        const val DEFAULT_UV_ERASER_RADIUS_PX = 24f
    }
}
