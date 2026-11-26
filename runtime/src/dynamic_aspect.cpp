#include "aurora_events.h"

#include <atomic>

#include <dolphin/vi.h>

// Viewport/aspect policy. Sin & Punishment renders through the stock GX path,
// so presentation and Hor+ ultrawide projection scaling are handled by Aurora:
// 4:3, 16:9, 21:9, and 32:9 lock the content/present aspect (with top/bottom
// or left/right black bars as needed), while Fill matches the native surface.
namespace {

bool g_widescreen = true;
RuntimeConfigFile::AspectRatioMode g_aspectMode = RuntimeConfigFile::AspectRatioMode::Fill;
std::atomic<int> g_requestedAspectMode{static_cast<int>(RuntimeConfigFile::AspectRatioMode::Fill)};
std::atomic<float> g_projectionAspectScale{1.0f};
uint32_t g_lastSurfaceWidth = 0;
uint32_t g_lastSurfaceHeight = 0;
bool g_policyDirty = false;

float ComputeProjectionAspectScale(RuntimeConfigFile::AspectRatioMode mode, bool widescreen,
                                   uint32_t surfaceWidth, uint32_t surfaceHeight) noexcept {
    const float baseAspect = widescreen ? (16.0f / 9.0f) : (4.0f / 3.0f);
    switch (mode) {
    case RuntimeConfigFile::AspectRatioMode::Ratio4x3:
    case RuntimeConfigFile::AspectRatioMode::Ratio16x9:
        return 1.0f;
    case RuntimeConfigFile::AspectRatioMode::Ratio21x9:
        return (21.0f / 9.0f) / baseAspect;
    case RuntimeConfigFile::AspectRatioMode::Ratio32x9:
        return (32.0f / 9.0f) / baseAspect;
    case RuntimeConfigFile::AspectRatioMode::Fill:
        if (widescreen && surfaceWidth > 0 && surfaceHeight > 0) {
            const float surfaceAspect = static_cast<float>(surfaceWidth) / static_cast<float>(surfaceHeight);
            if (surfaceAspect > (16.0f / 9.0f) + 0.01f) {
                return surfaceAspect / (16.0f / 9.0f);
            }
        }
        return 1.0f;
    }
    return 1.0f;
}

} // namespace

void UpdateDynamicAspectSurface(uint32_t surfaceWidth, uint32_t surfaceHeight) {
    const auto requestedMode =
        static_cast<RuntimeConfigFile::AspectRatioMode>(g_requestedAspectMode.load(std::memory_order_acquire));
    if (g_aspectMode != requestedMode) {
        g_aspectMode = requestedMode;
        g_policyDirty = true;
    }
    if (surfaceWidth == 0 || surfaceHeight == 0) {
        return;
    }
    if (g_aspectMode == RuntimeConfigFile::AspectRatioMode::Fill &&
        (surfaceWidth != g_lastSurfaceWidth || surfaceHeight != g_lastSurfaceHeight)) {
        g_policyDirty = true;
    }
    if (g_policyDirty) {
        g_lastSurfaceWidth = surfaceWidth;
        g_lastSurfaceHeight = surfaceHeight;
        switch (g_aspectMode) {
        case RuntimeConfigFile::AspectRatioMode::Ratio4x3:
            AuroraSetViewportPolicy(AURORA_VIEWPORT_FIT);
            VILockAspectRatio(4, 3);
            break;
        case RuntimeConfigFile::AspectRatioMode::Ratio16x9:
            AuroraSetViewportPolicy(AURORA_VIEWPORT_16_9);
            VIUnlockAspectRatio();
            break;
        case RuntimeConfigFile::AspectRatioMode::Ratio21x9:
            AuroraSetViewportPolicy(AURORA_VIEWPORT_21_9);
            VIUnlockAspectRatio();
            break;
        case RuntimeConfigFile::AspectRatioMode::Ratio32x9:
            AuroraSetViewportPolicy(AURORA_VIEWPORT_32_9);
            VIUnlockAspectRatio();
            break;
        case RuntimeConfigFile::AspectRatioMode::Fill:
            AuroraSetViewportPolicy(AURORA_VIEWPORT_STRETCH);
            VIUnlockAspectRatio();
            break;
        }
        const float projScale = ComputeProjectionAspectScale(g_aspectMode, g_widescreen, surfaceWidth, surfaceHeight);
        g_projectionAspectScale.store(projScale, std::memory_order_release);
        AuroraSetProjectionAspectScale(projScale);
        g_policyDirty = false;
    }
}

void SetDynamicAspectMode(RuntimeConfigFile::AspectRatioMode mode) {
    g_requestedAspectMode.store(static_cast<int>(mode), std::memory_order_release);
}

void SetForceAspect(bool enabled) {
    SetDynamicAspectMode(enabled ? (g_widescreen ? RuntimeConfigFile::AspectRatioMode::Ratio16x9
                                                 : RuntimeConfigFile::AspectRatioMode::Ratio4x3)
                                 : RuntimeConfigFile::AspectRatioMode::Fill);
}

float CurrentProjectionAspectScale() noexcept {
    return g_projectionAspectScale.load(std::memory_order_acquire);
}

void ConfigureDynamicAspect(RuntimeConfigFile::AspectRatioMode mode, bool widescreen,
                            uint32_t surfaceWidth, uint32_t surfaceHeight) {
    g_widescreen = widescreen;
    g_aspectMode = mode;
    g_requestedAspectMode.store(static_cast<int>(mode), std::memory_order_relaxed);
    g_lastSurfaceWidth = surfaceWidth;
    g_lastSurfaceHeight = surfaceHeight;
    g_projectionAspectScale.store(ComputeProjectionAspectScale(mode, widescreen, surfaceWidth, surfaceHeight),
                                  std::memory_order_relaxed);
    g_policyDirty = true;
}
