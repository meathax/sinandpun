#pragma once
// R2VE01 cheats (Options > Cheats). Matches the Gecko codes Dolphin downloads for this game.
// Translated code reads these through the gated instructions emitted by
// translator/src/Translator.Core/Build/StarSuccessorCheats.cs.
#include <atomic>
#include <cstdint>

enum : uint32_t {
    kSinCheatInfiniteHp = 1u << 0,
    kSinCheatInvincible = 1u << 1,
    kSinCheatQuickCharge = 1u << 2,
    kSinCheatSpeedUp = 1u << 3,
};

extern std::atomic<uint32_t> g_sinCheatMask;
extern std::atomic<uint32_t> g_sinCheatDestroyedStep;

inline bool SinCheatOn(uint32_t cheat) noexcept {
    return (g_sinCheatMask.load(std::memory_order_relaxed) & cheat) != 0;
}

// Invincible: true when a guest write of `next` over `previous` at `address` must be dropped. Covers a player's
// life word (Player+0x2B8, only when it would fall) and Player::eventDamage2's accumulator (Player+0x1C8).
bool SinCheatInvincibleBlocksSlow(uint32_t address, uint32_t previous, uint32_t next) noexcept;
inline bool SinCheatInvincibleBlocks(uint32_t address, uint32_t previous, uint32_t next) noexcept {
    return SinCheatOn(kSinCheatInvincible) && SinCheatInvincibleBlocksSlow(address, previous, next);
}

// Amount added to the Destroyed counter per kill (1 = original game).
inline uint32_t SinCheatDestroyedStep() noexcept {
    return g_sinCheatDestroyedStep.load(std::memory_order_relaxed);
}

namespace sin_cheats {
// Loads the [cheats] section of the user config once at startup.
void LoadFromConfig();
// Applies and persists one setting.
void Set(uint32_t cheat, bool enabled);
void SetDestroyedStep(uint32_t step);
void ResetAll();
}  // namespace sin_cheats
