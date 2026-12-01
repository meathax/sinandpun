#include "sin_cheats.h"
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include "memory.h"
#include "runtime_config.h"

// QA only (never persisted):
//   SIN_CHEATS=mask            override the enabled cheats (bit 0 HP, 1 invincible, 2 quick charge, 3 speed)
//   SIN_CHEAT_DESTROYED=n      override the Destroyed step
//   SIN_CHEAT_TRACE=1          log player life/speed and the Destroyed counter once a second to stderr

std::atomic<uint32_t> g_sinCheatMask{0};
std::atomic<uint32_t> g_sinCheatDestroyedStep{1};

// StgGlobals = *(*(GM+0x60)+0x44), GM = *(0x804B19A0); player actors at StgGlobals+8/+0xC
// (getPlayer__10StgGlobalsFv 0x800F2FB8). Life is s32 16.16 in the embedded ObjHit (+668) at +28.
bool SinCheatInvincibleBlocksSlow(uint32_t address, uint32_t previous, uint32_t next) noexcept {
    uint32_t gm, scene, sg;
    if (!Memory::TryRead32(0x804B19A0u, gm) || !Memory::TryRead32(gm + 0x60, scene) ||
        !Memory::TryRead32(scene + 0x44, sg))
        return false;
    for (uint32_t slot = 0; slot < 2; ++slot) {
        uint32_t player;
        if (!Memory::TryRead32(sg + 8 + 4 * slot, player) || player < 0x80000000u) continue;
        if (address == player + 668 + 28) return static_cast<int32_t>(next) < static_cast<int32_t>(previous);
        if (address == player + 456) return true;
    }
    return false;
}

namespace sin_cheats {
namespace {
struct Entry {
    uint32_t bit;
    const char* key;
    std::optional<bool> RuntimeUserConfig::*field;
};
constexpr Entry kEntries[] = {
    {kSinCheatInfiniteHp, "infinite_hp", &RuntimeUserConfig::cheatInfiniteHp},
    {kSinCheatInvincible, "invincible", &RuntimeUserConfig::cheatInvincible},
    {kSinCheatQuickCharge, "quick_charge", &RuntimeUserConfig::cheatQuickCharge},
    {kSinCheatSpeedUp, "speed_up", &RuntimeUserConfig::cheatSpeedUp},
};
uint32_t ClampStep(int64_t step) { return step < 1 ? 1u : step > 1000 ? 1000u : static_cast<uint32_t>(step); }
}  // namespace

void LoadFromConfig() {
    const auto& config = RuntimeConfigFile::Get();
    uint32_t mask = 0;
    for (const auto& e : kEntries) {
        if ((config.*e.field).value_or(false)) mask |= e.bit;
    }
    g_sinCheatMask.store(mask, std::memory_order_relaxed);
    g_sinCheatDestroyedStep.store(ClampStep(config.cheatDestroyedStep.value_or(1)), std::memory_order_relaxed);
    if (const char* v = std::getenv("SIN_CHEATS")) g_sinCheatMask.store(std::strtoul(v, nullptr, 0), std::memory_order_relaxed);
    if (const char* v = std::getenv("SIN_CHEAT_DESTROYED"))
        g_sinCheatDestroyedStep.store(ClampStep(std::strtol(v, nullptr, 0)), std::memory_order_relaxed);
}

namespace {
// StgGlobals = *(*(GM+0x60)+0x44), GM = *(0x804B19A0); players at StgGlobals+8/+0xC.
// Player life s32 16.16 at +0x2B8 (max +0x2BC), move speed f32 at +0x4D0, Destroyed u16 at StgGlobals+0x2E6.
void TraceLoop() {
    auto rd = [](uint32_t a, uint32_t& v) { return a >= 0x80000000u && Memory::TryRead32(a, v); };
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        uint32_t gm = 0, scene = 0, sg = 0, player = 0;
        if (!rd(0x804B19A0u, gm) || !rd(gm + 0x60, scene) || !rd(scene + 0x44, sg) || !rd(sg + 8, player) ||
            player < 0x80000000u) {
            std::fprintf(stderr, "[cheats] no player gm=%08X scene=%08X sg=%08X player=%08X\n", gm, scene, sg, player);
            continue;
        }
        uint32_t life = 0, max = 0, speed = 0, destroyed = 0;
        if (!rd(player + 0x2B8, life) || !rd(player + 0x2BC, max) || !rd(player + 0x4D0, speed) || !rd(sg + 0x2E4, destroyed))
            continue;
        float speedF;
        std::memcpy(&speedF, &speed, 4);
        // GunSight1P (vtable 0x802F9270): u16 charge counter at +124 (recoverChargeCnt__8GunSightFl).
        static uint32_t sight = 0;
        uint32_t vt = 0, charge = 0xFFFF;
        if (sight == 0 || !rd(sight, vt) || vt != 0x802F9270u) {
            sight = 0;
            const auto* mem = static_cast<const uint8_t*>(Memory::GetPointer(0x80400000u, 0x01400000u));
            for (uint32_t off = 0; mem && off < 0x01400000u && sight == 0; off += 8)
                if (mem[off] == 0x80 && mem[off + 1] == 0x2F && mem[off + 2] == 0x92 && mem[off + 3] == 0x70)
                    sight = 0x80400000u + off;
        }
        if (sight != 0 && rd(sight + 124, charge)) charge >>= 16;
        std::fprintf(stderr, "[cheats] mask=0x%X step=%u life=%d/%d speed=%.3f destroyed=%u charge=%u\n",
                     g_sinCheatMask.load(std::memory_order_relaxed), SinCheatDestroyedStep(),
                     static_cast<int32_t>(life) >> 16, static_cast<int32_t>(max) >> 16, speedF, destroyed & 0xFFFFu, charge);
        std::fflush(stderr);
    }
}
}  // namespace

void Set(uint32_t cheat, bool enabled) {
    if (enabled) g_sinCheatMask.fetch_or(cheat, std::memory_order_relaxed);
    else g_sinCheatMask.fetch_and(~cheat, std::memory_order_relaxed);
    for (const auto& e : kEntries) {
        if (e.bit != cheat) continue;
        if (RuntimeConfigFile::WriteSetting("cheats", e.key, enabled ? "true" : "false"))
            RuntimeConfigFile::Mutable().*e.field = enabled;
    }
}

void SetDestroyedStep(uint32_t step) {
    step = ClampStep(step);
    g_sinCheatDestroyedStep.store(step, std::memory_order_relaxed);
    if (RuntimeConfigFile::WriteSetting("cheats", "destroyed_step", std::to_string(step)))
        RuntimeConfigFile::Mutable().cheatDestroyedStep = step;
}

void ResetAll() {
    for (const auto& e : kEntries) Set(e.bit, false);
    SetDestroyedStep(1);
}

// Same startup pattern as settings_overlay.cpp's config-backed globals.
const bool g_loaded = [] {
    LoadFromConfig();
    if (const char* v = std::getenv("SIN_CHEAT_TRACE"); v && *v && *v != '0') std::thread(TraceLoop).detach();
    return true;
}();
}  // namespace sin_cheats
