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
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.State
import androidx.compose.runtime.getValue
import androidx.compose.runtime.key
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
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
import androidx.ink.brush.Brush
import androidx.ink.rendering.android.canvas.CanvasStrokeRenderer
import androidx.ink.strokes.Stroke
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.example.detectionexample.config.OverlayViewConfig
import com.example.detectionexample.facemesh.FaceMeshRaycaster
import com.example.detectionexample.facemesh.FaceMeshTopology
import com.example.detectionexample.models.FaceMeshFrame
import com.example.detectionexample.models.TrackedRecognition
import com.example.detectionexample.vulkan.NativeVisionBridge

/**
 * Live AR Face Painting overlay powered by Jetpack Ink (`androidx.ink:1.1.0-alpha14`):
 * - **3D PBR Mesh UV mode** (analogous to Apple's `RealityKit` + `PencilKit` sample):
 *   Uses MediaPipe's 468-vertex 3D face mesh + `FaceMeshRaycaster` barycentric UV hit testing,
 *   dirty-only 512x512 offscreen Ink texture rendering ([FacePaintUvTextureRenderer]), and
 *   Vulkan 1.3 Cook-Torrance GGX PBR + tangent-space sparkle normal map shading!
 *   Optionally opens a floating **2D UV Pad** using low-latency `InProgressStrokes`.
 * - **2D Face-locked / Free Canvas modes**:
 *   Uses `InProgressStrokes` + synchronous `pendingStrokes` handoff + `BlendMode.Multiply`
 *   highlighter compositing directly over the preview.
 */
@Composable
fun FacePaintOverlay(
    trackedObjectsState: State<List<TrackedRecognition>>,
    faceMeshState: State<FaceMeshFrame?>,
    viewModel: FacePaintViewModel,
    onClose: () -> Unit,
    modifier: Modifier = Modifier,
    mirrorX: Boolean = false,
) {
    val context = LocalContext.current
    val textureStore = remember(context) { FacePaintTextureStore(context) }
    val uvTextureRenderer = remember(textureStore) { FacePaintUvTextureRenderer(textureStore) }
    val pbrSupported = remember { NativeVisionBridge.isFaceMeshPbrSupported() }

    DisposableEffect(uvTextureRenderer) {
        uvTextureRenderer.uploadNormalMapIfNeeded()
        onDispose {
            uvTextureRenderer.release()
        }
    }

    CompositionLocalProvider(LocalFacePaintTextureStore provides textureStore) {
        val uiState by viewModel.uiState.collectAsStateWithLifecycle()
        val cacheGen by textureStore.generation.collectAsStateWithLifecycle()
        val renderer = remember(textureStore, cacheGen) {
            CanvasStrokeRenderer.create(textureStore)
        }

        // Dirty-only offscreen Ink -> Vulkan PBR albedo upload, throttled to ~60 Hz while dragging
        // and flushed immediately when the drag ends / undo / redo / clear / UV pad finishes.
        var isUvDragging by remember { mutableStateOf(false) }
        var lastUvUploadMs by remember { mutableLongStateOf(0L) }
        var lastUploadedKey by remember { mutableStateOf<Pair<Long, PaintSpaceMode>?>(null) }
        LaunchedEffect(uiState.uvTextureVersion, uiState.spaceMode, isUvDragging) {
            if (!uiState.use3dMeshPbr) return@LaunchedEffect
            val uploadKey = uiState.uvTextureVersion to uiState.spaceMode
            if (uploadKey == lastUploadedKey) return@LaunchedEffect
            if (isUvDragging) {
                val remaining = 16L - (android.os.SystemClock.elapsedRealtime() - lastUvUploadMs)
                if (remaining > 0L) {
                    kotlinx.coroutines.delay(remaining)
                }
            }
            uvTextureRenderer.renderAndUpload(uiState.uvStrokes)
            lastUvUploadMs = android.os.SystemClock.elapsedRealtime()
            lastUploadedKey = uploadKey
        }

        var canvasSize by remember { mutableStateOf(IntSize.Zero) }
        val trackedFaces = trackedObjectsState.value
        val currentMesh by rememberUpdatedState(faceMeshState.value)

        val anchorFrame = remember(trackedFaces, canvasSize, uiState.spaceMode, mirrorX) {
            if (!uiState.useFaceAnchor || canvasSize.width == 0 || canvasSize.height == 0) {
                FaceAnchorFrame.UNLOCKED
            } else {
                val frameToCanvas = OverlayViewConfig.getTransformationMatrix(
                    canvasSize.width.toFloat(),
                    canvasSize.height.toFloat(),
                    mirrorX = mirrorX,
                )
                FaceAnchorFrame.fromTrackedFace(trackedFaces.firstOrNull(), frameToCanvas)
            }
        }
        val currentAnchorFrame by rememberUpdatedState(anchorFrame)
        val is3dActive = uiState.use3dMeshPbr && pbrSupported

        // Holds newly finished 2D strokes synchronously for 1 frame before StateFlow updates.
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

        val dry2dStrokes = remember(uiState.strokes, pendingStrokes) {
            val base = uiState.strokes.filterNot { it.inUvSpace }
            if (pendingStrokes.isEmpty()) {
                base
            } else {
                base + pendingStrokes.filter { pending ->
                    !pending.inUvSpace && base.none { it.stroke === pending.stroke }
                }
            }
        }

        var anchorModeEpoch by remember { mutableIntStateOf(0) }
        val identityAndroidMatrix = remember { AndroidMatrix() }
        val faceToScreenAndroidMatrix = remember { AndroidMatrix() }
        val identityComposeMatrix = remember { ComposeMatrix() }
        val multiplyPaint = remember { Paint().apply { blendMode = BlendMode.Multiply } }
        val srcOverPaint = remember { Paint().apply { blendMode = BlendMode.SrcOver } }

        val pointerToWorld = if (uiState.useFaceAnchor && anchorFrame.isLocked) {
            anchorFrame.toScreenToFaceComposeMatrix()
        } else {
            identityComposeMatrix
        }
        val strokeToWorld = if (uiState.useFaceAnchor && anchorFrame.isLocked) {
            anchorFrame.toFaceToScreenComposeMatrix()
        } else {
            identityComposeMatrix
        }

        Box(
            modifier = modifier
                .fillMaxSize()
                .onSizeChanged { canvasSize = it },
        ) {
            if (is3dActive) {
                // Direct 3D face raycast painting/erasing on the live camera surface
                if (!uiState.isUvPadVisible) {
                    Box(
                        modifier = Modifier
                            .fillMaxSize()
                            .pointerInput(uiState.isEraserMode, canvasSize, mirrorX) {
                                detectDragGestures(
                                    onDragStart = { startOffset ->
                                        val mesh = currentMesh ?: return@detectDragGestures
                                        isUvDragging = true
                                        val (nx, ny) = FaceMeshRaycaster.viewPixelToNormalized(
                                            sx = startOffset.x,
                                            sy = startOffset.y,
                                            viewWidth = canvasSize.width.toFloat(),
                                            viewHeight = canvasSize.height.toFloat(),
                                            imageWidth = mesh.imageWidth.toFloat(),
                                            imageHeight = mesh.imageHeight.toFloat(),
                                            mirrorX = mirrorX,
                                        )
                                        val hit = FaceMeshRaycaster.normalizedToUv(mesh, nx, ny)
                                        if (hit != null) {
                                            if (uiState.isEraserMode) {
                                                viewModel.startErase()
                                                viewModel.eraseUvAt(hit.u, hit.v)
                                            } else {
                                                viewModel.startUvRaycastStroke(hit.u, hit.v)
                                            }
                                        }
                                    },
                                    onDragEnd = {
                                        isUvDragging = false
                                        if (uiState.isEraserMode) viewModel.endErase()
                                        else viewModel.endUvRaycastStroke()
                                    },
                                    onDragCancel = {
                                        isUvDragging = false
                                        if (uiState.isEraserMode) viewModel.endErase()
                                        else viewModel.endUvRaycastStroke()
                                    },
                                    onDrag = { change, _ ->
                                        val mesh = currentMesh ?: return@detectDragGestures
                                        val (nx, ny) = FaceMeshRaycaster.viewPixelToNormalized(
                                            sx = change.position.x,
                                            sy = change.position.y,
                                            viewWidth = canvasSize.width.toFloat(),
                                            viewHeight = canvasSize.height.toFloat(),
                                            imageWidth = mesh.imageWidth.toFloat(),
                                            imageHeight = mesh.imageHeight.toFloat(),
                                            mirrorX = mirrorX,
                                        )
                                        val hit = FaceMeshRaycaster.normalizedToUv(mesh, nx, ny)
                                        if (hit != null) {
                                            if (uiState.isEraserMode) {
                                                viewModel.eraseUvAt(hit.u, hit.v)
                                            } else {
                                                viewModel.appendUvRaycastPoint(hit.u, hit.v)
                                            }
                                            change.consume()
                                        }
                                    },
                                )
                            },
                    )
                } else {
                    // Floating 2D UV Pad (Android counterpart to Apple's side-by-side PKCanvasView)
                    UvPaintPad(
                        uvStrokes = uiState.uvStrokes,
                        renderer = renderer,
                        textureStore = textureStore,
                        cacheGen = cacheGen,
                        currentBrush = viewModel.currentBrush(),
                        getNextBrush = viewModel::currentBrush,
                        isEraserMode = uiState.isEraserMode,
                        onStrokesFinished = { strokes ->
                            viewModel.onStrokesFinished(strokes, anchoredToFace = true, inUvSpace = true)
                        },
                        onEraseStart = viewModel::startErase,
                        onEraseEnd = viewModel::endErase,
                        onEraseUv = viewModel::eraseUvAt,
                        modifier = Modifier
                            .align(Alignment.TopEnd)
                            .padding(top = 104.dp, end = 16.dp)
                            .size(200.dp),
                    )
                }
            } else {
                // Layer 1: Dry 2D ink rendered over CameraX preview
                Canvas(modifier = Modifier.fillMaxSize()) {
                    val nativeCanvas = drawContext.canvas.nativeCanvas
                    val bounds = drawContext.size.toRect()
                    val faceMatrix = if (anchorFrame.isLocked) {
                        anchorFrame.toFaceToScreenAndroidMatrix(faceToScreenAndroidMatrix)
                    } else {
                        null
                    }

                    dry2dStrokes.fastForEach { anchored ->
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

                // Layer 2: Eraser drag OR low-latency wet ink (InProgressStrokes)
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
                                val locked = uiState.useFaceAnchor && currentAnchorFrame.isLocked
                                val wrapped = finished.map { AnchoredFaceStroke(it, locked, inUvSpace = false) }
                                pendingStrokes = pendingStrokes + wrapped
                                viewModel.onStrokesFinished(finished, anchoredToFace = locked, inUvSpace = false)
                            },
                        )
                    }
                }
            }

            // Status pill showing active mode + 3D mesh / 2D lock status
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
                        tint = if (currentMesh != null || anchorFrame.isLocked) {
                            MaterialTheme.colorScheme.primary
                        } else {
                            MaterialTheme.colorScheme.onSurfaceVariant
                        },
                    )
                    Text(
                        text = when {
                            uiState.use3dMeshPbr && !pbrSupported -> "3D PBR unavailable -> 2D Ink"
                            uiState.use3dMeshPbr && currentMesh != null -> "3D Mesh UV + Vulkan PBR (468 pts)"
                            uiState.use3dMeshPbr -> "Center face for 3D Mesh UV"
                            uiState.useFaceAnchor && anchorFrame.isLocked -> "Face-locked 2D (Ink AR)"
                            uiState.useFaceAnchor -> "Center a face to lock"
                            else -> "Free canvas"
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
                    onPbrChange = viewModel::updatePbrMaterial,
                    onToggleEraser = { viewModel.setEraserMode(!uiState.isEraserMode) },
                    onCycleSpaceMode = {
                        viewModel.cycleSpaceMode()
                        anchorModeEpoch++
                    },
                    onToggleUvPad = viewModel::toggleUvPad,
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
private fun UvPaintPad(
    uvStrokes: List<Stroke>,
    renderer: CanvasStrokeRenderer,
    textureStore: FacePaintTextureStore,
    cacheGen: Int,
    currentBrush: Brush,
    getNextBrush: () -> Brush,
    isEraserMode: Boolean,
    onStrokesFinished: (List<Stroke>) -> Unit,
    onEraseStart: () -> Unit,
    onEraseEnd: () -> Unit,
    onEraseUv: (Float, Float) -> Unit,
    modifier: Modifier = Modifier,
) {
    var padSize by remember { mutableStateOf(IntSize.Zero) }
    val uvPadMatrix = remember { AndroidMatrix() }
    val texSize = FacePaintUvTextureRenderer.UV_TEXTURE_SIZE.toFloat()

    Surface(
        modifier = modifier.onSizeChanged { padSize = it },
        shape = RoundedCornerShape(16.dp),
        color = Color(0xCC121418),
        tonalElevation = 8.dp,
    ) {
        Box(modifier = Modifier.fillMaxSize()) {
            // Subtle canonical face UV wireframe guide + current dry UV strokes
            Canvas(modifier = Modifier.fillMaxSize()) {
                val scaleX = size.width / texSize
                val scaleY = size.height / texSize
                val guideColor = Color.White.copy(alpha = 0.14f)
                val uvs = FaceMeshTopology.uvs
                val idx = FaceMeshTopology.indices
                for (t in 0 until FaceMeshTopology.TRIANGLE_COUNT step 4) {
                    val i0 = idx[t * 3] * 2
                    val i1 = idx[t * 3 + 1] * 2
                    val p0 = Offset(uvs[i0] * size.width, uvs[i0 + 1] * size.height)
                    val p1 = Offset(uvs[i1] * size.width, uvs[i1 + 1] * size.height)
                    drawLine(guideColor, p0, p1, strokeWidth = 1f)
                }

                uvPadMatrix.setScale(scaleX, scaleY)
                val nativeCanvas = drawContext.canvas.nativeCanvas
                uvStrokes.fastForEach { stroke ->
                    nativeCanvas.withSave {
                        renderer.draw(canvas = this, stroke = stroke, strokeToScreenTransform = uvPadMatrix)
                    }
                }
            }

            if (isEraserMode) {
                Box(
                    modifier = Modifier
                        .fillMaxSize()
                        .pointerInput(padSize) {
                            detectDragGestures(
                                onDragStart = { onEraseStart() },
                                onDragEnd = { onEraseEnd() },
                                onDragCancel = { onEraseEnd() },
                                onDrag = { change, _ ->
                                    if (padSize.width > 0 && padSize.height > 0) {
                                        onEraseUv(
                                            (change.position.x / padSize.width).coerceIn(0f, 1f),
                                            (change.position.y / padSize.height).coerceIn(0f, 1f),
                                        )
                                        change.consume()
                                    }
                                },
                            )
                        },
                )
            } else if (padSize.width > 0 && padSize.height > 0) {
                val padToUv = remember(padSize) {
                    ComposeMatrix().apply {
                        scale(x = texSize / padSize.width, y = texSize / padSize.height)
                    }
                }
                val uvToPad = remember(padSize) {
                    ComposeMatrix().apply {
                        scale(x = padSize.width / texSize, y = padSize.height / texSize)
                    }
                }
                key(cacheGen, padSize) {
                    InProgressStrokes(
                        defaultBrush = currentBrush,
                        nextBrush = getNextBrush,
                        pointerEventToWorldTransform = padToUv,
                        strokeToWorldTransform = uvToPad,
                        textureBitmapStore = textureStore,
                        onStrokesFinished = onStrokesFinished,
                    )
                }
            }

            Text(
                text = "UV 2D Pad",
                style = MaterialTheme.typography.labelSmall,
                color = Color.White.copy(alpha = 0.8f),
                modifier = Modifier
                    .align(Alignment.BottomCenter)
                    .padding(bottom = 4.dp),
            )
        }
    }
}

@Composable
private fun FacePaintToolbar(
    uiState: FacePaintUiState,
    onSelectTool: (FacePaintTool) -> Unit,
    onSelectColor: (Color) -> Unit,
    onBrushSizeChange: (Float) -> Unit,
    onPbrChange: (Float, Float) -> Unit,
    onToggleEraser: () -> Unit,
    onCycleSpaceMode: () -> Unit,
    onToggleUvPad: () -> Unit,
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
            // Row 1: Brush tools + Eraser + Mode chip + UV Pad + Close
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(4.dp),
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

            // Row 2: Color swatches + Mode toggle + Undo/Redo/Clear
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                FacePaintBrushes.palette.forEach { swatch ->
                    val selected = swatch == uiState.activeColor && !uiState.isEraserMode
                    Box(
                        modifier = Modifier
                            .size(24.dp)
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
                FilterChip(
                    selected = uiState.use3dMeshPbr,
                    onClick = onCycleSpaceMode,
                    label = { Text(uiState.spaceMode.label, style = MaterialTheme.typography.labelSmall) },
                )
                if (uiState.use3dMeshPbr) {
                    FilterChip(
                        selected = uiState.isUvPadVisible,
                        onClick = onToggleUvPad,
                        label = { Text("UV", style = MaterialTheme.typography.labelSmall) },
                    )
                }
                IconButton(
                    onClick = onUndo,
                    enabled = uiState.canUndo,
                    modifier = Modifier.size(30.dp),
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
                    modifier = Modifier.size(30.dp),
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
                    modifier = Modifier.size(30.dp),
                ) {
                    Icon(
                        imageVector = Icons.Default.Delete,
                        contentDescription = "Clear Face Paint",
                        modifier = Modifier.size(18.dp),
                    )
                }
            }

            // Row 3: Size & (in 3D PBR mode) Metallic/Sparkle sliders
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = "Size ${uiState.brushSize.toInt()}",
                    style = MaterialTheme.typography.labelSmall,
                )
                Spacer(modifier = Modifier.width(6.dp))
                Slider(
                    value = uiState.brushSize,
                    onValueChange = onBrushSizeChange,
                    valueRange = FacePaintBrushes.MIN_SIZE..FacePaintBrushes.MAX_SIZE,
                    modifier = Modifier.weight(1f),
                )
                if (uiState.use3dMeshPbr) {
                    Spacer(modifier = Modifier.width(8.dp))
                    Text(
                        text = "Sparkle ${(uiState.sparkleStrength * 100).toInt()}%",
                        style = MaterialTheme.typography.labelSmall,
                    )
                    Spacer(modifier = Modifier.width(6.dp))
                    Slider(
                        value = uiState.sparkleStrength,
                        onValueChange = { onPbrChange(uiState.metallic, it) },
                        valueRange = 0f..2f,
                        modifier = Modifier.weight(1f),
                    )
                }
            }
        }
    }
}
