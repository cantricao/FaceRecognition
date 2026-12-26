package com.example.detectionexample.worker

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Matrix
import android.graphics.Paint
import android.provider.MediaStore
import android.util.Log
import androidx.core.net.toUri
import androidx.hilt.work.HiltWorker
import androidx.work.CoroutineWorker
import androidx.work.ForegroundInfo
import androidx.work.WorkerParameters
import com.example.detectionexample.R
import com.example.detectionexample.config.CameraConfig
import com.example.detectionexample.config.Util
import com.example.detectionexample.config.Util.createNotification
import com.example.detectionexample.models.TrackedRecognition
import dagger.assisted.Assisted
import dagger.assisted.AssistedInject
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.Json
import java.io.IOException

@HiltWorker
class SaveImageWorker @AssistedInject constructor(
    @Assisted appContext: Context,
    @Assisted workerParams: WorkerParameters,
) : CoroutineWorker(appContext, workerParams) {

    companion object {
        const val NOTIFICATION_ID = 1
        private const val TAG = "SaveImageWorker"
        private const val JPEG_QUALITY = 95
    }

    override suspend fun getForegroundInfo(): ForegroundInfo {
        return ForegroundInfo(
            NOTIFICATION_ID,
            createNotification(
                applicationContext,
                id,
                applicationContext.getString(R.string.notification_title_filtering_image)
            )
        )
    }

    override suspend fun doWork(): Result = withContext(Dispatchers.IO) {
        try {
            val uriString = inputData.getString(CameraConfig.KEY_CAPTURE_IMAGE)
                ?: return@withContext Result.failure()
            val uri = uriString.toUri()
            val json = inputData.getString(CameraConfig.KEY_CAPTURE_TRACKER_OBJECT)
            val trackedObjectsState = json?.let {
                Json.decodeFromString<List<TrackedRecognition>>(it)
            } ?: return@withContext Result.failure()

            val orientationColumn = arrayOf(MediaStore.Images.Media.ORIENTATION)
            val matrix = Matrix()
            applicationContext.contentResolver.query(uri, orientationColumn, null, null, null)?.use { cur ->
                if (cur.moveToFirst()) {
                    val orientation = cur.getInt(cur.getColumnIndexOrThrow(orientationColumn[0]))
                    matrix.postRotate(orientation.toFloat())
                }
            }

            val capturedBitmap = Util.getBitmap(applicationContext, uri)
            val rotatedBitmap = Bitmap.createBitmap(
                capturedBitmap,
                0,
                0,
                capturedBitmap.width,
                capturedBitmap.height,
                matrix,
                false
            )
            var overlayBitmap: Bitmap? = null
            try {
                val canvas = Canvas(rotatedBitmap)
                overlayBitmap = Util.drawBitmapOverlay(
                    trackedObjectsState,
                    rotatedBitmap.width,
                    rotatedBitmap.height
                )
                canvas.drawBitmap(overlayBitmap, Matrix(), Paint(Paint.FILTER_BITMAP_FLAG))
                applicationContext.contentResolver.openOutputStream(uri)?.use { bitmapByteArray ->
                    rotatedBitmap.compress(Bitmap.CompressFormat.JPEG, JPEG_QUALITY, bitmapByteArray)
                } ?: return@withContext Result.failure()
                Result.success()
            } finally {
                overlayBitmap?.recycle()
                if (rotatedBitmap !== capturedBitmap) {
                    rotatedBitmap.recycle()
                }
                capturedBitmap.recycle()
            }
        } catch (ioe: IOException) {
            Log.e(TAG, "I/O error saving filtered image", ioe)
            Result.failure()
        } catch (ise: IllegalStateException) {
            Log.e(TAG, "Illegal state saving filtered image", ise)
            Result.failure()
        }
    }
}
