package com.example.detectionexample.litert

import android.content.Context
import android.system.Os
import android.util.Log
import com.example.detectionexample.vulkan.NativeVisionBridge
import com.google.ai.edge.litert.Environment
import com.google.ai.edge.litert.NpuCompatibilityChecker
import java.io.File

enum class NpuVendor {
    NONE,
    QUALCOMM,
    MEDIATEK,
    GOOGLE_TENSOR,
    SAMSUNG
}

object LiteRtEnvironment {
    private const val TAG = "LiteRtEnvironment"
    private const val CACHE_DIR_NAME = "litert_npu_cache"
    private const val DEFAULT_ADSP_DIRS = "/system/lib/rfsa/adsp;/system/vendor/lib/rfsa/adsp;/dsp"
    const val SAMSUNG_DISPATCH_LIB = "libLiteRtDispatch_Samsung.so"

    @Volatile
    private var initializedEnvironment: Environment? = null

    @Volatile
    var isInitialized: Boolean = false
        private set

    @Volatile
    var isQualcommNpuSupported: Boolean = false
        private set

    @Volatile
    var isMediaTekNpuSupported: Boolean = false
        private set

    @Volatile
    var isGoogleTensorNpuSupported: Boolean = false
        private set

    @Volatile
    var isSamsungNpuSupported: Boolean = false
        private set

    @Volatile
    var isSamsungDispatchBundled: Boolean = false
        private set

    @Volatile
    var primaryNpuVendor: NpuVendor = NpuVendor.NONE
        private set

    val isAnyNpuSupported: Boolean
        get() = primaryNpuVendor != NpuVendor.NONE

    @Volatile
    var nativeLibraryDir: String = ""
        private set

    @Volatile
    var compilerCacheDir: String = ""
        private set

    val environment: Environment
        get() = initializedEnvironment ?: synchronized(this) {
            initializedEnvironment ?: Environment.create().also { initializedEnvironment = it }
        }

    fun buildAdspLibraryPath(nativeLibDir: String): String {
        val trimmed = nativeLibDir.trim()
        return if (trimmed.isEmpty()) {
            DEFAULT_ADSP_DIRS
        } else {
            "$trimmed;$DEFAULT_ADSP_DIRS"
        }
    }

    fun resolvePrimaryNpuVendor(
        qualcommSupported: Boolean,
        mediatekSupported: Boolean,
        googleTensorSupported: Boolean,
        samsungSupported: Boolean,
        samsungDispatchBundled: Boolean
    ): NpuVendor = when {
        qualcommSupported -> NpuVendor.QUALCOMM
        mediatekSupported -> NpuVendor.MEDIATEK
        googleTensorSupported -> NpuVendor.GOOGLE_TENSOR
        samsungSupported && samsungDispatchBundled -> NpuVendor.SAMSUNG
        else -> NpuVendor.NONE
    }

    fun formatNpuStatusSummary(): String = buildString {
        append("primary=")
        append(primaryNpuVendor.name)
        append(", qualcomm=")
        append(isQualcommNpuSupported)
        append(", mediatek=")
        append(isMediaTekNpuSupported)
        append(", tensor=")
        append(isGoogleTensorNpuSupported)
        append(" (AOT-only)")
        append(", samsung=")
        append(isSamsungNpuSupported)
        append(" (dispatchBundled=")
        append(isSamsungDispatchBundled)
        append(")")
    }

    private fun checkVendorSupport(vendor: String, checker: () -> Boolean): Boolean =
        runCatching(checker).getOrElse { e ->
            Log.w(TAG, "$vendor NPU compatibility check unavailable: ${e.message}")
            false
        }

    fun initialize(context: Context) {
        if (isInitialized) return
        synchronized(this) {
            if (isInitialized) return
            val appContext = context.applicationContext ?: context
            val libDir = appContext.applicationInfo?.nativeLibraryDir.orEmpty()
            val cacheDir = runCatching {
                File(appContext.codeCacheDir, CACHE_DIR_NAME).apply { mkdirs() }.absolutePath
            }.getOrDefault("")

            nativeLibraryDir = libDir
            compilerCacheDir = cacheDir

            if (libDir.isNotEmpty()) {
                val adspPath = buildAdspLibraryPath(libDir)
                runCatching {
                    Os.setenv("ADSP_LIBRARY_PATH", adspPath, true)
                }.onFailure { e ->
                    Log.w(TAG, "Unable to set ADSP_LIBRARY_PATH: ${e.message}")
                }
            }

            NativeVisionBridge.configureQairtPaths(libDir, cacheDir)

            isQualcommNpuSupported = checkVendorSupport("Qualcomm") {
                NpuCompatibilityChecker.Qualcomm.isDeviceSupported()
            }
            isMediaTekNpuSupported = checkVendorSupport("MediaTek") {
                NpuCompatibilityChecker.Mediatek.isDeviceSupported()
            }
            isGoogleTensorNpuSupported = checkVendorSupport("GoogleTensor") {
                NpuCompatibilityChecker.GoogleTensor.isDeviceSupported()
            }
            isSamsungNpuSupported = checkVendorSupport("Samsung") {
                NpuCompatibilityChecker.Samsung.isDeviceSupported()
            }
            isSamsungDispatchBundled = libDir.isNotEmpty() &&
                runCatching { File(libDir, SAMSUNG_DISPATCH_LIB).exists() }.getOrDefault(false)

            primaryNpuVendor = resolvePrimaryNpuVendor(
                qualcommSupported = isQualcommNpuSupported,
                mediatekSupported = isMediaTekNpuSupported,
                googleTensorSupported = isGoogleTensorNpuSupported,
                samsungSupported = isSamsungNpuSupported,
                samsungDispatchBundled = isSamsungDispatchBundled
            )

            if (isSamsungNpuSupported && !isSamsungDispatchBundled) {
                Log.i(
                    TAG,
                    "Samsung Exynos NPU detected, but $SAMSUNG_DISPATCH_LIB is not bundled; " +
                        "falling back to GPU/CPU (see docs/samsung-npu-setup.md)."
                )
            }

            if (initializedEnvironment == null) {
                initializedEnvironment = runCatching {
                    val envOptions = buildMap {
                        if (libDir.isNotEmpty()) {
                            put(Environment.Option.CompilerPluginLibraryDir, libDir)
                            put(Environment.Option.DispatchLibraryDir, libDir)
                        }
                    }
                    Environment.create(appContext, envOptions, /* enableCompilerCache = */ true)
                }.recoverCatching { e ->
                    if (e is LinkageError) throw e
                    Log.w(
                        TAG,
                        "LiteRT NPU env init failed, falling back to default context env: ${e.message}"
                    )
                    Environment.create(appContext)
                }.recoverCatching { e ->
                    if (e is LinkageError) throw e
                    Log.w(TAG, "LiteRT context env init failed, falling back to bare env: ${e.message}")
                    Environment.create()
                }.onFailure { e ->
                    Log.w(TAG, "LiteRT Environment unavailable (expected on host JVM/Robolectric): ${e.message}")
                }.getOrNull()
            }

            isInitialized = true
            Log.i(
                TAG,
                "LiteRT multi-vendor NPU env ready (${formatNpuStatusSummary()}, libDir=$libDir, cacheDir=$cacheDir)"
            )
        }
    }
}
