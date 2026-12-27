package com.example.detectionexample.facepaint

import android.graphics.Matrix as AndroidMatrix
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutVertically
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectDragGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.automirrored.filled.ArrowForward
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.Delete
import androidx.compose.material.icons.filled.Face
import androidx.compose.material3.FilterChip
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Slider
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.State
import androidx.compose.runtime.getValue
import androidx.compose.runtime.key
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.toRect
import androidx.compose.ui.graphics.BlendMode
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Matrix as ComposeMatrix
import androidx.compose.ui.graphics.Paint
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.graphics.withSaveLayer
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import androidx.compose.ui.util.fastForEach
import androidx.core.graphics.withSave
import androidx.ink.authoring.compose.InProgressStrokes
import androidx.ink.rendering.android.canvas.CanvasStrokeRenderer
import androidx.ink.strokes.Stroke
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.example.detectionexample.config.OverlayViewConfig
import com.example.detectionexample.models.TrackedRecognition

/**
 * Live AR Face Painting overlay powered by Jetpack Ink (`androidx.ink:1.1.0-alpha14`):
 * - Layer 1 (Dry ink): Compose `Canvas` drawing finished [AnchoredFaceStroke] objects with
 *   `CanvasStrokeRenderer.draw`, `nativeCanvas.withSave`, and `BlendMode.Multiply` save layers
 *   for translucent highlighter strokes.
 * - Layer 2 (Wet ink or Eraser): `InProgressStrokes` with synchronous `pendingStrokes` handoff
 *   to eliminate 1-frame flicker, mapped into canonical 256x256 face-anchored space when a face
 *   is tracked and face-lock is enabled. Removed from composition while erasing so pointer events
 *   never conflict.
 */
@Composable
fun FacePaintOverlay(
    trackedObjectsState: State<List<TrackedRecognition>>,
    viewModel: FacePaintViewModel,
    onClose: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
    val textureStore = remember(context) { FacePaintTextureStore(context) }

    CompositionLocalProvider(LocalFacePaintTextureStore provides textureStore) {
        val uiState by viewModel.uiState.collectAsStateWithLifecycle()
        val cacheGen by textureStore.generation.collectAsStateWithLifecycle()
        val renderer = remember(textureStore, cacheGen) {
            CanvasStrokeRenderer.create(textureStore)
        }

        var canvasSize by remember { mutableStateOf(IntSize.Zero) }
        val trackedFaces = trackedObjectsState.value
        val anchorFrame = remember(trackedFaces, canvasSize, uiState.useFaceAnchor) {
            if (!uiState.useFaceAnchor || canvasSize.width == 0 || canvasSize.height == 0) {
                FaceAnchorFrame.UNLOCKED
            } else {
                val frameToCanvas = OverlayViewConfig.getTransformationMatrix(
                    canvasSize.width.toFloat(),
                    canvasSize.height.toFloat(),
                )
                FaceAnchorFrame.fromTrackedFace(trackedFaces.firstOrNull(), frameToCanvas)
            }
        }

        val currentAnchorFrame by rememberUpdatedState(anchorFrame)

        // Holds newly finished strokes synchronously for the single frame before StateFlow collects,
        // preventing wet-to-dry flicker (`ink-app-builder` best practice).
        var pendingStrokes by remember { mutableStateOf<List<AnchoredFaceStroke>>(emptyList()) }

        SideEffect {
            if (pendingStrokes.isNotEmpty()) {
                val persisted = uiState.strokes
                pendingStrokes = if (persisted.isEmpty()) {
                    emptyList()
                } else {
                    pendingStrokes.filter { pending ->
                        persisted.none { it.stroke === pending.stroke }
                    }
                }
            }
        }

        val strokesToDraw = remember(uiState.strokes, pendingStrokes) {
            if (pendingStrokes.isEmpty()) {
                uiState.strokes
            } else {
                uiState.strokes + pendingStrokes.filter { pending ->
                    uiState.strokes.none { it.stroke === pending.stroke }
                }
            }
        }

        // Bumping key forces wet-ink transform update only when switching anchor lock state.
        var anchorModeEpoch by remember { mutableIntStateOf(0) }
        val identityAndroidMatrix = remember { AndroidMatrix() }
        val faceToScreenAndroidMatrix = remember { AndroidMatrix() }
        val identityComposeMatrix = remember { ComposeMatrix() }
        val multiplyPaint = remember { Paint().apply { blendMode = BlendMode.Multiply } }
        val srcOverPaint = remember { Paint().apply { blendMode = BlendMode.SrcOver } }

        val pointerToWorld = if (anchorFrame.isLocked) {
            anchorFrame.toScreenToFaceComposeMatrix()
        } else {
            identityComposeMatrix
        }
        val strokeToWorld = if (anchorFrame.isLocked) {
            anchorFrame.toFaceToScreenComposeMatrix()
        } else {
            identityComposeMatrix
        }

        Box(
            modifier = modifier
                .fillMaxSize()
                .onSizeChanged { canvasSize = it },
        ) {
            // Layer 1: Dry ink rendered on top of the camera preview
            Canvas(modifier = Modifier.fillMaxSize()) {
                val nativeCanvas = drawContext.canvas.nativeCanvas
                val bounds = drawContext.size.toRect()
                val faceMatrix = if (anchorFrame.isLocked) {
                    anchorFrame.toFaceToScreenAndroidMatrix(faceToScreenAndroidMatrix)
                } else {
                    null
                }

                strokesToDraw.fastForEach { anchored ->
                    // Hide face-anchored strokes cleanly when no face is currently tracked.
                    if (anchored.anchoredToFace && faceMatrix == null) {
                        return@fastForEach
                    }
                    val transform = if (anchored.anchoredToFace) {
                        faceMatrix ?: identityAndroidMatrix
                    } else {
                        identityAndroidMatrix
                    }
                    val paint = if (FacePaintBrushes.isHighlighter(anchored.stroke.brush.family)) {
                        multiplyPaint
                    } else {
                        srcOverPaint
                    }
                    drawContext.canvas.withSaveLayer(bounds, paint) {
                        nativeCanvas.withSave {
                            renderer.draw(
                                canvas = this,
                                stroke = anchored.stroke,
                                strokeToScreenTransform = transform,
                            )
                        }
                    }
                }
            }

            // Layer 2: Eraser drag gesture OR low-latency wet ink (InProgressStrokes)
            if (uiState.isEraserMode) {
                Box(
                    modifier = Modifier
                        .fillMaxSize()
                        .pointerInput(Unit) {
                            detectDragGestures(
                                onDragStart = { viewModel.startErase() },
                                onDragEnd = { viewModel.endErase() },
                                onDragCancel = { viewModel.endErase() },
                                onDrag = { change, _ ->
                                    viewModel.eraseAt(
                                        screenX = change.position.x,
                                        screenY = change.position.y,
                                        anchorFrame = currentAnchorFrame,
                                    )
                                    change.consume()
                                },
                            )
                        },
                )
            } else {
                key(cacheGen, anchorModeEpoch) {
                    InProgressStrokes(
                        defaultBrush = viewModel.currentBrush(),
                        nextBrush = { viewModel.currentBrush() },
                        pointerEventToWorldTransform = pointerToWorld,
                        strokeToWorldTransform = strokeToWorld,
                        textureBitmapStore = textureStore,
                        onStrokesFinished = { finished: List<Stroke> ->
                            val locked = currentAnchorFrame.isLocked
                            val wrapped = finished.map { AnchoredFaceStroke(it, locked) }
                            pendingStrokes = pendingStrokes + wrapped
                            viewModel.onStrokesFinished(finished, anchoredToFace = locked)
                        },
                    )
                }
            }

            // Status pill showing whether strokes lock to the tracked face or draw freely
            Surface(
                modifier = Modifier
                    .align(Alignment.TopStart)
                    .padding(top = 64.dp, start = 16.dp),
                shape = RoundedCornerShape(20.dp),
                color = MaterialTheme.colorScheme.surfaceContainerHigh.copy(alpha = 0.85f),
            ) {
                Row(
                    modifier = Modifier.padding(horizontal = 12.dp, vertical = 6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Icon(
                        imageVector = Icons.Default.Face,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                        tint = if (anchorFrame.isLocked) {
                            MaterialTheme.colorScheme.primary
                        } else {
                            MaterialTheme.colorScheme.onSurfaceVariant
                        },
                    )
                    Text(
                        text = when {
                            !uiState.useFaceAnchor -> "Free canvas"
                            anchorFrame.isLocked -> "Face-locked (Ink AR)"
                            else -> "Center a face to lock"
                        },
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }

            // Compact bottom Material 3 Face Paint toolbar
            AnimatedVisibility(
                visible = uiState.isToolbarVisible,
                enter = fadeIn() + slideInVertically { it },
                exit = fadeOut() + slideOutVertically { it },
                modifier = Modifier
                    .align(Alignment.BottomCenter)
                    .navigationBarsPadding()
                    .padding(horizontal = 12.dp, vertical = 104.dp),
            ) {
                FacePaintToolbar(
                    uiState = uiState,
                    onSelectTool = viewModel::selectTool,
                    onSelectColor = viewModel::selectColor,
                    onBrushSizeChange = viewModel::updateBrushSize,
                    onToggleEraser = { viewModel.setEraserMode(!uiState.isEraserMode) },
                    onToggleFaceAnchor = {
                        viewModel.toggleFaceAnchor()
                        anchorModeEpoch++
                    },
                    onUndo = viewModel::undo,
                    onRedo = viewModel::redo,
                    onClear = viewModel::clearAll,
                    onClose = onClose,
                )
            }
        }
    }
}

@Composable
private fun FacePaintToolbar(
    uiState: FacePaintUiState,
    onSelectTool: (FacePaintTool) -> Unit,
    onSelectColor: (Color) -> Unit,
    onBrushSizeChange: (Float) -> Unit,
    onToggleEraser: () -> Unit,
    onToggleFaceAnchor: () -> Unit,
    onUndo: () -> Unit,
    onRedo: () -> Unit,
    onClear: () -> Unit,
    onClose: () -> Unit,
) {
    Surface(
        shape = RoundedCornerShape(24.dp),
        color = MaterialTheme.colorScheme.surfaceContainerHighest.copy(alpha = 0.92f),
        tonalElevation = 6.dp,
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 12.dp, vertical = 8.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            // Row 1: Brush tools + Eraser + Face-lock + Close
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                FacePaintTool.entries.forEach { tool ->
                    FilterChip(
                        selected = !uiState.isEraserMode && uiState.activeTool == tool,
                        onClick = { onSelectTool(tool) },
                        label = { Text(tool.label, style = MaterialTheme.typography.labelSmall) },
                    )
                }
                FilterChip(
                    selected = uiState.isEraserMode,
                    onClick = onToggleEraser,
                    label = { Text("Erase", style = MaterialTheme.typography.labelSmall) },
                )
                Spacer(modifier = Modifier.weight(1f))
                IconButton(onClick = onClose, modifier = Modifier.size(32.dp)) {
                    Icon(
                        imageVector = Icons.Default.Close,
                        contentDescription = "Exit Face Paint",
                        modifier = Modifier.size(18.dp),
                    )
                }
            }

            // Row 2: Color swatches + Undo/Redo/Clear/Face-Lock
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                FacePaintBrushes.palette.forEach { swatch ->
                    val selected = swatch == uiState.activeColor && !uiState.isEraserMode
                    Box(
                        modifier = Modifier
                            .size(26.dp)
                            .clip(CircleShape)
                            .background(swatch)
                            .border(
                                width = if (selected) 2.5.dp else 1.dp,
                                color = if (selected) {
                                    MaterialTheme.colorScheme.primary
                                } else {
                                    Color.White.copy(alpha = 0.6f)
                                },
                                shape = CircleShape,
                            )
                            .clickable { onSelectColor(swatch) },
                    )
                }
                Spacer(modifier = Modifier.weight(1f))
                IconButton(onClick = onToggleFaceAnchor, modifier = Modifier.size(32.dp)) {
                    Icon(
                        imageVector = Icons.Default.Face,
                        contentDescription = "Toggle Face Anchor Lock",
                        tint = if (uiState.useFaceAnchor) {
                            MaterialTheme.colorScheme.primary
                        } else {
                            MaterialTheme.colorScheme.onSurfaceVariant
                        },
                        modifier = Modifier.size(18.dp),
                    )
                }
                IconButton(
                    onClick = onUndo,
                    enabled = uiState.canUndo,
                    modifier = Modifier.size(32.dp),
                ) {
                    Icon(
                        imageVector = Icons.AutoMirrored.Filled.ArrowBack,
                        contentDescription = "Undo Stroke",
                        modifier = Modifier.size(18.dp),
                    )
                }
                IconButton(
                    onClick = onRedo,
                    enabled = uiState.canRedo,
                    modifier = Modifier.size(32.dp),
                ) {
                    Icon(
                        imageVector = Icons.AutoMirrored.Filled.ArrowForward,
                        contentDescription = "Redo Stroke",
                        modifier = Modifier.size(18.dp),
                    )
                }
                IconButton(
                    onClick = onClear,
                    enabled = uiState.strokes.isNotEmpty(),
                    modifier = Modifier.size(32.dp),
                ) {
                    Icon(
                        imageVector = Icons.Default.Delete,
                        contentDescription = "Clear Face Paint",
                        modifier = Modifier.size(18.dp),
                    )
                }
            }

            // Row 3: Brush size slider
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = "Size ${uiState.brushSize.toInt()}",
                    style = MaterialTheme.typography.labelSmall,
                )
                Spacer(modifier = Modifier.width(8.dp))
                Slider(
                    value = uiState.brushSize,
                    onValueChange = onBrushSizeChange,
                    valueRange = FacePaintBrushes.MIN_SIZE..FacePaintBrushes.MAX_SIZE,
                    modifier = Modifier.weight(1f),
                )
            }
        }
    }
}
