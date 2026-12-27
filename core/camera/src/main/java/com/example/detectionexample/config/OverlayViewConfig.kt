package com.example.detectionexample.config

import android.content.Context
import android.graphics.Matrix
import android.util.TypedValue

object OverlayViewConfig {

    val boxPaint = android.graphics.Paint().apply {
        style = android.graphics.Paint.Style.STROKE
        strokeWidth = 3.0f
        strokeCap = android.graphics.Paint.Cap.ROUND
        strokeJoin = android.graphics.Paint.Join.ROUND
        strokeMiter = 100f
    }

    val rectTextBox = android.graphics.Paint(boxPaint).apply {
        style = android.graphics.Paint.Style.FILL
        alpha = 160
    }

    private var frameWidth = 0
    private var frameHeight = 0
    private var sensorOrientation = 0f

    // BorderedText
    val interiorPaint: android.graphics.Paint = android.graphics.Paint().apply {
        color = android.graphics.Color.WHITE
        style = android.graphics.Paint.Style.FILL
        isAntiAlias = false
        alpha = 255
    }

    val exteriorPaint: android.graphics.Paint = android.graphics.Paint().apply {
        color = android.graphics.Color.BLACK
        style = android.graphics.Paint.Style.FILL_AND_STROKE
        strokeWidth = textSize / 8
        isAntiAlias = false
        alpha = 255
    }

    private const val SENSOR_ORIENTATION_90 = 90
    private const val SENSOR_ORIENTATION_270 = 270
    private const val STROKE_WIDTH_FACTOR = 8f

    fun setFrameConfiguration(
        width: Int,
        height: Int,
        sensorOrientation: Int
    ) {
        this.sensorOrientation = sensorOrientation.toFloat()
        val isRotated = sensorOrientation == SENSOR_ORIENTATION_90 ||
            sensorOrientation == SENSOR_ORIENTATION_270
        if (isRotated) {
            frameWidth = height
            frameHeight = width
        } else {
            frameWidth = width
            frameHeight = height
        }
    }

    private const val TEXT_SIZE_DIP = 18f

    const val LANDMARK_RADIUS_SIZE = 3f

    fun setContextToFixTextSize(context: Context) {
        val textSize = TypedValue.applyDimension(
            TypedValue.COMPLEX_UNIT_DIP,
            TEXT_SIZE_DIP,
            context.resources.displayMetrics
        )
        interiorPaint.textSize = textSize
        exteriorPaint.textSize = textSize
        exteriorPaint.strokeWidth = textSize / STROKE_WIDTH_FACTOR
    }

    /**
     * Returns a transformation matrix mapping un-mirrored upright frame coordinates into canvas
     * coordinates. Applies horizontal mirroring only for display when [mirrorX] is true.
     */
    fun getTransformationMatrix(
        screenWidth: Float,
        screenHeight: Float,
        mirrorX: Boolean = false
    ): Matrix {
        val matrix = Matrix()
        if (frameWidth <= 0 || frameHeight <= 0 || screenWidth <= 0f || screenHeight <= 0f) {
            return matrix
        }
        val scaleFactorX = screenWidth / frameWidth.toFloat()
        val scaleFactorY = screenHeight / frameHeight.toFloat()
        if (mirrorX) {
            matrix.setScale(-scaleFactorX, scaleFactorY)
            matrix.postTranslate(screenWidth, 0f)
        } else {
            matrix.setScale(scaleFactorX, scaleFactorY)
        }
        return matrix
    }
}
