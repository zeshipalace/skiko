package org.jetbrains.skiko.renderer

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Job
import kotlinx.coroutines.async
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withContext
import org.jetbrains.skiko.FrameLimiter
import org.jetbrains.skiko.OS
import org.jetbrains.skiko.hostOs
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotSame
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Assume.assumeTrue
import org.junit.Test
import java.util.concurrent.ScheduledExecutorService

class FrameLimiterDispatcherTest {
    @Test
    fun `Linux layer limiters handle delays independently of blocking native waits`() {
        if (hostOs != OS.Linux) {
            assertSame(dispatcherToBlockOn, frameLimiterDispatcher)
            return
        }

        assertNotSame(dispatcherToBlockOn, frameLimiterDispatcher)
        assertTrue(frameLimiterDispatcher.executor is ScheduledExecutorService)
        assertTrue(runBlocking { withContext(frameLimiterDispatcher) { Thread.currentThread().isDaemon } })
    }

    @Test(timeout = 10_000)
    fun `cancelling a throttled layer releases its waiters without stopping the other layer`() = runBlocking {
        assumeTrue(hostOs == OS.Linux)
        val first = Job()
        val second = Job()
        try {
            val slow = FrameLimiter(CoroutineScope(first + frameLimiterDispatcher), { 60_000L })
            val fast = FrameLimiter(CoroutineScope(second + frameLimiterDispatcher), { 2L })
            slow.awaitNextFrame()
            val pending = async(start = CoroutineStart.UNDISPATCHED) { slow.awaitNextFrame() }

            repeat(3) { fast.awaitNextFrame() }
            assertFalse(pending.isCompleted)
            first.cancelAndJoin()
            pending.join()
            assertTrue(pending.isCancelled)
            fast.awaitNextFrame()
        } finally {
            first.cancel()
            second.cancel()
        }
    }
}
