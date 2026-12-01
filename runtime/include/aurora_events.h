#pragma once

#include "settings_overlay.h"
#include "steam_input_layout.h"
#include "runtime_config.h"
#include "gx_worker.h"
#include "perf_stats.h"

#include <aurora/aurora.h>
#include <aurora/event.h>
#include <dolphin/gx/GXAurora.h>

#include <cstdlib>
#include <atomic>
#include <chrono>

#if defined(_WIN32)
#include <windows.h>
#endif

void ConfigureDynamicAspect(RuntimeConfigFile::AspectRatioMode mode, bool widescreen,
                            uint32_t surfaceWidth, uint32_t surfaceHeight);
void SetDynamicAspectMode(RuntimeConfigFile::AspectRatioMode mode);
void SetForceAspect(bool enabled);
// Donor-era name still called by legacy paths; prefer SetAspectRatioMode.
inline void SetMkwForceAspect(bool enabled) { SetForceAspect(enabled); }
float CurrentProjectionAspectScale() noexcept;
void UpdateDynamicAspectSurface(uint32_t surfaceWidth, uint32_t surfaceHeight);
void SyncGuestUltrawideState() noexcept;
inline std::atomic_bool g_dynamicAspectSurfacePending{false};

namespace WindowPlacementPersistence {
inline bool sizeDirty = false;
inline bool positionDirty = false;
inline uint32_t width = 0;
inline uint32_t height = 0;
inline int32_t x = 0;
inline int32_t y = 0;
inline std::chrono::steady_clock::time_point changedAt{};

inline void Flush(bool force = false) {
    if (!sizeDirty && !positionDirty) {
        return;
    }
    constexpr auto kSaveDelay = std::chrono::milliseconds(300);
    if (!force && std::chrono::steady_clock::now() - changedAt < kSaveDelay) {
        return;
    }
    if (sizeDirty && width != 0 && height != 0) {
        RuntimeConfigFile::SetWindowSize(width, height);
    }
    if (positionDirty) {
        RuntimeConfigFile::SetWindowPosition(x, y);
    }
    sizeDirty = false;
    positionDirty = false;
}
} // namespace WindowPlacementPersistence

// The close event can be consumed while execution is inside a guest fiber
// (for example, OSSleepThread).  Running normal C++/CRT shutdown from that
// fiber re-enters runtime teardown and can fault while the fiber machinery is
// still active.  A window close is an intentional successful exit, so end the
// process directly and do not run the crash/atexit paths.
[[noreturn]] inline void ExitForAuroraWindowClose() noexcept {
    settings_overlay::ReleaseControllers();
    SteamInputLayout::Release();
    WindowPlacementPersistence::Flush(true);
#if defined(_WIN32)
    ::ExitProcess(0);
#else
    std::_Exit(EXIT_SUCCESS);
#endif
}

// Update cached Aurora window/framebuffer dimensions based on pending events.
inline void ProcessAuroraEvents(const AuroraEvent* events) {
    if (!events) {
        return;
    }

    bool surfaceChanged = false;
    for (const AuroraEvent* event = events; event->type != AURORA_NONE; ++event) {
        switch (event->type) {
        case AURORA_WINDOW_MOVED:
            if (aurora_get_display_mode() == AURORA_DISPLAY_MODE_WINDOWED) {
                WindowPlacementPersistence::x = event->windowPos.x;
                WindowPlacementPersistence::y = event->windowPos.y;
                WindowPlacementPersistence::positionDirty = true;
                WindowPlacementPersistence::changedAt = std::chrono::steady_clock::now();
            }
            break;
        case AURORA_WINDOW_RESIZED:
            if (aurora_get_display_mode() == AURORA_DISPLAY_MODE_WINDOWED &&
                event->windowSize.width != 0 && event->windowSize.height != 0) {
                WindowPlacementPersistence::width = event->windowSize.width;
                WindowPlacementPersistence::height = event->windowSize.height;
                WindowPlacementPersistence::sizeDirty = true;
                WindowPlacementPersistence::changedAt = std::chrono::steady_clock::now();
            }
            surfaceChanged = true;
            break;
        case AURORA_DISPLAY_SCALE_CHANGED:
            surfaceChanged = true;
            break;
        case AURORA_EXIT:
            ExitForAuroraWindowClose();
        default:
            break;
        }
    }

    WindowPlacementPersistence::Flush();

    if (surfaceChanged) {
        // Applying the viewport policy drains GX. Event dispatch can run
        // between asynchronous end_frame and the next begin_frame, while the
        // frame worker is intentionally waiting for begin permission. Joining
        // it here creates a circular wait. Record the newest native size and
        // apply it immediately after the next frame has been prepared.
        g_dynamicAspectSurfacePending.store(true, std::memory_order_release);
    }
    settings_overlay::HandleEvents(events);
    SteamInputLayout::HandleEvents(events);
}

inline void ApplyPendingDynamicAspectSurface() {
    // The OS can adjust a window without a resize event reaching the queue
    // (observed with hidden windows clamped to the work area), so re-read the
    // surface at every frame boundary instead of only on queued events.
    // UpdateDynamicAspectSurface is idempotent and cheap for a stable size.
    (void)g_dynamicAspectSurfacePending.exchange(false, std::memory_order_acq_rel);
    uint32_t surfaceWidth = 0;
    uint32_t surfaceHeight = 0;
    AuroraGetSurfaceSize(&surfaceWidth, &surfaceHeight);
    UpdateDynamicAspectSurface(surfaceWidth, surfaceHeight);
}

void GxWorkerBeginFrame();
void GxWorkerEndFrame(AuroraImguiFrame* imgui);
void GxWorkerEndFrameFlush();

// SIN_ASYNC_SEAL=0 restores the fully joined frame end (A/B and fallback).
inline bool AsyncFrameSealEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("SIN_ASYNC_SEAL");
        return !(v && *v == '0');
    }();
    return enabled;
}
void SetAuroraFrameGxBegun(bool begun);

inline bool BeginAuroraFrame() {
    if (GxWorker::ShouldDefer()) {
        // The window half can touch the surface and render targets the worker draws into. In the
        // steady state (surface present, not paused) it only starts ImGui/Reflex bookkeeping, so it
        // need not wait for the worker to finish sealing the previous frame; the GX half below is
        // recorded behind that seal anyway.
        if (!AsyncFrameSealEnabled() || !aurora_frame_window_steady()) {
            GxWorker::Sync();
        }
        bool begun = false;
        {
            PerfStats::WaitScope wait;
            begun = aurora_begin_frame_window();
        }
        if (!begun) {
            return false;
        }
        GxWorker::Submit([] { GxWorkerBeginFrame(); });
        ApplyPendingDynamicAspectSurface();
        return true;
    }
    if (!aurora_begin_frame()) {
        return false;
    }
    SetAuroraFrameGxBegun(true);
    ApplyPendingDynamicAspectSurface();
    return true;
}

// Ends the frame; with the GX worker, the game thread joins it here so the next frame never
// overlaps guest memory the worker may still read.
inline void EndAuroraFrame() {
    if (GxWorker::ShouldDefer()) {
        AuroraImguiFrame* imgui = aurora_end_frame_window();
        if (AsyncFrameSealEnabled()) {
            // Join only the half that can still read guest memory (FIFO/texture drains). The seal
            // (native-scene matching, interpolation, render hand-off) touches host data only and
            // overlaps the guest's next frame; later GX work queues behind it in order.
            GxWorker::Submit([] { GxWorkerEndFrameFlush(); });
            GxWorker::Sync();
            GxWorker::Submit([imgui] { GxWorkerEndFrame(imgui); });
            GxWorker::Kick();
            return;
        }
        GxWorker::Submit([imgui] { GxWorkerEndFrame(imgui); });
        GxWorker::Sync();
        return;
    }
    aurora_end_frame();
    SetAuroraFrameGxBegun(false);
}

// Poll Aurora events and update cached window/framebuffer dimensions.
inline void UpdateAuroraAndProcessEvents() {
    ProcessAuroraEvents(aurora_update());
}
