#pragma once

#include "gpu.hpp"

#include <cstdint>

// Final-image screen effects: a CRT-Royale-style scanline/mask/halation pass and a cinematic
// pass (god rays, atmosphere particles, anamorphic bloom, film grain, colour grade). Both run
// after the game and HUD are composed at presentation resolution, so no geometry distortion or
// vignette is applied (CRT geometry stays flat).
namespace aurora::webgpu::post_fx {

struct Settings {
  // 0 off, 1 CRT, 2 cinematic, 3 both.
  uint32_t mode = 0;
  // 0..1 user strength.
  float intensity = 0.f;
  // Optional CRT corrections; both default off so the image stays flat and vignette-free.
  bool curvature = false;
  bool vignette = false;
};

void set_settings(const Settings& settings) noexcept;
Settings settings() noexcept;

void initialize();
void shutdown();

// Renders the effect from `source` (width x height) into an internal ring texture and returns it.
// Records into `encoder`; the returned image is valid until the same ring slot is reused.
const TextureWithSampler& dispatch(const wgpu::CommandEncoder& encoder, const TextureWithSampler& source,
                                   uint32_t width, uint32_t height, float timeSeconds);

} // namespace aurora::webgpu::post_fx
