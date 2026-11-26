#include "aurora_events.h"
#include "abi_bridge.h"
#include "guest_function_imports.h"
#include "memory.h"

#include <atomic>
#include <cmath>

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

namespace {

constexpr uint32_t kNgRootPtrAddr = 0x804B7700u - 23904u;

uint32_t ReadPtrSafe(uint32_t addr) noexcept {
    if (addr == 0 || !Memory::Contains(addr, 4u)) {
        return 0;
    }
    return Memory::Read32(addr);
}

uint32_t g_lastStgGlobals = 0;
float g_baseLimL = 0.0f;
float g_baseLimR = 0.0f;
float g_writtenLimL = 0.0f;
float g_writtenLimR = 0.0f;
bool g_hasWrittenLim = false;

} // namespace

// Native wrapper for Ng::Cam::setMtxPrjPers(this, fovY, aspect, near, far) (R2VE01 0x8001FFF8).
// Widens screen-aspect perspective cameras natively so frustum culling (Ng::Cam::isOutside),
// 3D-to-2D lock-on projection (conv3Dto2D), and 2D-to-3D aiming (calcPos3D) all span the
// entire 21:9 / 32:9 screen.
extern "C" void NgCamSetMtxPrjPersWrapper(CpuContext* ctx) {
    const float scale = CurrentProjectionAspectScale();
    if (ctx != nullptr && scale > 1.0001f) {
        double aspect = ctx->fpr[2].d;
        if (aspect <= 0.0) {
            const uint32_t root = ReadPtrSafe(kNgRootPtrAddr);
            const uint32_t app = ReadPtrSafe(root);
            if (app != 0 && Memory::Contains(app + 40u, 4u)) {
                aspect = static_cast<double>(Memory::ReadFloat32(app + 40u));
            }
        }
        // Widen screen-aspect cameras (4:3 / 16:9), never 1:1 shadow/reflection cameras.
        if (aspect > 1.25 && aspect < 2.1) {
            ctx->fpr[2].d = aspect * static_cast<double>(scale);
        }
    }
    static const GuestFunctions::Entry next = GuestFunctions::NextTranslation(0x8001FFF8u);
    if (next != nullptr) {
        next(ctx);
    }
}

REGISTER_NATIVE_WRAPPER_AS(0x8001FFF8u, NgCamSetMtxPrjPersWrapper, "Ng::Cam::setMtxPrjPers");

// Called once per frame at VI retrace on the emulation thread.
// 1. Keeps the active Ng::Cam's aspect and projection synced on live aspect-ratio switches.
// 2. Widens StgGlobals player horizontal movement bounds (limL/limR at +632/+636) proportionally
//    around their midpoint so players can move outside the 16:9 area on both sides.
void SyncGuestUltrawideState() noexcept {
    const float scale = CurrentProjectionAspectScale();
    const uint32_t root = ReadPtrSafe(kNgRootPtrAddr);
    if (root == 0) {
        g_lastStgGlobals = 0;
        g_hasWrittenLim = false;
        return;
    }

    // 1. Sync active perspective Ng::Cam when aspect ratio changes live mid-stage.
    const uint32_t gfx = ReadPtrSafe(root + 88u);
    const uint32_t cam = gfx != 0 ? ReadPtrSafe(gfx + 448u) : 0;
    if (cam != 0 && Memory::Contains(cam, 296u) && Memory::Read8(cam + 212u) == 0u) {
        const float curAspect = Memory::ReadFloat32(cam + 268u);
        const float cotHalfFovY = Memory::ReadFloat32(cam + 288u);
        const float baseAspect = g_widescreen ? (16.0f / 9.0f) : (4.0f / 3.0f);
        const float targetAspect = baseAspect * scale;
        if (std::isfinite(curAspect) && curAspect > 1.25f &&
            std::isfinite(cotHalfFovY) && cotHalfFovY > 0.01f &&
            std::fabs(curAspect - targetAspect) > 0.02f) {
            Memory::WriteFloat32(cam + 268u, targetAspect);
            Memory::WriteFloat32(cam + 280u, 1.0f / targetAspect);
            Memory::WriteFloat32(cam + 64u, cotHalfFovY / targetAspect);
        }
    }

    // 2. Widen StgGlobals horizontal player limits (Player::chkLimit reads +632 and +636).
    const uint32_t stgMgr = ReadPtrSafe(root + 96u);
    const uint32_t stgGlobals = stgMgr != 0 ? ReadPtrSafe(stgMgr + 68u) : 0;
    if (stgGlobals == 0 || !Memory::Contains(stgGlobals + 632u, 8u)) {
        g_lastStgGlobals = 0;
        g_hasWrittenLim = false;
        return;
    }

    const float curLimL = Memory::ReadFloat32(stgGlobals + 632u);
    const float curLimR = Memory::ReadFloat32(stgGlobals + 636u);
    if (!std::isfinite(curLimL) || !std::isfinite(curLimR) || curLimR <= curLimL ||
        (curLimR - curLimL) < 0.5f || (curLimR - curLimL) > 500.0f) {
        return;
    }

    if (stgGlobals != g_lastStgGlobals) {
        g_lastStgGlobals = stgGlobals;
        g_baseLimL = curLimL;
        g_baseLimR = curLimR;
        g_hasWrittenLim = false;
    } else if (!g_hasWrittenLim) {
        g_baseLimL = curLimL;
        g_baseLimR = curLimR;
    } else {
        if (std::fabs(curLimL - g_writtenLimL) > 1e-4f) {
            g_baseLimL = curLimL;
        }
        if (std::fabs(curLimR - g_writtenLimR) > 1e-4f) {
            g_baseLimR = curLimR;
        }
    }

    const float mid = 0.5f * (g_baseLimL + g_baseLimR);
    const float half = 0.5f * (g_baseLimR - g_baseLimL) * scale;
    const float newLimL = mid - half;
    const float newLimR = mid + half;
    if (!g_hasWrittenLim || std::fabs(curLimL - newLimL) > 1e-4f || std::fabs(curLimR - newLimR) > 1e-4f) {
        Memory::WriteFloat32(stgGlobals + 632u, newLimL);
        Memory::WriteFloat32(stgGlobals + 636u, newLimR);
        g_writtenLimL = newLimL;
        g_writtenLimR = newLimR;
        g_hasWrittenLim = true;
    }
}
