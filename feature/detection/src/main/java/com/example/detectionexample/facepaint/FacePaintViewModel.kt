package com.example.detectionexample.facepaint

import android.graphics.Matrix as AndroidMatrix
import androidx.compose.ui.graphics.Color
import androidx.ink.brush.Brush
import androidx.ink.geometry.AffineTransform
import androidx.ink.geometry.Intersection.intersects
import androidx.ink.geometry.MutableParallelogram
import androidx.ink.geometry.MutableVec
import androidx.ink.geometry.MutableSegment
import androidx.ink.storage.encode
import androidx.ink.strokes.Stroke
import androidx.lifecycle.ViewModel
import dagger.hilt.android.lifecycle.HiltViewModel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import java.io.ByteArrayOutputStream
import javax.inject.Inject

/**
 * Immutable finished Ink stroke tagged with whether its coordinates live in canonical 256x256
 * face-anchored space ([anchoredToFace] = true) or raw screen pixel space (false).
 */
data class AnchoredFaceStroke(
    val stroke: Stroke,
    val anchoredToFace: Boolean,
)

data class FacePaintUiState(
    val isPaintModeEnabled: Boolean = false,
    val isToolbarVisible: Boolean = true,
    val isEraserMode: Boolean = false,
    val useFaceAnchor: Boolean = true,
    val activeTool: FacePaintTool = FacePaintTool.SPARKLY,
    val activeColor: Color = FacePaintBrushes.palette.first(),
    val brushSize: Float = FacePaintBrushes.DEFAULT_SIZE,
    val strokes: List<AnchoredFaceStroke> = emptyList(),
    val canUndo: Boolean = false,
    val canRedo: Boolean = false,
)

/**
 * State holder for AR Face Painting using Jetpack Ink (`androidx.ink:1.1.0-alpha14`):
 * - Keeps immutable [AnchoredFaceStroke] snapshots with a capped linear undo/redo history (50).
 * - Implements geometry-based whole-stroke erasing via `stroke.shape.intersects(...)` in either
 *   face-anchored or screen space.
 * - Exposes compact protobuf serialization via `androidx.ink.storage` (`StrokeInputBatch.encode`).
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

    fun currentBrush(): Brush = currentBrushRef

    fun togglePaintMode() {
        _uiState.update { state ->
            val enabled = !state.isPaintModeEnabled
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

    fun toggleFaceAnchor() {
        _uiState.update { it.copy(useFaceAnchor = !it.useFaceAnchor) }
    }

    fun onStrokesFinished(newStrokes: List<Stroke>, anchoredToFace: Boolean) {
        if (newStrokes.isEmpty()) return
        val wrapped = newStrokes.map { AnchoredFaceStroke(it, anchoredToFace) }
        val current = history.getOrElse(historyIndex) { emptyList() }
        commitStrokes(current + wrapped)
    }

    fun startErase() {
        previousEraseScreenPoint = null
    }

    fun endErase() {
        previousEraseScreenPoint = null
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
            if (item.anchoredToFace && !anchorFrame.isLocked) {
                // Avoid deleting invisible anchored strokes while no face is tracked.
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
            commitStrokes(filtered)
        }
    }

    fun undo() {
        if (historyIndex > 0) {
            historyIndex--
            syncStateFromHistory()
        }
    }

    fun redo() {
        if (historyIndex < history.size - 1) {
            historyIndex++
            syncStateFromHistory()
        }
    }

    fun clearAll() {
        if (_uiState.value.strokes.isNotEmpty()) {
            commitStrokes(emptyList())
        }
    }

    /**
     * Serializes every finished stroke's compact [androidx.ink.strokes.StrokeInputBatch] via
     * `androidx.ink.storage` (gzipped protobuf) rather than storing raw raster bitmaps.
     */
    fun encodeStrokeInputs(): List<Pair<Boolean, ByteArray>> =
        _uiState.value.strokes.map { anchored ->
            val bytes = ByteArrayOutputStream().use { out ->
                anchored.stroke.inputs.encode(out)
                out.toByteArray()
            }
            anchored.anchoredToFace to bytes
        }

    private fun commitStrokes(next: List<AnchoredFaceStroke>) {
        if (historyIndex < history.size - 1) {
            history.subList(historyIndex + 1, history.size).clear()
        }
        history.add(next)
        historyIndex++
        while (history.size > MAX_HISTORY_SIZE) {
            history.removeAt(0)
            historyIndex--
        }
        syncStateFromHistory()
    }

    private fun syncStateFromHistory() {
        _uiState.update {
            it.copy(
                strokes = history[historyIndex],
                canUndo = historyIndex > 0,
                canRedo = historyIndex < history.size - 1,
            )
        }
    }

    companion object {
        const val MAX_HISTORY_SIZE = 50
        const val DEFAULT_ERASER_RADIUS_PX = 28f
    }
}
