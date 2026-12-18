package org.jetbrains.skiko.renderer

import kotlinx.coroutines.asCoroutineDispatcher
import org.jetbrains.skiko.OS
import org.jetbrains.skiko.hostOs
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledThreadPoolExecutor
import java.util.concurrent.TimeUnit

private val defaultFactory = Executors.defaultThreadFactory()

/**
 * Dispatcher intended for use in coroutines that blocks (not suspends) for indefinite amount of time.
 * Now we use it e.g. for waiting for VSYNC.
 * We can't use `Dispatchers.IO` here because it's limited by 64 threads and under heavy IO workload all of them might be occupied
 * which leads to skipped frames
 */
internal val dispatcherToBlockOn = Executors.newCachedThreadPool {
    defaultFactory.newThread(it).apply {
        isDaemon = true
        name = "skiko-dispatcher-to-block-on"
    }
}.asCoroutineDispatcher()

/**
 * Layer limiters only suspend. On Linux a scheduled executor resumes their short delays on
 * the same worker, avoiding a handoff from the default timer to the pool every millisecond.
 * Blocking native vsync waits must stay on [dispatcherToBlockOn].
 */
internal val frameLimiterDispatcher by lazy {
    if (hostOs == OS.Linux) {
        ScheduledThreadPoolExecutor(1) { task ->
            defaultFactory.newThread(task).apply {
                isDaemon = true
                name = "skiko-frame-limiter"
            }
        }.apply {
            // As with the cached pool, release the daemon when no layers need it.
            setKeepAliveTime(60, TimeUnit.SECONDS)
            allowCoreThreadTimeOut(true)
        }.asCoroutineDispatcher()
    } else {
        dispatcherToBlockOn
    }
}
