#include "button_prompts.h"
#include "button_prompt_atlas.h"
#include <dolphin/gx.h>
#include <aurora/texture.hpp>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>
#include <limits>

namespace ButtonPrompts {
static std::atomic_bool combatPrompts{false};
void SetCombat(bool active) { combatPrompts.store(active, std::memory_order_relaxed); }

bool Update() {
    // GX-worker-owned storage: the raw registration borrows the pixel bytes.
    // Both variants (menu, combat) are rasterised once per settings generation. Switching context
    // (pause, menus, cutscene layers) then only swaps the borrowed bytes through update_replacement,
    // which re-resolves this one texture instead of clearing the whole texture cache.
    static uint32_t generation=std::numeric_limits<uint32_t>::max();
    static bool wiiStyle=false;
    static std::unique_ptr<Atlas> atlas[2];
    static std::vector<uint8_t> hd[2];
    static int shown=-1;
    static aurora::texture::ReplacementRegistration registration;
    const uint32_t next=AimSettings::Generation();
    const bool combat = combatPrompts.load(std::memory_order_relaxed);
    const int want = combat ? 1 : 0;
    if (next==generation && (wiiStyle || want==shown)) return false;
    const auto settings = AimSettings::Get();
    static const bool trace = std::getenv("SIN_PROMPT_TRACE") != nullptr;
    if (trace) std::fprintf(stderr, "[prompts] context=%s generation=%u style=%u\n",
                            combat ? "combat" : "menu", next, static_cast<unsigned>(settings.buttonPromptStyle));
    // Exact R2VE01 texture.arc/BTN/TEX0 base-level identity. No pointer or
    // dimensions-only matching: unrelated 256x256 textures remain untouched.
    const aurora::texture::TextureSourceKey key{
        .textureHash=0x7d9cbe2a23379258ull,.width=256,.height=256,.format=6
    };
    const auto raw=[](const std::vector<uint8_t>& bytes) {
        // 4x atlas (1024x1024 + mips) so prompts stay sharp at high output resolutions; same frames and UVs.
        return aurora::texture::RawTextureReplacement{.bytes=bytes,.width=kHdAtlasSize,.height=kHdAtlasSize,
            .mipCount=kHdAtlasMips,.gxFormat=GX_TF_RGBA8_PC,.label="Sin modern button prompts (4x)"};
    };
    if (next!=generation) {
        generation=next;
        wiiStyle=settings.buttonPromptStyle == AimSettings::ButtonPromptStyle::Wii;
        if (wiiStyle) {
            if (registration.id == 0) return false;
            aurora::texture::unregister_replacement(registration);
            registration = {};
            shown = -1;
            for (int v = 0; v < 2; ++v) { atlas[v].reset(); hd[v].clear(); }
            return true;
        }
        std::unique_ptr<Atlas> built[2];
        for (int v = 0; v < 2; ++v) {
            built[v] = std::make_unique<Atlas>();
            BuildAtlas(settings, *built[v], v == 1);
        }
        const bool unchanged = registration.id != 0 && atlas[0] && atlas[1] &&
                               *atlas[0] == *built[0] && *atlas[1] == *built[1];
        if (!unchanged) {
            std::vector<uint8_t> fresh[2];
            for (int v = 0; v < 2; ++v) BuildAtlasHD(settings, fresh[v], v == 1);
            const auto reg=aurora::texture::register_replacement(key, raw(fresh[want]), {.priority=100});
            aurora::texture::unregister_replacement(registration);
            registration=reg;
            for (int v = 0; v < 2; ++v) { atlas[v] = std::move(built[v]); hd[v] = std::move(fresh[v]); }
            shown = want;
            return true;
        }
    }
    if (want == shown) return false;
    if (shown >= 0 && *atlas[want] == *atlas[shown]) { shown = want; return false; }
    if (!aurora::texture::update_replacement(registration, raw(hd[want]))) return false;
    shown = want;
    return true;
}
}
