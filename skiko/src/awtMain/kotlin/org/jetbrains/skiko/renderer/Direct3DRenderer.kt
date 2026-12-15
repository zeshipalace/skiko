package org.jetbrains.skiko.renderer

import kotlinx.coroutines.CancellableContinuation
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.withContext
import org.jetbrains.skia.*
import org.jetbrains.skia.impl.getPtr
import org.jetbrains.skiko.*
import org.jetbrains.skiko.graphicapi.DxgiFormat
import java.awt.Container
import java.awt.Dimension
import java.awt.Window
import java.lang.ref.Reference
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlin.math.roundToInt

internal class Direct3DRenderer(
    layer: SkiaLayer,
    analytics: SkiaLayerAnalytics,
    private val properties: SkiaLayerProperties
) : AwtRenderer(layer, analytics, GraphicsApi.DIRECT3D) {

    private var drawLock = Any()
    private var isSwapChainInitialized = false
    private val synchronousLiveResizeRequested =
        layer.fillsWindow && SkikoProperties.direct3DSynchronousLiveResize
    private val synchronousLiveMove = SkikoProperties.direct3DSynchronousLiveMove
    private val resourceHeapBlockSize = direct3DResourceHeapBlockSizeFromSystemProperties()

    // Native LiveResizeState, 0 if the hook isn't installed.
    private var liveResizeHandle: Long = 0L
    private val liveResizeInstalled: Boolean
        get() = liveResizeHandle != 0L

    private var device: Long = 0L
        get() {
            if (field == 0L) {
                throw RenderException("DirectX12 device is not initialized or already disposed")
            }
            return field
        }

    private var adapter = 0L
    private val compositionTargetHandle: Long
    val adapterName: String
    val adapterMemorySize: Long

    init {
        adapter = chooseAdapter(properties.adapterPriority.ordinal)
        if (adapter == 0L) {
            throw RenderException("Failed to choose DirectX12 adapter.")
        }
        adapterName = getAdapterName(adapter)
        adapterMemorySize = getAdapterMemorySize(adapter)
        onDeviceChosen(adapterName)
        // A DirectComposition target bound to the AWT child HWND is clipped by that child's asynchronously updated
        // visible region. During a fast grow this can expose the top-level Acrylic background at the right/bottom
        // edge even though the swap-chain buffer already has the new size. A fill-window synchronous layer can bind
        // its visual directly to the top-level HWND and avoid that independent child clipping boundary.
        compositionTargetHandle = if (layer.transparency && synchronousLiveResizeRequested) {
            layer.windowHandle
        } else {
            layer.contentHandle
        }
        device = createDirectXDevice(
            adapter,
            layer.contentHandle,
            compositionTargetHandle,
            layer.transparency
        )
            .takeIf { it != 0L } ?: throw RenderException("Failed to create DirectX12 device.")

        if (synchronousLiveResizeRequested) {
            liveResizeHandle = installLiveResizeHook(
                layer.windowHandle,
                layer.contentHandle,
                synchronousLiveMove
            )
        }
    }

    fun isHostWindowNonLayered(): Boolean = isNonLayeredWindow(compositionTargetHandle)

    override val renderInfo: String
        get() = renderInfoHeader(layer.renderApi) +
                "Video card: $adapterName\n" +
                "Total VRAM: ${adapterMemorySize / 1024 / 1024} MB\n"

    override val presentsOnResize: Boolean get() = true

    private var context: DirectContext? = null
    private val bufferCount = 2
    private val renderTargets: Array<BackendRenderTarget?> = arrayOfNulls(bufferCount)
    private val surfaces: Array<Surface?> = arrayOfNulls(bufferCount)
    private var surface: Surface? = null
    private var canvas: Canvas? = null
    private var currentWidth = 0
    private var currentHeight = 0
    private var bufferWidth = 0
    private var bufferHeight = 0
    private var canReuseBuffers = false
    // EDT only. The native hook owns the child HWND until the final AWT layout.
    internal var managesCanvasBounds = false
        private set
    private var hasPreparedLiveResizeFrame = false
    private val liveResizeGeneration = AtomicInteger()
    private val pendingHold = AtomicReference<Runnable?>()
    // Only the EDT finishes a resize. A scheduled frame can be recorded while the
    // toolkit thread is already taking over, before the recording reaches renderFrame.
    private var finishedResizeGeneration = 0
    private var submissionFailed = false // protected by drawLock
    // Guarded by drawLock. Zero is a valid start time when cache trimming is disabled.
    private var pendingMoveFrameStart: Long? = null
    private val purgeableResourceCacheLimit = direct3DPurgeableResourceCacheLimitFromSystemProperties()
    private val logResourceCacheTrims =
        System.getProperty("skiko.gpu.resourceCacheTrim.log")?.toBoolean() ?: false
    // Kept as an internal diagnostic for integration/stress tests; it does not participate in collection policy.
    @Volatile
    private var resourceCacheTrimmedBytes = 0L
    private fun needsSurfaces() = surfaces.any { it == null }

    init {
        onContextInit()
    }

    override fun releaseResources() = synchronized(drawLock) {
        pendingHold.set(null)
        if (liveResizeInstalled) {
            uninstallLiveResizeHook(liveResizeHandle)
            liveResizeHandle = 0L
        }
        try {
            finishMoveFrame()
        } catch (failure: RenderException) {
            Logger.warn(failure) { "Could not finish the last Direct3D frame during shutdown" }
        } finally {
            disposeSurfaces()
            context?.close()
            context = null
            disposeDevice(device)
            device = 0L
        }
    }

    // An async EDT present would race the synchronous render on the toolkit thread.
    override fun requestPlatformDrivenFrame() = postLiveResizeRender(liveResizeHandle)

    override suspend fun LayerDrawScope.renderFrame(immediate: Boolean) {
        if (immediate) {
            drawAndSwap(withVsync = SkikoProperties.windowsWaitForVsyncOnRedrawImmediately)
        } else if (liveResizeInstalled && properties.isVsyncEnabled) {
            drawScheduledFrame()
        } else {
            withContext(dispatcherToBlockOn) {
                drawAndSwap(withVsync = properties.isVsyncEnabled)
            }
        }
    }

    private suspend fun LayerDrawScope.drawScheduledFrame() = suspendCancellableCoroutine<Unit> { ready ->
        val generation = finishedResizeGeneration
        dispatcherToBlockOn.dispatch(ready.context) {
            if (!ready.isActive) return@dispatch
            val result = synchronized(drawLock) {
                runCatching {
                    if (generation == liveResizeGeneration.get()) drawAndSwapLocked(withVsync = true, ready = ready)
                }.onFailure { failure ->
                    // No later frame may wait on a fence that the failed submission never signalled.
                    submissionFailed = true
                    if (ready.isCompleted) {
                        // The EDT has already started the next recording. Report this failure once,
                        // and only if we still own the layer.
                        javax.swing.SwingUtilities.invokeLater {
                            if (!isDisposed && layer.frameDriver?.renderer === this@Direct3DRenderer) {
                                if (failure is RenderException) layer.handleRenderException(failure) else throw failure
                            }
                        }
                    }
                }
            }
            if (ready.isActive) ready.resumeWith(result)
        }
    }

    private fun LayerDrawScope.drawAndSwap(withVsync: Boolean, live: Boolean = false) {
        synchronized(drawLock) {
            drawAndSwapLocked(withVsync, live)
        }
    }

    private fun LayerDrawScope.drawAndSwapLocked(
        withVsync: Boolean,
        live: Boolean = false,
        ready: CancellableContinuation<Unit>? = null
    ) {
        if (isDisposed || submissionFailed) return
        // An EDT callback can enter a secondary event loop during update. A hold must
        // never present a new proposal early or restore old bounds after a resize.
        if (live && !synchronousLiveMove) {
            if (hasPreparedLiveResizeFrame || finishedResizeGeneration == liveResizeGeneration.get()) return
            if (currentWidth != scaledLayerWidth || currentHeight != scaledLayerHeight) return
        }
        // Submit any final proposal left by WM_EXITSIZEMOVE before waiting on its fence.
        presentPreparedLiveResizeFrameLocked()
        drawFrame(ready = ready, live = live)
        swap(withVsync)
    }

    private fun LayerDrawScope.drawFrame(ready: CancellableContinuation<Unit>? = null, live: Boolean = false) {
        val moving = ready != null && liveResizeInstalled && isSwapChainInitialized &&
            currentWidth == scaledLayerWidth && currentHeight == scaledLayerHeight && isWindowMoving(liveResizeHandle)
        // Regular and resize frames share the slot until Present. The first frame acquires
        // it in createSurfaces, as the swap chain does not exist yet here.
        if (liveResizeInstalled && isSwapChainInitialized) {
            waitForNextFrame(device, moving)
        }
        // Do this before initSurface can release the previous back buffers, including on a
        // switch from dragging the window to a synchronous resize or an immediate frame.
        finishMoveFrame()
        val cacheFrameStart = if (purgeableResourceCacheLimit >= 0L) resourceCacheFrameStart() else 0L
        if (!ensureContext()) {
            throw RenderException("Cannot init graphic Direct3D context")
        }
        initSurface(live)
        canvas?.runRestoringState {
            clear(Color.TRANSPARENT)
            if (currentWidth != bufferWidth || currentHeight != bufferHeight) {
                clipRect(0f, 0f, currentWidth.toFloat(), currentHeight.toFloat(), false)
            }
            layer.draw(this)
        }
        // Only an ordinary, vsynced title-bar drag can overlap the next recording with submission.
        // The picture has been consumed. Keep drawLock through Present so resize and teardown still wait.
        if (moving) ready?.resumeWith(Result.success(Unit))
        flushFrame(cacheFrameStart, surface ?: return, deferGpuWait = moving)
    }

    private fun ensureContext(): Boolean {
        if (context == null) {
            try {
                val newContext = if (resourceHeapBlockSize == 0L) {
                    DirectContext.makeDirect3D(
                        adapter,
                        getDirectXDevice(device),
                        getDirectXCommandQueue(device)
                    )
                } else {
                    DirectContext(
                        makeDirectXContext(
                            adapter,
                            getDirectXDevice(device),
                            getDirectXCommandQueue(device),
                            resourceHeapBlockSize
                        )
                    )
                }
                context = newContext
                onContextInitialized(newContext, layer.properties.gpuResourceCacheLimit) { renderInfo }
            } catch (e: Exception) {
                Logger.warn(e) { "Failed to create Skia Direct3D context!" }
                return false
            }
        }
        return true
    }

    private fun LayerDrawScope.initSurface(live: Boolean) {
        val context = context ?: return

        // Direct3D can't work with zero size.
        // Don't rewrite code to skipping, as we need the whole pipeline in zero case too
        // (drawing -> flushing -> swapping -> waiting for vsync)
        val width = scaledLayerWidth.coerceAtLeast(1)
        val height = scaledLayerHeight.coerceAtLeast(1)

        val reuse = live && canReuseBuffers
        val targetWidth = if (reuse) resizeCapacity(width, bufferWidth) else width
        val targetHeight = if (reuse) resizeCapacity(height, bufferHeight) else height
        if (targetWidth != bufferWidth || targetHeight != bufferHeight || needsSurfaces()) {
            try {
                createSurfaces(context, targetWidth, targetHeight)
            } catch (failure: RenderException) {
                if (!reuse || (targetWidth == width && targetHeight == height)) throw failure
                // Only the optional extra allocation failed. Try the exact size once on this device.
                canReuseBuffers = false
                createSurfaces(context, width, height)
            }
        }
        currentWidth = width
        currentHeight = height
        val backBufferIndex = getBufferIndex(device)
        surface = surfaces[backBufferIndex]
        canvas = surface!!.canvas
    }

    private fun LayerDrawScope.createSurfaces(context: DirectContext, width: Int, height: Int) {
        disposeSurfaces()
        context.flush()
        val justInitialized = changeSize(width, height)
        val surfaceProps = SurfaceProps(pixelGeometry = pixelGeometry)
        for (backBufferIndex in 0 until bufferCount) {
            val renderTarget = BackendRenderTarget.makeDirect3D(
                width = width,
                height = height,
                texturePtr = getDirectXBackBuffer(device, backBufferIndex),
                format = DxgiFormat.R8G8B8A8_UNORM.value,
                sampleCnt = 1,
                levelCnt = 1
            )
            renderTargets[backBufferIndex] = renderTarget
            surfaces[backBufferIndex] = Surface.makeFromBackendRenderTarget(
                context,
                renderTarget,
                SurfaceOrigin.TOP_LEFT,
                SurfaceColorFormat.RGBA_8888,
                ColorSpace.sRGB,
                surfaceProps
            ) ?: throw RenderException("Cannot create surface")
        }

        if (justInitialized) {
            initFence(device)
            if (liveResizeInstalled) waitForNextFrame(device, moving = false)
        }
        bufferWidth = width
        bufferHeight = height
    }

    private fun resizeCapacity(required: Int, allocated: Int): Int {
        // Reuse the same pair of buffers across small steps in either direction. The first
        // regular frame after the loop returns to exact dimensions, including at rest.
        if (allocated >= required && allocated - required < 256) return allocated
        return (required + 127) and -128
    }

    private fun finishMoveFrame() {
        val start = pendingMoveFrameStart ?: return
        pendingMoveFrameStart = null
        flushFrame(start, surface = null)
    }

    private fun flushFrame(cacheFrameStart: Long, surface: Surface?, deferGpuWait: Boolean = false) {
        val context = context ?: return
        try {
            if (deferGpuWait && surface != null) {
                submitMoveFrame(getPtr(context), getPtr(surface))
                pendingMoveFrameStart = cacheFrameStart
                return
            }
            val releasedBytes = flush(
                getPtr(context),
                getPtr(surface),
                purgeableResourceCacheLimit,
                cacheFrameStart
            )
            if (releasedBytes > 0L) {
                resourceCacheTrimmedBytes = (resourceCacheTrimmedBytes + releasedBytes)
                    .coerceAtLeast(resourceCacheTrimmedBytes)
                if (logResourceCacheTrims) {
                    Logger.info {
                        "Direct3D resource cache released ${releasedBytes / (1024L * 1024L)} MiB " +
                            "after GPU submit"
                    }
                }
            }
        } finally {
            Reference.reachabilityFence(context)
            Reference.reachabilityFence(surface)
        }
    }

    private fun disposeSurfaces() {
        for (bufferIndex in 0 until bufferCount) {
            surfaces[bufferIndex]?.close()
            surfaces[bufferIndex] = null
            renderTargets[bufferIndex]?.close()
            renderTargets[bufferIndex] = null
        }
        surface = null
        canvas = null
    }

    private fun changeSize(width: Int, height: Int): Boolean {
        return if (!isSwapChainInitialized) {
            val composition = initSwapChain(
                device = device,
                width = width,
                height = height,
                transparency = layer.transparency,
                synchronousLiveResize = liveResizeInstalled
            )
            // A top-level DirectComposition visual presents the buffer at its native scale and the HWND
            // clips the excess. HWND swap chains can stretch and must always use the exact dimensions.
            canReuseBuffers = liveResizeInstalled && composition
            isSwapChainInitialized = true
            true
        } else {
            resizeBuffers(device, width, height)
            false
        }
    }

    private fun swap(withVsync: Boolean) {
        if (!isSwapChainInitialized) {
            return
        }
        swap(device, withVsync)
    }

    // Called from native code
    @Suppress("unused")
    private fun isAdapterSupported(name: String) = isVideoCardSupported(GraphicsApi.DIRECT3D, hostOs, name)

    /**
     * Called from native code when a live-resize session starts.
     */
    @Suppress("unused")
    private fun onLiveResizeStarted() {
        liveResizeGeneration.incrementAndGet()
        liveResizeListener?.onLiveResizeStarted()
    }

    /**
     * Called from native code when the live-resize session ends.
     */
    @Suppress("unused")
    private fun onLiveResizeEnded(deferUntilWindowMessageReturns: Boolean) {
        pendingHold.set(null)
        val generation = liveResizeGeneration.get()
        val finishLiveResize = finish@{
            if (isDisposed) return@finish
            if (liveResizeGeneration.get() == generation) {
                val restoreCanvas = managesCanvasBounds
                managesCanvasBounds = false
                javax.swing.SwingUtilities.getWindowAncestor(layer)?.let {
                    it.invalidate()
                    it.validate()
                }
                // A valid Swing subtree can skip layout when a drag returns to its starting size.
                if (restoreCanvas) layer.doLayout()
                finishedResizeGeneration = generation
                liveResizeListener?.onLiveResizeEnded()
            }
        }
        if (deferUntilWindowMessageReturns) {
            javax.swing.SwingUtilities.invokeLater(finishLiveResize)
        } else {
            WinApiEdtInvoker.invokeAndWaitWhilePumping(finishLiveResize)
        }
    }

    /**
     * Called from native code to draw a frame during live resize.
     *
     * [isResizeFrame] specifies whether this frame actually resizes the window (there could be non-resizing
     * frames during a live resize).
     */
    @Suppress("unused")
    private fun drawFrameWhileLiveResizing(width: Int, height: Int, isResizeFrame: Boolean) {
        val generation = liveResizeGeneration.get()
        if (!isResizeFrame && !synchronousLiveMove) {
            // A hold needs no geometry commit. Pumping sent messages while waiting on it lets
            // SetWindowPos commit a new size before the EDT can prepare the matching pixels.
            val hold = Runnable {
                if (!isDisposed && generation == liveResizeGeneration.get() && generation != finishedResizeGeneration) {
                    try {
                        liveResizeListener?.onLiveResizeFrame(width, height, false)
                    } catch (failure: Throwable) {
                        Logger.error(failure) { "Exception while drawing a live resize hold on EDT" }
                    }
                }
            }
            if (pendingHold.getAndSet(hold) == null) {
                javax.swing.SwingUtilities.invokeLater { pendingHold.getAndSet(null)?.run() }
            }
            return
        }
        pendingHold.set(null)
        WinApiEdtInvoker.invokeAndWaitWhilePumping {
            if (isDisposed || liveResizeGeneration.get() != generation) return@invokeAndWaitWhilePumping
            if (isResizeFrame) {
                managesCanvasBounds = canReuseBuffers
                layoutLayerHierarchyForLiveResize(width, height)
            }
            liveResizeListener?.onLiveResizeFrame(width, height, isResizeFrame)
        }
    }

    private fun layoutLayerHierarchyForLiveResize(width: Int, height: Int) {
        // AWT updates java.awt.Window's public size only after WM_NCCALCSIZE returns, so Window.validate() here would
        // still lay everything out at the preceding resize step. The native callback already has the pending client
        // size. Convert it to AWT logical coordinates, apply it to the fill-window hierarchy below Window, and lay it
        // out from the root down. ComposeScene then observes the current size when SkiaLayer.doLayout() notifies it.
        val scale = layer.contentScale.coerceAtLeast(1f)
        val pendingSize = Dimension(
            (width / scale).roundToInt(),
            (height / scale).roundToInt()
        )
        val hierarchy = generateSequence<java.awt.Component>(layer) { it.parent }
            .takeWhile { it !is Window }
            .toList()
        hierarchy.asReversed().forEach { component ->
            component.size = pendingSize
            if (component is Container) {
                component.doLayout()
            }
        }
    }

    override fun LayerDrawScope.renderPlatformDrivenFrame(isResizeFrame: Boolean) {
        if (isDisposed) return // may be disposed in user code, during `update`
        if (isResizeFrame) {
            synchronized(drawLock) {
                if (isDisposed || submissionFailed) return
                // Snap layouts can replace an in-flight resize proposal before WM_WINDOWPOSCHANGED gets a chance
                // to present it. ResizeBuffers must not wait for that abandoned frame's Present-side fence while
                // the toolkit thread is waiting for this EDT render and then re-enters the present callback.
                // Complete the abandoned GPU work without presenting it, then let the replacement frame own the
                // pending-present slot.
                if (hasPreparedLiveResizeFrame) {
                    discardPreparedFrame(device)
                    hasPreparedLiveResizeFrame = false
                }
                // Prepare the exact-size content while Win32 still exposes the preceding geometry. Native code calls
                // presentPreparedLiveResizeFrame only from WM_WINDOWPOSCHANGED, after these pixels and the HWND bounds
                // describe the same resize step.
                drawFrame(live = true)
                hasPreparedLiveResizeFrame = true
            }
        } else {
            drawAndSwap(withVsync = true, live = true)
        }
    }

    /** Called from native WM_WINDOWPOSCHANGED after the prepared frame's geometry has committed. */
    @Suppress("unused")
    private fun presentPreparedLiveResizeFrame() {
        synchronized(drawLock) {
            if (isDisposed) return
            presentPreparedLiveResizeFrameLocked()
        }
    }

    private fun presentPreparedLiveResizeFrameLocked() {
        if (!hasPreparedLiveResizeFrame) return
        swap(withVsync = false)
        waitForComposition(device)
        hasPreparedLiveResizeFrame = false
    }

    /** Releases a superseded prepared frame without displaying pixels for its stale geometry. */
    @Suppress("unused")
    private fun discardPreparedLiveResizeFrame() {
        synchronized(drawLock) {
            if (isDisposed || !hasPreparedLiveResizeFrame) return
            discardPreparedFrame(device)
            hasPreparedLiveResizeFrame = false
        }
    }

    private external fun isNonLayeredWindow(windowHandle: Long): Boolean
    private external fun chooseAdapter(adapterPriority: Int): Long
    private external fun createDirectXDevice(
        adapter: Long,
        contentHandle: Long,
        compositionTargetHandle: Long,
        transparency: Boolean
    ): Long
    private external fun makeDirectXContext(
        adapter: Long,
        device: Long,
        commandQueue: Long,
        preferredHeapBlockSize: Long
    ): Long
    private external fun getDirectXDevice(device: Long): Long
    private external fun getDirectXCommandQueue(device: Long): Long
    private external fun getDirectXBackBuffer(device: Long, backBufferIndex: Int): Long
    private external fun resizeBuffers(device: Long, width: Int, height: Int)
    private external fun swap(device: Long, isVsyncEnabled: Boolean)
    private external fun disposeDevice(device: Long)
    private external fun getBufferIndex(device: Long): Int
    private external fun initSwapChain(device: Long, width: Int, height: Int, transparency: Boolean, synchronousLiveResize: Boolean): Boolean
    private external fun initFence(device: Long)
    private external fun getAdapterName(adapter: Long): String
    private external fun getAdapterMemorySize(adapter: Long): Long

    private external fun installLiveResizeHook(
        window: Long,
        content: Long,
        engageOnMove: Boolean
    ): Long
    private external fun uninstallLiveResizeHook(handle: Long)
    private external fun postLiveResizeRender(handle: Long)
    private external fun waitForNextFrame(device: Long, moving: Boolean)
    private external fun waitForComposition(device: Long)
    private external fun discardPreparedFrame(device: Long)
    private external fun resourceCacheFrameStart(): Long
    private external fun isWindowMoving(handle: Long): Boolean
    private external fun submitMoveFrame(context: Long, surface: Long)
    private external fun flush(context: Long, surface: Long, purgeableResourceCacheLimit: Long, frameStartNanos: Long): Long

    private fun direct3DPurgeableResourceCacheLimitFromSystemProperties(): Long {
        return direct3DMemorySizeFromSystemProperties("skiko.gpu.resourceCachePurgeableBytesLimit", -1L)
    }

    private fun direct3DResourceHeapBlockSizeFromSystemProperties(): Long {
        val propertyName = "skiko.rendering.windows.direct3DHeapBlockSize"
        val size = direct3DMemorySizeFromSystemProperties(propertyName, 0L)
        require(size == 0L || (size in (1024L * 1024)..(256L * 1024 * 1024) && size and (size - 1) == 0L)) {
            "$propertyName must be 0 (Skia default) or a power of two between 1M and 256M"
        }
        return size
    }

    private fun direct3DMemorySizeFromSystemProperties(propertyName: String, defaultValue: Long): Long {
        val value = System.getProperty(propertyName) ?: return defaultValue
        val normalized = value.trim().uppercase()
        val multiplier = when {
            normalized.endsWith("K") -> 1024L
            normalized.endsWith("M") -> 1024L * 1024L
            normalized.endsWith("G") -> 1024L * 1024L * 1024L
            else -> 1L
        }
        val numericPart = if (multiplier == 1L) normalized else normalized.dropLast(1)
        val limit = numericPart.toLongOrNull()?.let { number ->
            try {
                Math.multiplyExact(number, multiplier)
            } catch (_: ArithmeticException) {
                null
            }
        } ?: throw IllegalArgumentException("Invalid $propertyName: $value")
        require(limit >= -1L) {
            "$propertyName must be -1 or greater"
        }
        return limit
    }
}
