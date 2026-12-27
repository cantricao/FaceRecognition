package com.example.detectionexample.facepaint

import androidx.compose.ui.graphics.Color
import androidx.ink.brush.Brush
import androidx.ink.brush.BrushBehavior
import androidx.ink.brush.BrushCoat
import androidx.ink.brush.BrushFamily
import androidx.ink.brush.BrushPaint
import androidx.ink.brush.BrushTip
import androidx.ink.brush.SelfOverlap
import androidx.ink.brush.StockBrushes
import androidx.ink.brush.behavior.DampingNode
import androidx.ink.brush.behavior.NoiseNode
import androidx.ink.brush.behavior.OutOfRange
import androidx.ink.brush.behavior.ProgressDomain
import androidx.ink.brush.behavior.SourceNode
import androidx.ink.brush.behavior.TargetNode
import androidx.ink.brush.compose.composeColor
import androidx.ink.brush.compose.copyWithComposeColor
import androidx.ink.brush.compose.createWithComposeColor

enum class FacePaintTool(val label: String) {
    SPARKLY("Sparkly"),
    PRESSURE_PEN("Pen"),
    MARKER("Marker"),
    HIGHLIGHTER("Glow"),
}

/**
 * Brush definitions following Jetpack Ink 1.1.0-alpha14 best practices (`ink-app-builder` and
 * `ink-custom-brush-builder`):
 * - [sparklyPaintFamily] mirrors Apple's AR FacePainting metallic/sparkly brush using a tiled
 *   glitter texture with `BlendMode.MODULATE`, `SlidingWindowModel` smoothing, and dynamic
 *   pressure/tilt/noise `BrushBehavior` node graphs.
 * - Stock brushes explicitly pin `StockBrushes` factories and preserve highlighter translucency.
 */
object FacePaintBrushes {
    const val DEFAULT_SIZE = 14f
    const val MIN_SIZE = 4f
    const val MAX_SIZE = 32f
    const val DEFAULT_EPSILON = 0.1f
    const val HIGHLIGHTER_ALPHA = 0.32f

    val palette: List<Color> = listOf(
        Color(0xFF00E5A5), // Neon mint (matches face box accent)
        Color(0xFFFF4D8D), // Rose shimmer
        Color(0xFFFFD54F), // Gold sparkle
        Color(0xFF53B6FF), // Cyan metallic
        Color(0xFFB388FF), // Soft violet
        Color(0xFFFFFFFF), // Pearl white
        Color(0xFF1A1A1A), // Eyeliner black
    )

    val sparklyPaintFamily: BrushFamily by lazy { createSparklyPaintFamily() }

    private fun smoothedBehavior(
        source: SourceNode.Source,
        sourceStart: Float,
        sourceEnd: Float,
        target: TargetNode.Target,
        targetStart: Float,
        targetEnd: Float,
        dampingSeconds: Float,
        outOfRange: OutOfRange = OutOfRange.CLAMP,
    ): BrushBehavior = BrushBehavior(
        terminalNode = TargetNode(
            target = target,
            targetModifierRangeStart = targetStart,
            targetModifierRangeEnd = targetEnd,
            input = DampingNode(
                dampOver = ProgressDomain.TIME_IN_SECONDS,
                strength = dampingSeconds,
                input = SourceNode(
                    source = source,
                    sourceValueRangeStart = sourceStart,
                    sourceValueRangeEnd = sourceEnd,
                    sourceOutOfRangeBehavior = outOfRange,
                ),
            ),
        ),
    )

    private fun createSparklyPaintFamily(): BrushFamily {
        val metallicCoat = BrushCoat(
            tip = BrushTip(
                scaleX = 1.0f,
                scaleY = 0.92f,
                cornerRounding = 1.0f,
                behaviors = listOf(
                    smoothedBehavior(
                        source = SourceNode.Source.NORMALIZED_PRESSURE,
                        sourceStart = 0f,
                        sourceEnd = 1f,
                        target = TargetNode.Target.SIZE_MULTIPLIER,
                        targetStart = 0.65f,
                        targetEnd = 1.55f,
                        dampingSeconds = 0.12f,
                    ),
                    smoothedBehavior(
                        source = SourceNode.Source.NORMALIZED_PRESSURE,
                        sourceStart = 0f,
                        sourceEnd = 1f,
                        target = TargetNode.Target.OPACITY_MULTIPLIER,
                        targetStart = 0.65f,
                        targetEnd = 1.0f,
                        dampingSeconds = 0.08f,
                    ),
                    smoothedBehavior(
                        source = SourceNode.Source.TILT_IN_RADIANS,
                        sourceStart = 0f,
                        sourceEnd = (Math.PI / 2).toFloat(),
                        target = TargetNode.Target.WIDTH_MULTIPLIER,
                        targetStart = 1.0f,
                        targetEnd = 1.65f,
                        dampingSeconds = 0.1f,
                    ),
                    BrushBehavior(
                        terminalNode = TargetNode(
                            target = TargetNode.Target.SIZE_MULTIPLIER,
                            targetModifierRangeStart = 0.92f,
                            targetModifierRangeEnd = 1.12f,
                            input = NoiseNode(
                                seed = 10074,
                                varyOver = ProgressDomain.DISTANCE_IN_CENTIMETERS,
                                basePeriod = 0.25f,
                            ),
                        ),
                    ),
                ),
            ),
            paint = BrushPaint(
                selfOverlap = SelfOverlap.ANY,
                textureLayers = listOf(
                    BrushPaint.TilingTexture(
                        clientTextureId = FacePaintTextureStore.SPARKLY_TEXTURE_ID,
                        sizeX = 1.0f,
                        sizeY = 1.0f,
                        sizeUnit = BrushPaint.TextureLayer.SizeUnit.BRUSH_SIZE,
                        blendMode = BrushPaint.TextureLayer.BlendMode.MODULATE,
                    ),
                ),
                colorFunctions = listOf(
                    BrushPaint.ColorFunction.OpacityMultiplier(0.95f),
                ),
            ),
        )

        return BrushFamily(
            coats = listOf(metallicCoat),
            inputModel = BrushFamily.InputModel.SlidingWindowModel(
                windowDurationMillis = 24L,
                upsamplingFrequencyHz = 180,
            ),
        )
    }

    fun familyFor(tool: FacePaintTool): BrushFamily = when (tool) {
        FacePaintTool.SPARKLY -> sparklyPaintFamily
        FacePaintTool.PRESSURE_PEN -> StockBrushes.pressurePen()
        FacePaintTool.MARKER -> StockBrushes.marker()
        FacePaintTool.HIGHLIGHTER -> StockBrushes.highlighter(selfOverlap = SelfOverlap.ANY)
    }

    fun isHighlighter(family: BrushFamily): Boolean =
        family == StockBrushes.highlighter(selfOverlap = SelfOverlap.ANY) ||
            family == StockBrushes.highlighter()

    fun createBrush(
        tool: FacePaintTool,
        color: Color,
        size: Float = DEFAULT_SIZE,
    ): Brush {
        val clampedSize = size.coerceIn(MIN_SIZE, MAX_SIZE)
        val clampedEpsilon = DEFAULT_EPSILON.coerceAtMost(clampedSize)
        val alpha = if (tool == FacePaintTool.HIGHLIGHTER) HIGHLIGHTER_ALPHA else 1f
        return Brush.createWithComposeColor(
            family = familyFor(tool),
            color = color.copy(alpha = alpha),
            size = clampedSize,
            epsilon = clampedEpsilon,
        )
    }

    fun switchTool(currentBrush: Brush, targetTool: FacePaintTool): Brush {
        val targetFamily = familyFor(targetTool)
        val baseColor = currentBrush.composeColor
        val adjustedColor = if (targetTool == FacePaintTool.HIGHLIGHTER) {
            baseColor.copy(alpha = HIGHLIGHTER_ALPHA)
        } else {
            baseColor.copy(alpha = 1f)
        }
        return currentBrush.copyWithComposeColor(
            color = adjustedColor,
            family = targetFamily,
        )
    }
}
