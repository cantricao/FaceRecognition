package com.example.detectionexample

import android.app.Application
import android.util.Log
import androidx.camera.camera2.Camera2Config
import androidx.camera.core.CameraXConfig
import androidx.hilt.work.HiltWorkerFactory
import androidx.work.Configuration
import com.example.detectionexample.firebaseai.FirebaseAiLogicManager
import com.example.detectionexample.litert.LiteRtEnvironment
import dagger.hilt.android.HiltAndroidApp
import java.util.concurrent.Executors
import javax.inject.Inject

@HiltAndroidApp
class MainApplication : Application(), CameraXConfig.Provider, Configuration.Provider {

    @Inject
    lateinit var workerFactory: HiltWorkerFactory

    @Inject
    lateinit var firebaseAiLogicManager: FirebaseAiLogicManager

    override fun onCreate() {
        super.onCreate()
        LiteRtEnvironment.initialize(this)
        firebaseAiLogicManager.initializeIfConfigured()
        // Play Engage dynamic receiver registration (required in addition to static manifest declaration)
        com.example.detectionexample.engage.EngageBroadcastReceiver.register(this)
        com.example.detectionexample.engage.EngagePublisher.publishPeriodically(
            this,
            com.example.detectionexample.engage.Constants.PUBLISH_TYPE_RECOMMENDATIONS
        )
    }

    override fun getCameraXConfig(): CameraXConfig {
        return CameraXConfig.Builder.fromConfig(Camera2Config.defaultConfig())
            .setMinimumLoggingLevel(Log.ERROR).build()
    }

    private val workExecutor by lazy {
        Executors.newFixedThreadPool(
            Runtime.getRuntime().availableProcessors().coerceIn(2, 4)
        )
    }

    override val workManagerConfiguration: Configuration
        get() = Configuration.Builder()
            .setExecutor(workExecutor)
            .setMinimumLoggingLevel(if (BuildConfig.DEBUG) Log.VERBOSE else Log.INFO)
            .setWorkerFactory(workerFactory)
            .build()
}
