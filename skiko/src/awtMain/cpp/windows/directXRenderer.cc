#ifdef SK_DIRECT3D
#include <locale>
#include <algorithm>
#include <atomic>
#include <Windows.h>
#include <jawt_md.h>
#include "jni_helpers.h"
#include "exceptions_handler.h"
#include "window_util.h"
#include "winApiEdtInvoker.h"

#include "interop.hh"
#include "DCompLibrary.h"

#include <wrl/client.h>
#include <d3d12sdklayers.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <dxgi1_6.h>

// Set in JNI_OnLoad (jvmMain/cpp/common/impl/Library.cc).
extern "C" JavaVM *jvm;

const int BuffersCount = 2;
const D3D_FEATURE_LEVEL minSupportedFeatureLevel = D3D_FEATURE_LEVEL_12_0;
const D3D_FEATURE_LEVEL featureLevels[] = {
    // TODO add D3D_FEATURE_LEVEL_12_2
    D3D_FEATURE_LEVEL_12_1,
    D3D_FEATURE_LEVEL_12_0
};

class DirectXDevice
{
public:
    HWND hWnd; // Handle of native view.
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> swapChain;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12Resource> buffers[BuffersCount];
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcDevice;
    Microsoft::WRL::ComPtr<IDCompositionTarget> dcTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual> dcVisual;
    uint64_t lastSubmittedFence = 0;
    HANDLE fenceEvent = NULL;
    HANDLE frameLatencyWaitableObject = NULL;
    // Protected by the renderer's drawLock. A discarded proposal did not queue a Present,
    // so the next frame still owns the same DXGI frame-latency slot.
    bool frameLatencyAcquired = false;
    UINT frameLatency = 1;
    UINT swapChainFlags = 0;

    // One strictly increasing timeline for both buffers, including abandoned resize proposals.
    // Never record a fence value that the queue has not accepted.
    bool signalFrame() {
        const UINT64 value = lastSubmittedFence + 1;
        if (FAILED(queue->Signal(fence.Get(), value))) return false;
        lastSubmittedFence = value;
        return true;
    }

    bool waitForLastFrame() {
        const UINT64 value = lastSubmittedFence;
        const UINT64 completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX) return false;
        if (completed >= value) return true;
        if (FAILED(fence->SetEventOnCompletion(value, fenceEvent))) return false;
        return WaitForSingleObjectEx(fenceEvent, INFINITE, FALSE) == WAIT_OBJECT_0 &&
            fence->GetCompletedValue() != UINT64_MAX;
    }

    ~DirectXDevice()
    {
        if (fenceEvent != NULL)
        {
            CloseHandle(fenceEvent);
        }
        if (frameLatencyWaitableObject != NULL)
        {
            CloseHandle(frameLatencyWaitableObject);
        }
        for (int i = 0; i < BuffersCount; i++)
        {
            buffers[i].Reset();
        }
        fence.Reset();
        swapChain.Reset();
        queue.Reset();
        device.Reset();
    }

    bool initSwapChain(UINT width, UINT height, jboolean transparency, jboolean synchronousLiveResize) {
        Microsoft::WRL::ComPtr<IDXGIFactory4> swapChainFactory4;
        Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain1;
        CreateDXGIFactory2(0, IID_PPV_ARGS(&swapChainFactory4));
        HRESULT result = S_OK;
        swapChainFlags = synchronousLiveResize ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0;
        // CreateSwapChainForComposition requires STRETCH. Transparent layers use that path, so keep STRETCH there
        // even when synchronous live resize is enabled; otherwise creation fails and we fall back to the opaque HWND
        // swap chain. NONE is safe for the HWND path only behind the live-resize pre-render, which fills the content
        // at every new size.
        DXGI_SCALING scaling = synchronousLiveResize && !transparency ? DXGI_SCALING_NONE : DXGI_SCALING_STRETCH;
        if (transparency) {
            result = CreateSwapChainForComposition(swapChainFactory4.Get(), width, height, swapChain1.GetAddressOf());
            // FRAME_LATENCY_WAITABLE_OBJECT is available since Windows 8.1. If a driver rejects it, retry the same
            // transparent composition path without the flag rather than losing Acrylic/Mica by falling through to
            // the opaque HWND swap chain.
            if (FAILED(result) && swapChainFlags != 0) {
                swapChain1.Reset();
                dcVisual.Reset();
                dcTarget.Reset();
                dcDevice.Reset();
                swapChainFlags = 0;
                result = CreateSwapChainForComposition(swapChainFactory4.Get(), width, height, swapChain1.GetAddressOf());
            }
        }
        const bool composition = transparency && SUCCEEDED(result);
        if (!composition) {
            /*
             * It's just a fallback path that added for compatibility.
             * In this case transparency won't be supported.
            */
            dcVisual.Reset();
            dcTarget.Reset();
            dcDevice.Reset();
            swapChain1.Reset();
            result = CreateSwapChainForHwnd(swapChainFactory4.Get(), width, height, scaling, swapChain1.GetAddressOf());
            if (FAILED(result) && swapChainFlags != 0) {
                swapChain1.Reset();
                swapChainFlags = 0;
                result = CreateSwapChainForHwnd(swapChainFactory4.Get(), width, height, scaling, swapChain1.GetAddressOf());
            }
        }
        swapChainFactory4->MakeWindowAssociation(hWnd, DXGI_MWA_NO_ALT_ENTER);
        if (SUCCEEDED(result)) {
            swapChain1->QueryInterface(IID_PPV_ARGS(&swapChain));
        }
        if (swapChain.Get() != nullptr && swapChainFlags != 0 && SUCCEEDED(swapChain->SetMaximumFrameLatency(1))) {
            // A waitable swap chain has its own latency limit. Keep no more than the current frame queued so a burst
            // of resize messages cannot leave DirectComposition several frames behind the Win32 window geometry.
            frameLatencyWaitableObject = swapChain->GetFrameLatencyWaitableObject();
        }
        swapChainFactory4.Reset();
        return composition && swapChain.Get() != nullptr;
    }

private:
    HRESULT CreateSwapChainForComposition(IDXGIFactory4 *swapChainFactory4, UINT width, UINT height, IDXGISwapChain1 **swapChain1) {
        DXGI_SWAP_CHAIN_DESC1 swapChainDesc = {};
        swapChainDesc.Width = width;
        swapChainDesc.Height = height;
        swapChainDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        swapChainDesc.SampleDesc.Count = 1;
        swapChainDesc.SampleDesc.Quality = 0;
        swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        swapChainDesc.BufferCount = BuffersCount;
        swapChainDesc.Scaling = DXGI_SCALING_STRETCH; // CreateSwapChainForComposition requires DXGI_SCALING_STRETCH
        swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        swapChainDesc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        swapChainDesc.Flags = swapChainFlags;
        HRESULT result = swapChainFactory4->CreateSwapChainForComposition(queue.Get(), &swapChainDesc, nullptr, swapChain1);
        if (FAILED(result)) { return result; }

        result = DCompLibrary::DCompositionCreateDevice(0, IID_PPV_ARGS(&dcDevice));
        if (FAILED(result)) { return result; }
        result = dcDevice->CreateTargetForHwnd(hWnd, true, &dcTarget);
        if (FAILED(result)) { return result; }
        result = dcDevice->CreateVisual(&dcVisual);
        if (FAILED(result)) { return result; }
        result = dcVisual->SetContent(*swapChain1);
        if (FAILED(result)) { return result; }
        result = dcTarget->SetRoot(dcVisual.Get());
        if (FAILED(result)) { return result; }
        result = dcDevice->Commit();
        if (FAILED(result)) { return result; }

        return S_OK;
    }

    HRESULT CreateSwapChainForHwnd(IDXGIFactory4 *swapChainFactory4, UINT width, UINT height, DXGI_SCALING scaling, IDXGISwapChain1 **swapChain1) {
        DXGI_SWAP_CHAIN_DESC1 swapChainDesc = {};
        swapChainDesc.Width = width;
        swapChainDesc.Height = height;
        swapChainDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        swapChainDesc.SampleDesc.Count = 1;
        swapChainDesc.SampleDesc.Quality = 0;
        swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        swapChainDesc.BufferCount = BuffersCount;
        swapChainDesc.Scaling = scaling;
        swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        swapChainDesc.Flags = swapChainFlags;
        return swapChainFactory4->CreateSwapChainForHwnd(queue.Get(), hWnd, &swapChainDesc, nullptr, nullptr, swapChain1);
    }
};

// ===================== Direct3D synchronous live-resize =====================
// Renders and presents the content synchronously inside WM_NCCALCSIZE, before the new geometry commits, so DWM never
// composites a frame we haven't painted yet.

struct LiveResizeState {
    WNDPROC originalProc = nullptr;
    WNDPROC originalContentProc = nullptr;
    HWND frameHwnd = nullptr;
    HWND contentHwnd = nullptr;
    jobject renderer = nullptr;
    SIZE lastFrameClientSize = {};
    SIZE enforcedChildSize = {};    // what the child is held at during a drag; see enforcedChildSizeForResizeStep
    SIZE preRenderedFrameSize = {}; // full-client frame rendered from WM_WINDOWPOSCHANGING, before geometry changes
    bool hasPreparedFrame = false;  // rendered into the back buffer, but presented only after HWND geometry commits
    bool pendingClientResize = false; // geometry committed during the EDT round trip
    bool currentWindowPosResized = false; // current WM_WINDOWPOSCHANGING step changes the window size
    bool inSizeMoveLoop = false;    // WM_ENTERSIZEMOVE..WM_EXITSIZEMOVE, which covers plain moves too
    bool liveResizeEngaged = false; // platform-driven frames active (engaged at loop entry, incl. plain moves)
    bool engageOnMove = false;      // engage at WM_ENTERSIZEMOVE, or only at the first actual resize step
    // WM_MOVING stops during a title-bar hold, but WM_EXITSIZEMOVE only arrives on release.
    // Allow brief gaps between position notifications before returning to normal latency.
    std::atomic<ULONGLONG> moveActiveUntil{0};
    bool stateChangeInFlight = false; // maximize/restore geometry is being animated by the window manager
    bool deferResizeEnd = false;    // let the state-change WindowProc return before resuming the EDT scheduler
    bool sawSizingMessage = false;  // distinguishes an edge resize from a title-bar move that may end in Snap
    SIZE appliedChildSize = {};     // last child size observed on the content HWND; see applyEnforcedChildSize
    bool hasAppliedChildSize = false;
    LONGLONG lastMoveFrameQpc = 0;  // QPC timestamp used to throttle position-message frames
    LONGLONG moveFrameIntervalQpc = 0;
    std::atomic<bool> detached{false};
    unsigned users = 1; // one registration plus each in-flight window procedure
    bool deleteOnDrain = false;
};

static const wchar_t *kLiveResizeStateProp = L"SkikoLiveResizeState";

static LiveResizeState *liveResizeStateFor(HWND hWnd)
{
    return reinterpret_cast<LiveResizeState *>(GetPropW(hWnd, kLiveResizeStateProp));
}

// Save the forwarding address before publishing the hook to the toolkit thread.
// Not SetWindowSubclass, which would chain more cleanly: it must be called from the thread that OWNS the window,
// and we install from the EDT while the AWT frame HWND belongs to the toolkit thread.
static bool installWndProcHook(HWND hWnd, LiveResizeState *state, WNDPROC ours, WNDPROC &original) {
    original = (WNDPROC)GetWindowLongPtrW(hWnd, GWLP_WNDPROC);
    if (!original || !SetPropW(hWnd, kLiveResizeStateProp, (HANDLE)state)) return false;
    if (SetWindowLongPtrW(hWnd, GWLP_WNDPROC, (LONG_PTR)ours)) return true;
    RemovePropW(hWnd, kLiveResizeStateProp);
    return false;
}

// Undoes installWndProcHook. Returns whether successful.
static bool uninstallWndProcHook(HWND hWnd, WNDPROC ours, WNDPROC original) {
    if (!hWnd || !IsWindow(hWnd)) return true;
    if ((WNDPROC)GetWindowLongPtrW(hWnd, GWLP_WNDPROC) != ours) {
        return false;
    }
    if (!SetWindowLongPtrW(hWnd, GWLP_WNDPROC, (LONG_PTR)original)) return false;
    return RemovePropW(hWnd, kLiveResizeStateProp) != nullptr;
}

// Hands a message on to the proc we replaced. A null [original] means we couldn't find our state at all, so there's
// nothing left to hand it to and DefWindowProc is the best available - see the procs below.
static LRESULT forwardToOriginal(WNDPROC original, HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    return original ? CallWindowProcW(original, hWnd, msg, wParam, lParam)
                    : DefWindowProcW(hWnd, msg, wParam, lParam);
}

static JNIEnv *getJniEnv() {
    if (!jvm) return nullptr;
    JNIEnv *env = nullptr;
    if (jvm->GetEnv((void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED)
        jvm->AttachCurrentThread((void **)&env, nullptr);
    return env;
}

// The EDT can dispose the renderer while a window procedure is pumping messages for
// a synchronous frame. Protect lookup and retention together, never a Java or AWT call.
static SRWLOCK resizeStateLock = SRWLOCK_INIT;

static void releaseResizeState(LiveResizeState *state) {
    AcquireSRWLockExclusive(&resizeStateLock);
    const bool last = --state->users == 0;
    ReleaseSRWLockExclusive(&resizeStateLock);
    if (!last) return;
    if (state->renderer) {
        if (JNIEnv *env = getJniEnv()) env->DeleteGlobalRef(state->renderer);
        state->renderer = nullptr;
    }
    // A hook still underneath a third-party subclass must retain its forwarding address.
    if (state->deleteOnDrain) delete state;
}

class ResizeCallback {
public:
    LiveResizeState *state;
    WNDPROC original;

    ResizeCallback(HWND hwnd, bool child) {
        AcquireSRWLockExclusive(&resizeStateLock);
        state = liveResizeStateFor(hwnd);
        original = state ? (child ? state->originalContentProc : state->originalProc) : nullptr;
        if (state && !state->detached) ++state->users;
        else state = nullptr;
        ReleaseSRWLockExclusive(&resizeStateLock);
    }
    ResizeCallback(const ResizeCallback &) = delete;
    ~ResizeCallback() { if (state) releaseResizeState(state); }
};

static void javaOnLiveResizeStarted(LiveResizeState *s) {
    if (s->detached || !s->renderer) return;
    JNIEnv *env = getJniEnv();
    if (!env) return;
    static jmethodID mid = nullptr;
    if (!mid) {
        jclass cls = env->GetObjectClass(s->renderer);
        mid = env->GetMethodID(cls, "onLiveResizeStarted", "()V");
        env->DeleteLocalRef(cls);
    }
    if (mid) env->CallVoidMethod(s->renderer, mid);
    if (env->ExceptionCheck()) { env->ExceptionDescribe(); env->ExceptionClear(); }
}

static void javaOnLiveResizeEnded(LiveResizeState *s) {
    if (s->detached || !s->renderer) return;
    JNIEnv *env = getJniEnv();
    if (!env) return;
    static jmethodID mid = nullptr;
    if (!mid) {
        jclass cls = env->GetObjectClass(s->renderer);
        mid = env->GetMethodID(cls, "onLiveResizeEnded", "(Z)V");
        env->DeleteLocalRef(cls);
    }
    if (mid) env->CallVoidMethod(s->renderer, mid, (jboolean)s->deferResizeEnd);
    if (env->ExceptionCheck()) { env->ExceptionDescribe(); env->ExceptionClear(); }
}

static void javaDrawFrameWhileLiveResizing(LiveResizeState *s, bool isResizeFrame) {
    if (s->detached || !s->renderer) return;
    JNIEnv *env = getJniEnv();
    if (!env) return;
    static jmethodID mid = nullptr;
    if (!mid) {
        jclass cls = env->GetObjectClass(s->renderer);
        mid = env->GetMethodID(cls, "drawFrameWhileLiveResizing", "(IIZ)V");
        env->DeleteLocalRef(cls);
    }
    if (mid) env->CallVoidMethod(s->renderer, mid, (jint)s->lastFrameClientSize.cx, (jint)s->lastFrameClientSize.cy, (jboolean)isResizeFrame);
    if (env->ExceptionCheck()) { env->ExceptionDescribe(); env->ExceptionClear(); }
}

// Keep the child at the maximum size at each resize step to avoid a lagging (when growing)
// or an early (when shrinking) part of the pipeline from drawing or clipping at a too-small size.
static SIZE enforcedChildSizeForResizeStep(SIZE pending, SIZE committed) {
    return { std::max(pending.cx, committed.cx), std::max(pending.cy, committed.cy) };
}

static bool clientAreaFillsWindow(HWND hWnd, SIZE *clientSize = nullptr) {
    RECT windowRect = {};
    RECT clientRect = {};
    if (!GetWindowRect(hWnd, &windowRect) || !GetClientRect(hWnd, &clientRect)) return false;
    const SIZE size = { clientRect.right - clientRect.left, clientRect.bottom - clientRect.top };
    if (clientSize) *clientSize = size;
    return windowRect.right - windowRect.left == size.cx && windowRect.bottom - windowRect.top == size.cy;
}

static void applyEnforcedChildSize(LiveResizeState *s) {
    if (s->detached || !s->contentHwnd) return;
    // appliedChildSize tracks the content HWND's real size (kept current by its WM_WINDOWPOSCHANGED), so this
    // only sends a SetWindowPos when the child actually diverged - e.g. Swing's async doLayout landing mid-hold -
    // and not once per WM_PAINT frame of a plain move.
    if (s->hasAppliedChildSize &&
        s->appliedChildSize.cx == s->enforcedChildSize.cx &&
        s->appliedChildSize.cy == s->enforcedChildSize.cy) return;
    SetWindowPos(s->contentHwnd, nullptr, 0, 0, s->enforcedChildSize.cx, s->enforcedChildSize.cy,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER |
                 SWP_NOCOPYBITS | SWP_NOREDRAW);
    s->appliedChildSize = s->enforcedChildSize;
    s->hasAppliedChildSize = true;
}

static void javaPresentPreparedLiveResizeFrame(LiveResizeState *s) {
    if (s->detached || !s->renderer) return;
    JNIEnv *env = getJniEnv();
    if (!env) return;
    static jmethodID mid = nullptr;
    if (!mid) {
        jclass cls = env->GetObjectClass(s->renderer);
        mid = env->GetMethodID(cls, "presentPreparedLiveResizeFrame", "()V");
        env->DeleteLocalRef(cls);
    }
    if (mid) env->CallVoidMethod(s->renderer, mid);
    if (env->ExceptionCheck()) { env->ExceptionDescribe(); env->ExceptionClear(); }
}

static void javaDiscardPreparedLiveResizeFrame(LiveResizeState *s) {
    if (s->detached || !s->renderer) return;
    JNIEnv *env = getJniEnv();
    if (!env) return;
    static jmethodID mid = nullptr;
    if (!mid) {
        jclass cls = env->GetObjectClass(s->renderer);
        mid = env->GetMethodID(cls, "discardPreparedLiveResizeFrame", "()V");
        env->DeleteLocalRef(cls);
    }
    if (mid) env->CallVoidMethod(s->renderer, mid);
    if (env->ExceptionCheck()) { env->ExceptionDescribe(); env->ExceptionClear(); }
}

static void beginSystemStateChange(LiveResizeState *s) {
    s->moveActiveUntil = 0;
    s->pendingClientResize = false;
    s->stateChangeInFlight = true;
    s->deferResizeEnd = true;
    s->preRenderedFrameSize = {};
    if (s->hasPreparedFrame) {
        javaDiscardPreparedLiveResizeFrame(s);
        s->hasPreparedFrame = false;
    }
}

static void driveMoveFrame(LiveResizeState *s) {
    javaDrawFrameWhileLiveResizing(s, /*isResizeFrame*/ false);
}

static void renderPendingResizeFrame(LiveResizeState *s, SIZE pendingSize) {
    s->moveActiveUntil = 0;
    if (!s->liveResizeEngaged)
    {
        s->liveResizeEngaged = true;
        javaOnLiveResizeStarted(s); // must quiesce the async EDT renders before the first render here
    }
    RECT committed; GetClientRect(s->frameHwnd, &committed);
    s->enforcedChildSize = enforcedChildSizeForResizeStep(
        pendingSize,
        { committed.right - committed.left, committed.bottom - committed.top }
    );
    s->lastFrameClientSize = pendingSize;
    applyEnforcedChildSize(s);
    javaDrawFrameWhileLiveResizing(s, /*isResizeFrame*/ true);
    s->hasPreparedFrame = !s->detached && s->inSizeMoveLoop && s->liveResizeEngaged && !s->stateChangeInFlight;
}

static void prepareFullWindowResizeFrame(LiveResizeState *s, const WINDOWPOS &pos) {
    if (!s->inSizeMoveLoop || s->stateChangeInFlight || pos.cx <= 0 || pos.cy <= 0 || isPumpingEdt()) return;
    if (s->preRenderedFrameSize.cx == pos.cx && s->preRenderedFrameSize.cy == pos.cy) return;

    SIZE clientSize;
    if (!IsWindowVisible(s->frameHwnd) || !clientAreaFillsWindow(s->frameHwnd, &clientSize)) return;

    // Title-bar moves can omit SWP_NOSIZE until WM_WINDOWPOSCHANGED. An unchanged proposal must
    // not pause the normal scheduler. A proposal adjusted back to the committed size can
    // still require replacing a prepared frame.
    if (!s->hasPreparedFrame && pos.cx == clientSize.cx && pos.cy == clientSize.cy) return;

    const SIZE pendingSize = { pos.cx, pos.cy };
    renderPendingResizeFrame(s, pendingSize);
    if (s->hasPreparedFrame) s->preRenderedFrameSize = pendingSize;
}

// Usually WM_WINDOWPOSCHANGING already prepared this size. A nested SetWindowPos can
// also commit while the EDT is busy drawing. Reconcile it on the next safe paint.
static void finishCommittedResize(LiveResizeState *s) {
    RECT client = {};
    if (!GetClientRect(s->frameHwnd, &client)) return;
    const SIZE size = { client.right - client.left, client.bottom - client.top };
    if (size.cx <= 0 || size.cy <= 0) return;
    const bool catchUp = s->pendingClientResize;
    s->pendingClientResize = false;
    s->preRenderedFrameSize = {};
    if (s->lastFrameClientSize.cx != size.cx || s->lastFrameClientSize.cy != size.cy ||
        (catchUp && !s->hasPreparedFrame)) {
        renderPendingResizeFrame(s, size);
    }
    if (s->detached || !s->liveResizeEngaged || s->stateChangeInFlight) return;
    if (!s->pendingClientResize) {
        s->enforcedChildSize = size;
        applyEnforcedChildSize(s);
    }
    if (s->hasPreparedFrame) {
        if (s->pendingClientResize) javaDiscardPreparedLiveResizeFrame(s);
        else javaPresentPreparedLiveResizeFrame(s);
        s->hasPreparedFrame = false;
    }
}

// DXGI clips the presented buffer to the child, so the child's size AT THE PRESENT bounds what reaches the screen.
// This prevents the wrong size from being applied to the child during live resize.
static LRESULT CALLBACK LiveResizeContentWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ResizeCallback call(hWnd, /*child*/ true);
    LiveResizeState *s = call.state;
    if (!s) return forwardToOriginal(call.original, hWnd, msg, wParam, lParam);
    if (msg == WM_WINDOWPOSCHANGING && s->liveResizeEngaged && !s->stateChangeInFlight) {
        WINDOWPOS *p = (WINDOWPOS *)lParam;
        if (!(p->flags & SWP_NOSIZE))
        {
            p->cx = static_cast<int>(s->enforcedChildSize.cx);
            p->cy = static_cast<int>(s->enforcedChildSize.cy);
            // The child is backed exclusively by a flip-model DirectComposition swap chain. Preserving its old GDI
            // client bits or asking AWT to repaint between ResizeBuffers and Present can briefly expose a copied old
            // edge (ghosting) or the window background (a white seam). The synchronous Direct3D frame below replaces
            // the complete client area, so suppress both legacy paths for the duration of the resize step.
            p->flags |= SWP_NOCOPYBITS | SWP_NOREDRAW;
        }
    }
    const LRESULT result = forwardToOriginal(s->originalContentProc, hWnd, msg, wParam, lParam);
    if (msg == WM_WINDOWPOSCHANGED && !s->detached) {
        // Track the child's real size so applyEnforcedChildSize can tell our own no-op repeats from a genuine
        // divergence (e.g. Swing's async doLayout landing mid-resize) that must be re-asserted.
        WINDOWPOS *wp = (WINDOWPOS *)lParam;
        if (wp && !(wp->flags & SWP_NOSIZE)) {
            s->appliedChildSize = { wp->cx, wp->cy };
            s->hasAppliedChildSize = true;
        }
        if (s->liveResizeEngaged) {
            // Clear a stale AWT clip. SetWindowRgn sends WM_WINDOWPOSCHANGED itself,
            // so clearing an already unrestricted child would re-enter this handler.
            RECT bounds;
            if (GetWindowRgnBox(hWnd, &bounds) != ERROR) {
                SetWindowRgn(hWnd, nullptr, FALSE);
            }
        }
    }
    return result;
}

static LRESULT CALLBACK LiveResizeWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ResizeCallback call(hWnd, /*child*/ false);
    LiveResizeState *s = call.state;
    if (!s) return forwardToOriginal(call.original, hWnd, msg, wParam, lParam);
    switch (msg)
    {
        case WM_ERASEBKGND:
            if (s->inSizeMoveLoop) return 1;
            break;
        case WM_ENTERSIZEMOVE: {
            s->moveActiveUntil = 0;
            s->inSizeMoveLoop = true;
            s->liveResizeEngaged = false;
            s->preRenderedFrameSize = {};
            s->hasPreparedFrame = false;
            s->pendingClientResize = false;
            s->currentWindowPosResized = false;
            s->stateChangeInFlight = false;
            s->deferResizeEnd = false;
            s->sawSizingMessage = false;
            s->hasAppliedChildSize = false;
            LARGE_INTEGER qpcFrequency;
            QueryPerformanceFrequency(&qpcFrequency);
            s->lastMoveFrameQpc = 0;
            s->moveFrameIntervalQpc = std::max<LONGLONG>(1, qpcFrequency.QuadPart * 8 / 1000);
            RECT rc; GetClientRect(hWnd, &rc);
            const SIZE clientSize = { rc.right - rc.left, rc.bottom - rc.top };
            s->enforcedChildSize = enforcedChildSizeForResizeStep(clientSize, clientSize);
            s->lastFrameClientSize = clientSize;
            // A plain title-bar drag never changes the client size, so it never reaches renderPendingResizeFrame -
            // the old sole engagement point - and its frames stayed on the EDT scheduler, which the modal move
            // loop starves with input-rate position messages. Engage at loop entry instead: the scheduler pauses
            // and position changes pull move frames while coalesced WM_PAINT covers resize holds.
            if (s->engageOnMove) {
                s->liveResizeEngaged = true;
                javaOnLiveResizeStarted(s);
            }
            break;
        }
        case WM_MOVING: {
            constexpr ULONGLONG moveGraceMs = 50;
            const bool moving = s->inSizeMoveLoop && !s->liveResizeEngaged && !s->stateChangeInFlight;
            s->moveActiveUntil.store(moving ? GetTickCount64() + moveGraceMs : 0, std::memory_order_relaxed);
            break;
        }
        case WM_SIZING:
            s->moveActiveUntil = 0;
            s->sawSizingMessage = true;
            break;
        case WM_SYSCOMMAND: {
            const WPARAM command = wParam & 0xfff0;
            if (
                s->inSizeMoveLoop &&
                (command == SC_MAXIMIZE || command == SC_RESTORE)
            ) {
                beginSystemStateChange(s);
            }
            break;
        }
        case WM_WINDOWPOSCHANGING: {
            WINDOWPOS *windowPos = (WINDOWPOS *)lParam;
            const bool resized = windowPos && !(windowPos->flags & SWP_NOSIZE);
            s->currentWindowPosResized = resized;
            // Windows marks maximize/restore placement with the long-standing SWP_STATECHANGED bit. Blocking this
            // message on Compose layout, ResizeBuffers or DwmFlush makes the Snap preview retract first and leaves
            // a visible pause before DWM can begin its own maximize animation. Let the system commit this transition
            // immediately; the old surface is suitable for DWM's transition snapshot and is repainted afterwards.
            constexpr UINT kSwpStateChanged = 0x8000;
            if (
                s->inSizeMoveLoop && resized &&
                ((windowPos->flags & kSwpStateChanged) != 0 || IsZoomed(hWnd))
            ) {
                beginSystemStateChange(s);
            }
            // For custom-decorated windows whose client fills the frame, WINDOWPOS already carries the exact next
            // client size and arrives before WM_NCCALCSIZE. Render here while GetWindowRect and DWM still expose the
            // committed geometry; otherwise a screen sampler (and, on a fast drag, the user) can observe the new
            // outer edge during the few milliseconds spent laying out and presenting from WM_NCCALCSIZE.
            if (resized) prepareFullWindowResizeFrame(s, *windowPos);
            LRESULT result = forwardToOriginal(s->originalProc, hWnd, msg, wParam, lParam);
            // The original procedure may constrain WINDOWPOS. Render its adjusted size before returning as well.
            if (resized && !s->detached) prepareFullWindowResizeFrame(s, *windowPos);
            return result;
        }
        case WM_WINDOWPOSCHANGED: {
            WINDOWPOS *windowPos = (WINDOWPOS *)lParam;
            const bool resized = windowPos && !(windowPos->flags & SWP_NOSIZE);
            const bool completedSystemStateChange = s->stateChangeInFlight;
            const LRESULT result = forwardToOriginal(s->originalProc, hWnd, msg, wParam, lParam);
            if (s->detached) return result;
            if (completedSystemStateChange) {
                // Nested child sizing from the original procedure has now observed stateChangeInFlight and was left
                // to AWT. Resume platform-driven move frames for any drag that continues after a restore transition.
                s->stateChangeInFlight = false;
                s->currentWindowPosResized = false;
                s->preRenderedFrameSize = {};
                return result;
            }
            if (s->inSizeMoveLoop && s->liveResizeEngaged && !resized && !isPumpingEdt()) {
                LARGE_INTEGER now;
                QueryPerformanceCounter(&now);
                const bool frameDue =
                    s->lastMoveFrameQpc == 0 || now.QuadPart - s->lastMoveFrameQpc >= s->moveFrameIntervalQpc;
                if (frameDue) {
                    s->lastMoveFrameQpc = now.QuadPart;
                    if (s->hasPreparedFrame) {
                        javaPresentPreparedLiveResizeFrame(s);
                        s->hasPreparedFrame = false;
                    }
                    applyEnforcedChildSize(s);
                    driveMoveFrame(s);
                }
            }
            if (s->inSizeMoveLoop && s->liveResizeEngaged && resized) {
                if (isPumpingEdt()) {
                    // The EDT can be blocked sending us this very message.
                    s->pendingClientResize = true;
                    InvalidateRect(hWnd, nullptr, FALSE);
                } else {
                    finishCommittedResize(s);
                }
            }
            return result;
        }
        case WM_NCCALCSIZE: {
            NCCALCSIZE_PARAMS *p = wParam ? (NCCALCSIZE_PARAMS *)lParam : nullptr;
            // Custom-decorated windows can make their client area fill the whole frame. A lower procedure in the
            // chain (notably AWT's) may still subtract the standard caption and borders from rgrc[0], even though a
            // later outer procedure restores the full-client result. Preserve the proposed frame rect before
            // forwarding so the synchronous frame covers the client area that will actually be committed.
            const bool fullWindowClient = p && clientAreaFillsWindow(hWnd);
            const RECT proposedFrameRect = p ? p->rgrc[0] : RECT{};
            LRESULT r = forwardToOriginal(s->originalProc, hWnd, msg, wParam, lParam);
            if (s->detached) return r;
            // isPumpingEdt(): our own render re-enters here, because the EDT's SetWindowPos is SENT back to this
            // thread. Starting a second round-trip would deadlock against the EDT already blocked in SendMessage.
            bool renderedResizeFrame = false;
            if (
                s->inSizeMoveLoop && s->currentWindowPosResized && !s->stateChangeInFlight && wParam &&
                IsWindowVisible(hWnd) && !isPumpingEdt()
            )
            {
                RECT c = fullWindowClient ? proposedFrameRect : p->rgrc[0];
                const SIZE pendingSize = { c.right - c.left, c.bottom - c.top };
                RECT committed = {};
                GetClientRect(hWnd, &committed);
                const SIZE committedSize = {
                    committed.right - committed.left,
                    committed.bottom - committed.top
                };
                const bool sizeChanged =
                    pendingSize.cx != committedSize.cx || pendingSize.cy != committedSize.cy;
                const bool alreadyRendered =
                    s->preRenderedFrameSize.cx == pendingSize.cx && s->preRenderedFrameSize.cy == pendingSize.cy;
                if (sizeChanged && !alreadyRendered) {
                    renderPendingResizeFrame(s, pendingSize);
                }
                if (sizeChanged) {
                    s->preRenderedFrameSize = {};
                    renderedResizeFrame = true;
                }
            }
            // WM_NCCALCSIZE otherwise preserves/copies the old client image into the resized window. We have already
            // presented a complete frame for the proposed size, so invalidate the legacy saved-bits path instead.
            return renderedResizeFrame ? WVR_REDRAW : r;
        }
        case WM_PAINT:
            // Drives frames while the drag is paused and no WM_NCCALCSIZE fires. It has to be WM_PAINT: a
            // self-reposting POSTED message outranks the modal loop's queued input and locks the drag up, and
            // peek-and-yield is no alternative because that loop's input is invisible to PeekMessage from in here
            // (both tried). Only WM_PAINT sits below input and so cannot starve the drag. needRender re-arms it by
            // invalidating the frame.
            if (
                s->inSizeMoveLoop && s->liveResizeEngaged &&
                !s->stateChangeInFlight && !isPumpingEdt()
            ) {
                ValidateRect(hWnd, nullptr); // before rendering, so the re-arm below isn't cleared
                // A resize frame is intentionally left in the back buffer until WM_WINDOWPOSCHANGED. Do not let a
                // nested/early paint advance the swap chain between preparation and that matching geometry commit.
                if (s->hasPreparedFrame) return 0;
                if (s->pendingClientResize) {
                    finishCommittedResize(s);
                    return 0;
                }
                // A hold is where Swing's async doLayout lands, so the size has to be re-asserted here too.
                applyEnforcedChildSize(s);
                driveMoveFrame(s);
                return 0;
            }
            break;
        case WM_EXITSIZEMOVE:
            s->moveActiveUntil = 0;
            // Snap may choose the maximize placement only after WM_EXITSIZEMOVE. A title-bar move therefore has
            // no state-change WINDOWPOS to detect yet, but synchronously resuming Compose here would still sit
            // between release and DWM's transition. A real edge resize emits WM_SIZING and keeps its synchronous
            // final frame; a pure move returns immediately and resumes the scheduler from the EDT queue.
            s->deferResizeEnd = s->deferResizeEnd || !s->sawSizingMessage || isPumpingEdt();
            if (s->liveResizeEngaged && s->hasPreparedFrame) {
                if (s->deferResizeEnd) {
                    javaDiscardPreparedLiveResizeFrame(s);
                } else {
                    // Commit the last edge-resize proposal before the scheduler takes over its buffer.
                    RECT rc = {};
                    GetClientRect(hWnd, &rc);
                    s->enforcedChildSize = { rc.right - rc.left, rc.bottom - rc.top };
                    applyEnforcedChildSize(s);
                    javaPresentPreparedLiveResizeFrame(s);
                }
                s->hasPreparedFrame = false;
            }
            s->inSizeMoveLoop = false;
            s->preRenderedFrameSize = {};
            if (s->liveResizeEngaged) {
                s->liveResizeEngaged = false;
                // AWT owns child placement during a DWM state transition. Reasserting it synchronously here delays
                // the system animation; the deferred EDT validation below will settle the final hierarchy instead.
                if (s->contentHwnd && !s->deferResizeEnd) {
                    RECT rc; GetClientRect(hWnd, &rc);
                    SetWindowPos(s->contentHwnd, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top,
                                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
                }
                javaOnLiveResizeEnded(s);
            }
            s->stateChangeInFlight = false;
            s->deferResizeEnd = false;
            s->sawSizingMessage = false;
            break;
        case WM_DESTROY:
        case WM_NCDESTROY:
            s->moveActiveUntil = 0;
            // A test failure or application close can tear the window down before the modal sizing loop emits its
            // normal exit message. Do not start further EDT round-trips from teardown geometry messages.
            s->inSizeMoveLoop = false;
            s->liveResizeEngaged = false;
            s->preRenderedFrameSize = {};
            s->hasPreparedFrame = false;
            s->currentWindowPosResized = false;
            s->stateChangeInFlight = false;
            s->deferResizeEnd = false;
            s->sawSizingMessage = false;
            break;
    }
    return forwardToOriginal(s->originalProc, hWnd, msg, wParam, lParam);
}
// ===================== end Direct3D synchronous live-resize =====================

extern "C"
{
    HRESULT D3D12CreateDevice(
        IUnknown *pAdapter,
        D3D_FEATURE_LEVEL MinimumFeatureLevel,
        REFIID riid,
        void **ppDevice)
    {
        typedef HRESULT (*D3D12CreateDevice_t)(
            IUnknown * pAdapter,
            D3D_FEATURE_LEVEL MinimumFeatureLevel,
            REFIID riid,
            void **ppDevice);
        static D3D12CreateDevice_t impl = nullptr;
        if (!impl)
        {
            auto d3d12dll = LoadLibrary(TEXT("D3D12.dll"));
            if (!d3d12dll)
                return E_NOTIMPL;
            impl = (D3D12CreateDevice_t)GetProcAddress(d3d12dll, "D3D12CreateDevice");
            if (!impl)
                return E_NOTIMPL;
        }
        return impl(pAdapter, MinimumFeatureLevel, riid, ppDevice);
    }

    HRESULT D3D12SerializeRootSignature(
        const D3D12_ROOT_SIGNATURE_DESC *pRootSignature,
        D3D_ROOT_SIGNATURE_VERSION Version,
        ID3DBlob **ppBlob,
        ID3DBlob **ppErrorBlob)
    {
        typedef HRESULT (*D3D12SerializeRootSignature_t)(
            const D3D12_ROOT_SIGNATURE_DESC *pRootSignature,
            D3D_ROOT_SIGNATURE_VERSION Version,
            ID3DBlob **ppBlob,
            ID3DBlob **ppErrorBlob);
        static D3D12SerializeRootSignature_t impl = nullptr;
        if (!impl)
        {
            auto d3d12dll = LoadLibrary(TEXT("D3D12.dll"));
            if (!d3d12dll)
                return E_NOTIMPL;
            impl = (D3D12SerializeRootSignature_t)GetProcAddress(d3d12dll, "D3D12SerializeRootSignature");
            if (!impl)
                return E_NOTIMPL;
        }
        return impl(pRootSignature, Version, ppBlob, ppErrorBlob);
    }

    HRESULT CreateDXGIFactory1(
        REFIID riid,
        void **ppFactory)
    {
        typedef HRESULT (*CreateDXGIFactory1_t)(
            REFIID riid,
            void **ppFactory);
        static CreateDXGIFactory1_t impl = nullptr;
        if (!impl)
        {
            auto dxgidll = LoadLibrary(TEXT("Dxgi.dll"));
            if (!dxgidll)
                return E_NOTIMPL;
            impl = (CreateDXGIFactory1_t)GetProcAddress(dxgidll, "CreateDXGIFactory1");
            if (!impl)
                return E_NOTIMPL;
        }
        return impl(riid, ppFactory);
    }

    HRESULT CreateDXGIFactory2(
        UINT Flags,
        REFIID riid,
        void **ppFactory)
    {
        typedef HRESULT (*CreateDXGIFactory2_t)(
            UINT Flags,
            REFIID riid,
            void **ppFactory);
        static CreateDXGIFactory2_t impl = nullptr;
        if (!impl)
        {
            auto dxgidll = LoadLibrary(TEXT("Dxgi.dll"));
            if (!dxgidll)
                return E_NOTIMPL;
            impl = (CreateDXGIFactory2_t)GetProcAddress(dxgidll, "CreateDXGIFactory2");
            if (!impl)
                return E_NOTIMPL;
        }
        return impl(Flags, riid, ppFactory);
    }

    HRESULT D3DCompile(
        LPCVOID pSrcData,
        SIZE_T SrcDataSize,
        LPCSTR pSourceName,
        const D3D_SHADER_MACRO *pDefines,
        ID3DInclude *pInclude,
        LPCSTR pEntrypoint,
        LPCSTR pTarget,
        UINT Flags1,
        UINT Flags2,
        ID3DBlob **ppCode,
        ID3DBlob **ppErrorMsgs)
    {
        typedef HRESULT (*D3DCompile_t)(
            LPCVOID pSrcData,
            SIZE_T SrcDataSize,
            LPCSTR pSourceName,
            const D3D_SHADER_MACRO *pDefines,
            ID3DInclude *pInclude,
            LPCSTR pEntrypoint,
            LPCSTR pTarget,
            UINT Flags1,
            UINT Flags2,
            ID3DBlob **ppCode,
            ID3DBlob **ppErrorMsgs);
        static D3DCompile_t impl = nullptr;
        if (!impl)
        {
            auto d3dcompilerdll = LoadLibrary(TEXT("d3dcompiler_47.dll"));
            if (!d3dcompilerdll)
                return E_NOTIMPL;
            impl = (D3DCompile_t)GetProcAddress(d3dcompilerdll, "D3DCompile");
            if (!impl)
                return E_NOTIMPL;
        }
        return impl(pSrcData, SrcDataSize, pSourceName, pDefines, pInclude, pEntrypoint, pTarget, Flags1, Flags2, ppCode, ppErrorMsgs);
    }

    bool isAdapterSupported(JNIEnv *env, jobject renderer, IDXGIAdapter1 *hardwareAdapter) {
        DXGI_ADAPTER_DESC1 desc;
        hardwareAdapter->GetDesc1(&desc);
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
            return false;
        }

        std::wstring tmp(desc.Description);
        std::string name(tmp.begin(), tmp.end());
        jstring jname = env->NewStringUTF(name.c_str());

        static jclass cls = (jclass) env->NewGlobalRef(env->FindClass("org/jetbrains/skiko/renderer/Direct3DRenderer"));
        static jmethodID method = env->GetMethodID(cls, "isAdapterSupported", "(Ljava/lang/String;)Z");

        return env->CallBooleanMethod(renderer, method, jname);
    }

    JNIEXPORT jlong JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_chooseAdapter(
            JNIEnv *env, jobject renderer, jint adapterPriority) {
        Microsoft::WRL::ComPtr<IDXGIFactory4> deviceFactory;
        if (!SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&deviceFactory)))) {
            return 0;
        }

        Microsoft::WRL::ComPtr<IDXGIFactory6> factory6;
        if (!SUCCEEDED(deviceFactory->QueryInterface(IID_PPV_ARGS(&factory6)))) {
            return 0;
        }

        for (UINT adapterIndex = 0;; ++adapterIndex) {
            IDXGIAdapter1 *adapter = nullptr;
            if (!SUCCEEDED(factory6->EnumAdapterByGpuPreference(adapterIndex, (DXGI_GPU_PREFERENCE) adapterPriority, IID_PPV_ARGS(&adapter)))) {
                break;
            }
            if (
                SUCCEEDED(D3D12CreateDevice(adapter, minSupportedFeatureLevel, _uuidof(ID3D12Device), nullptr)) &&
                isAdapterSupported(env, renderer, adapter)
            ) {
                return toJavaPointer(adapter);
            } else {
                adapter->Release();
            }
        }

        return 0;
    }

    JNIEXPORT jboolean JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_isNonLayeredWindow(
        JNIEnv*, jobject, jlong windowHandle
    ) {
        const HWND window = GetAncestor(fromJavaPointer<HWND>(windowHandle), GA_ROOT);
        if (window == nullptr) {
            return JNI_FALSE;
        }

        SetLastError(ERROR_SUCCESS);
        const LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE);
        if (style == 0 && GetLastError() != ERROR_SUCCESS) {
            return JNI_FALSE;
        }
        return (style & WS_EX_LAYERED) == 0;
    }

    JNIEXPORT jlong JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_createDirectXDevice(
        JNIEnv *env, jobject renderer, jlong adapterPtr, jlong contentHandle, jlong compositionTargetHandle,
        jboolean transparency) {
        Microsoft::WRL::ComPtr<IDXGIFactory4> deviceFactory;
        if (!SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&deviceFactory)))) {
            return 0;
        }
        if (adapterPtr == 0) {
            return 0;
        }
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        adapter.Attach((IDXGIAdapter1 *) adapterPtr);

        D3D_FEATURE_LEVEL maxSupportedFeatureLevel = minSupportedFeatureLevel;

        for (int i = 0; i < _countof(featureLevels); i++) {
            if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), featureLevels[i], _uuidof(ID3D12Device), nullptr))) {
                maxSupportedFeatureLevel = featureLevels[i];
                break;
            }
        }

        Microsoft::WRL::ComPtr<ID3D12Device> device;
        if (!SUCCEEDED(D3D12CreateDevice(adapter.Get(), maxSupportedFeatureLevel, IID_PPV_ARGS(&device)))) {
            return 0;
        }

        // Create the command queue
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
        D3D12_COMMAND_QUEUE_DESC queueDesc = {};
        queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;

        if (!SUCCEEDED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))) {
            return 0;
        }

        HWND contentHWnd = fromJavaPointer<HWND>(contentHandle);
        HWND hWnd = fromJavaPointer<HWND>(compositionTargetHandle);
        DirectXDevice *d3dDevice = new DirectXDevice();
        d3dDevice->adapter = adapter;
        d3dDevice->device = device;
        d3dDevice->queue = queue;
        d3dDevice->hWnd = hWnd;

        if (transparency) {
            // Keep input transparency on the AWT content peer. The optional top-level composition target must remain
            // hit-testable or the whole application window would become click-through.
            const LONG style = GetWindowLong(contentHWnd, GWL_EXSTYLE);
            SetWindowLong(contentHWnd, GWL_EXSTYLE, style | WS_EX_TRANSPARENT);
        }

        return toJavaPointer(d3dDevice);
    }

    JNIEXPORT jboolean JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_initSwapChain(
        JNIEnv *env, jobject renderer, jlong devicePtr, jint width, jint height, jboolean transparency, jboolean synchronousLiveResize)
    {
        __try
        {
            DirectXDevice *d3dDevice = fromJavaPointer<DirectXDevice *>(devicePtr);
            const bool composition = d3dDevice->initSwapChain((UINT) width, (UINT) height, transparency, synchronousLiveResize);
            if (!d3dDevice->swapChain) {
                throwJavaRenderExceptionWithMessage(env, __FUNCTION__, "Could not create a Direct3D swap chain.");
                return JNI_FALSE;
            }
            return composition;
        }
        __except(EXCEPTION_EXECUTE_HANDLER) {
            auto code = GetExceptionCode();
            throwJavaRenderExceptionByExceptionCode(env, __FUNCTION__, code);
            return JNI_FALSE;
        }
    }

    JNIEXPORT void JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_initFence(
        JNIEnv *env, jobject renderer, jlong devicePtr)
    {
        __try
        {
            DirectXDevice *d3dDevice = fromJavaPointer<DirectXDevice *>(devicePtr);
            if (FAILED(d3dDevice->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&d3dDevice->fence)))) {
                throwJavaRenderExceptionWithMessage(env, __FUNCTION__, "Could not create a Direct3D fence.");
                return;
            }
            d3dDevice->fenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
            if (!d3dDevice->fenceEvent) {
                throwJavaRenderExceptionWithMessage(env, __FUNCTION__, "Could not create a Direct3D fence event.");
            }
        }
        __except(EXCEPTION_EXECUTE_HANDLER) {
            auto code = GetExceptionCode();
            throwJavaRenderExceptionByExceptionCode(env, __FUNCTION__, code);
        }
    }

    JNIEXPORT jlong JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_getDirectXDevice(
        JNIEnv *env, jobject renderer, jlong devicePtr)
    {
        DirectXDevice *d3dDevice = fromJavaPointer<DirectXDevice *>(devicePtr);
        return toJavaPointer(d3dDevice->device.Get());
    }

    JNIEXPORT jlong JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_getDirectXCommandQueue(
        JNIEnv *env, jobject renderer, jlong devicePtr)
    {
        DirectXDevice *d3dDevice = fromJavaPointer<DirectXDevice *>(devicePtr);
        return toJavaPointer(d3dDevice->queue.Get());
    }

    JNIEXPORT jlong JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_getDirectXBackBuffer(
        JNIEnv *env, jobject renderer, jlong devicePtr, jint backBufferIndex)
    {
        DirectXDevice *d3dDevice = fromJavaPointer<DirectXDevice *>(devicePtr);
        if (backBufferIndex < 0 || backBufferIndex >= BuffersCount) {
            throwJavaRenderExceptionWithMessage(env, __FUNCTION__, "Invalid Direct3D back buffer index.");
            return 0;
        }
        auto &buffer = d3dDevice->buffers[backBufferIndex];
        if (!buffer && (FAILED(d3dDevice->swapChain->GetBuffer(backBufferIndex, IID_PPV_ARGS(&buffer))) || !buffer)) {
            throwJavaRenderExceptionWithMessage(env, __FUNCTION__, "Could not obtain a Direct3D back buffer.");
            return 0;
        }
        return toJavaPointer(buffer.Get());
    }

    // A frame-latency waitable swap chain has to be waited before rendering every frame, including the first one.
    // This bounds presentation latency. A separate fence protects reuse of the actual back buffer.
    JNIEXPORT void JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_waitForNextFrame(
        JNIEnv *env, jobject renderer, jlong devicePtr, jboolean allowExtraFrame)
    {
        DirectXDevice *d3dDevice = fromJavaPointer<DirectXDevice *>(devicePtr);
        if (!d3dDevice || d3dDevice->frameLatencyWaitableObject == NULL) return;
        // Only scheduled, vsynced move frames with stable geometry can run one frame ahead.
        // Restore single-frame latency before the next resize or immediate draw.
        const UINT latency = allowExtraFrame ? 2 : 1;
        if (latency != d3dDevice->frameLatency &&
            SUCCEEDED(d3dDevice->swapChain->SetMaximumFrameLatency(latency))) {
            d3dDevice->frameLatency = latency;
        }
        if (!d3dDevice->frameLatencyAcquired) {
            d3dDevice->frameLatencyAcquired =
                WaitForSingleObjectEx(d3dDevice->frameLatencyWaitableObject, 100, FALSE) == WAIT_OBJECT_0;
        }
    }

    // Called after Present from WM_WINDOWPOSCHANGED, when the matching HWND and child geometry is already committed.
    // Wait for the D3D12 work that produced the buffer, then cross a DWM composition boundary before allowing the
    // next resize step. Presenting any earlier shows future-sized pixels in old bounds; returning any earlier lets
    // the enlarged bounds become visible while this Present is still queued.
    JNIEXPORT void JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_waitForComposition(
        JNIEnv *env, jobject renderer, jlong devicePtr)
    {
        DirectXDevice *d3dDevice = fromJavaPointer<DirectXDevice *>(devicePtr);
        if (d3dDevice && d3dDevice->fence.Get() != nullptr) {
            if (!d3dDevice->waitForLastFrame()) {
                throwJavaRenderExceptionWithMessage(env, __FUNCTION__, "Could not wait for Direct3D composition.");
                return;
            }
        }
        DwmFlush();
    }

    // A Snap transition can supersede a resize frame before its matching WM_WINDOWPOSCHANGED. The frame's Skia
    // commands have already been submitted, but its fence is normally signalled only after Present. Signal it
    // directly so ResizeBuffers can safely release the old buffers without presenting pixels for stale geometry.
    JNIEXPORT void JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_discardPreparedFrame(
        JNIEnv *env, jobject renderer, jlong devicePtr)
    {
        DirectXDevice *d3dDevice = fromJavaPointer<DirectXDevice *>(devicePtr);
        if (d3dDevice && d3dDevice->fence.Get() != nullptr) {
            if (!d3dDevice->signalFrame()) {
                throwJavaRenderExceptionWithMessage(env, __FUNCTION__, "Could not retire a discarded Direct3D frame.");
            }
        }
    }

    JNIEXPORT jboolean JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_isWindowMoving(
        JNIEnv *, jobject, jlong handle, jboolean withVsync)
    {
        auto *state = fromJavaPointer<LiveResizeState *>(handle);
        const ULONGLONG until = state->moveActiveUntil.load(std::memory_order_relaxed);
        return until != 0 && (withVsync || GetTickCount64() < until);
    }

    // Arms the WM_PAINT hold path. Repeated calls coalesce into one update region, so no explicit gate is needed.
    JNIEXPORT void JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_postLiveResizeRender(
        JNIEnv *env, jobject renderer, jlong handle)
    {
        LiveResizeState *s = fromJavaPointer<LiveResizeState *>(handle);
        if (s && s->frameHwnd) InvalidateRect(s->frameHwnd, nullptr, FALSE);
    }

    JNIEXPORT void JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_resizeBuffers(
        JNIEnv *env, jobject renderer, jlong devicePtr, jint width, jint height)
    {
        __try {
            DirectXDevice *d3dDevice = fromJavaPointer<DirectXDevice *>(devicePtr);
            if (!d3dDevice->waitForLastFrame()) {
                throwJavaRenderExceptionWithMessage(env, __FUNCTION__, "Could not retire Direct3D buffers before resize.");
                return;
            }
            for (int i = 0; i < BuffersCount; i++) {
                d3dDevice->buffers[i].Reset();
            }
            const HRESULT result = d3dDevice->swapChain->ResizeBuffers(
                BuffersCount,
                width,
                height,
                DXGI_FORMAT_R8G8B8A8_UNORM,
                d3dDevice->swapChainFlags
            );
            if (FAILED(result)) {
                throwJavaRenderExceptionWithMessage(env, __FUNCTION__, "Could not resize the Direct3D back buffers.");
            }
        }
        __except(EXCEPTION_EXECUTE_HANDLER) {
            auto code = GetExceptionCode();
            throwJavaRenderExceptionByExceptionCode(env, __FUNCTION__, code);
        }
    }

    JNIEXPORT void JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_swap(
        JNIEnv *env, jobject renderer, jlong devicePtr, jboolean isVsyncEnabled)
    {
        __try
        {
            DirectXDevice *d3dDevice = fromJavaPointer<DirectXDevice *>(devicePtr);
            // 1 value in [Present(1, 0)] enables vblank wait so this is how vertical sync works in DirectX.
            const HRESULT result = d3dDevice->swapChain->Present((int)isVsyncEnabled, 0);
            d3dDevice->frameLatencyAcquired = false;
            if (!d3dDevice->signalFrame() || FAILED(result)) {
                throwJavaRenderExceptionWithMessage(env, __FUNCTION__, "Could not present a Direct3D frame.");
            }
        }
        __except(EXCEPTION_EXECUTE_HANDLER) {
            auto code = GetExceptionCode();
            throwJavaRenderExceptionByExceptionCode(env, __FUNCTION__, code);
        }
    }

    JNIEXPORT void JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_disposeDevice(
        JNIEnv *env, jobject renderer, jlong devicePtr)
    {
        DirectXDevice *d3dDevice = fromJavaPointer<DirectXDevice *>(devicePtr);
        delete d3dDevice;
    }

    JNIEXPORT jint JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_getBufferIndex(
        JNIEnv *env, jobject renderer, jlong devicePtr)
    {
        __try {
            DirectXDevice *d3dDevice = fromJavaPointer<DirectXDevice *>(devicePtr);
            const UINT index = d3dDevice->swapChain->GetCurrentBackBufferIndex();
            if (index >= BuffersCount) {
                throwJavaRenderExceptionWithMessage(env, __FUNCTION__, "Invalid Direct3D buffer index.");
                return 0;
            }
            if (!d3dDevice->waitForLastFrame()) {
                throwJavaRenderExceptionWithMessage(env, __FUNCTION__, "Could not acquire a Direct3D back buffer.");
                return 0;
            }
            return index;
        }
        __except(EXCEPTION_EXECUTE_HANDLER) {
            auto code = GetExceptionCode();
            throwJavaRenderExceptionByExceptionCode(env, __FUNCTION__, code);
        }
    }

    JNIEXPORT jstring JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_getAdapterName(JNIEnv *env, jobject renderer, jlong adapterPtr)
    {
        IDXGIAdapter1 *adapter = fromJavaPointer<IDXGIAdapter1 *>(adapterPtr);

        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        std::wstring w_tmp(desc.Description);
        std::string currentAdapterName(w_tmp.begin(), w_tmp.end());
        return env->NewStringUTF(currentAdapterName.c_str());
    }

    JNIEXPORT jlong JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_getAdapterMemorySize(JNIEnv *env, jobject renderer, jlong adapterPtr)
    {
        IDXGIAdapter1 *adapter = fromJavaPointer<IDXGIAdapter1 *>(adapterPtr);

        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        __int64 result = desc.DedicatedVideoMemory;
        return (jlong)result;
    }

    // Returns the state as an opaque handle (0 on failure) for the two calls below.
    JNIEXPORT jlong JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_installLiveResizeHook(
        JNIEnv *env, jobject renderer, jlong windowPtr, jlong contentPtr, jboolean engageOnMove)
    {
        HWND top = GetAncestor(fromJavaPointer<HWND>(windowPtr), GA_ROOT);
        HWND content = fromJavaPointer<HWND>(contentPtr);
        // A previous hook can still be forwarding under another subclass on either HWND.
        if (!top || !content || content == top || liveResizeStateFor(top) || liveResizeStateFor(content)) return 0;

        LiveResizeState *state = new LiveResizeState();
        state->frameHwnd = top;
        state->contentHwnd = content;
        state->renderer = env->NewGlobalRef(renderer);
        state->engageOnMove = engageOnMove == JNI_TRUE;
        // Install the passive child hook first. A partial installation must never drive frames.
        const bool hooked = state->renderer &&
            installWndProcHook(content, state, LiveResizeContentWndProc, state->originalContentProc);
        if (!hooked || !installWndProcHook(top, state, LiveResizeWndProc, state->originalProc)) {
            state->detached = true;
            state->deleteOnDrain = !hooked || uninstallWndProcHook(content, LiveResizeContentWndProc, state->originalContentProc);
            releaseResizeState(state);
            return 0;
        }
        return toJavaPointer(state);
    }

    JNIEXPORT void JNICALL Java_org_jetbrains_skiko_renderer_Direct3DRenderer_uninstallLiveResizeHook(
        JNIEnv *env, jobject renderer, jlong handle)
    {
        LiveResizeState *state = fromJavaPointer<LiveResizeState *>(handle);
        if (!state) return;
        state->detached = true;
        const bool frameUnhooked = uninstallWndProcHook(state->frameHwnd, LiveResizeWndProc, state->originalProc);
        const bool contentUnhooked =
            uninstallWndProcHook(state->contentHwnd, LiveResizeContentWndProc, state->originalContentProc);
        state->deleteOnDrain = frameUnhooked && contentUnhooked;
        releaseResizeState(state);
    }
}

#endif
