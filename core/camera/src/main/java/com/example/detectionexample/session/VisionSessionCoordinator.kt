package com.example.detectionexample.session

import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

enum class VisionSessionMode {
    IDLE,
    LIVE_RECOGNITION,
    ENROLLMENT,
    AR_FACE_PAINT,
    VIDEO_AI,
}

/**
 * Cooperative cancellation handle for a single serialized vision/camera operation.
 * Inspired by Android HAL session cancellation guards: starting a newer session or cancelling
 * immediately invalidates the prior token and invokes registered cleanup callbacks once.
 */
class VisionSessionToken(
    val generation: Long,
    val mode: VisionSessionMode,
    @Volatile var job: Job? = null,
) {
    private val cancelled = AtomicBoolean(false)
    private val cancelCallbacks = mutableListOf<() -> Unit>()

    val isCancelled: Boolean
        get() = cancelled.get()

    fun registerOnCancel(callback: () -> Unit) {
        val runImmediately = synchronized(this) {
            if (cancelled.get()) {
                true
            } else {
                cancelCallbacks.add(callback)
                false
            }
        }
        if (runImmediately) {
            callback()
        }
    }

    fun cancel() {
        val callbacksToRun: List<() -> Unit>
        val jobToCancel: Job?
        synchronized(this) {
            if (!cancelled.compareAndSet(false, true)) return
            jobToCancel = job
            callbacksToRun = cancelCallbacks.toList()
            cancelCallbacks.clear()
        }
        jobToCancel?.cancel()
        callbacksToRun.forEach { cb -> cb() }
    }
}

/**
 * Serializes camera/ML operations across modes (live recognition, enrollment, AR paint, video AI)
 * so rapid mode or camera-lens switches immediately cancel prior in-flight work and drop stale
 * callbacks before the new session publishes UI or GPU overlay updates.
 */
class VisionSessionCoordinator {
    private val sessionLock = Any()
    private val generationCounter = AtomicLong(0L)
    private val _activeMode = MutableStateFlow(VisionSessionMode.IDLE)
    val activeMode: StateFlow<VisionSessionMode> = _activeMode.asStateFlow()

    @Volatile
    private var activeToken: VisionSessionToken? = null

    val activeGeneration: Long
        get() = activeToken?.generation ?: 0L

    fun startSession(mode: VisionSessionMode, job: Job? = null): VisionSessionToken {
        val previous: VisionSessionToken?
        val next: VisionSessionToken
        synchronized(sessionLock) {
            previous = activeToken
            next = VisionSessionToken(
                generation = generationCounter.incrementAndGet(),
                mode = mode,
                job = job
            )
            activeToken = next
            _activeMode.value = mode
        }
        // Invoke cleanup outside sessionLock to avoid deadlocks if a callback inspects coordinator state.
        previous?.cancel()
        return next
    }

    fun attachJob(token: VisionSessionToken, job: Job) {
        synchronized(sessionLock) {
            if (activeToken === token && !token.isCancelled) {
                token.job = job
                return
            }
        }
        job.cancel()
    }

    fun cancelActiveSession() {
        val previous: VisionSessionToken?
        synchronized(sessionLock) {
            previous = activeToken
            activeToken = null
            _activeMode.value = VisionSessionMode.IDLE
        }
        previous?.cancel()
    }

    fun isCurrent(token: VisionSessionToken): Boolean =
        !token.isCancelled && activeToken === token

    fun isCurrentGeneration(generation: Long): Boolean =
        generation > 0L && activeToken?.let { !it.isCancelled && it.generation == generation } == true
}
