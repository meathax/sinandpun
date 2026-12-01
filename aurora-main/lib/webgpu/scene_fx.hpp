#pragma once
// Scene lighting effects applied to the lit main-world image right after GI: ray-traced sun shadows,
// ray-traced ambient occlusion, dynamic emissive (projectile/explosion) lights and froxel volumetric
// lighting. All work in the GX view space of the main 3D pass and reuse the RTGI triangle BVH.
#include "rtgi.hpp"
#include "wgpu.hpp"
#include <array>
#include <cstdint>
#include <span>

namespace aurora::webgpu {
struct TextureWithSampler;
}

namespace aurora::webgpu::scene_fx {
constexpr uint32_t MaxLights = 64;

struct PointLight {
  std::array<float, 3> position{}; // GX view space
  float radius = 0.f;              // influence radius in view units
  std::array<float, 3> color{};    // linear-ish RGB, max channel normalised
  float intensity = 0.f;
};

// Everything the GX recorder learns about the main pass that the effects need.
struct Frame {
  bool sunValid = false;
  std::array<float, 3> sunDirection{}; // view space, towards the light
  std::array<float, 3> sunColor{};
  bool fogValid = false;
  std::array<float, 3> fogColor{};
  float fogStart = 0.f, fogEnd = 0.f;
  bool upValid = false;
  std::array<float, 3> up{}; // world up in view space
  uint32_t stage = 0;
  std::array<float, 4> viewport{}; // 3D viewport in render pixels (x0, y0, x1, y1); zero = whole target
  uint32_t lightCount = 0;
  std::array<PointLight, MaxLights> lights{};
};

// Feature switches (set from the runtime settings).
bool shadows_enabled() noexcept;
bool ambient_occlusion_enabled() noexcept;
bool lights_enabled() noexcept;
bool volumetrics_enabled() noexcept;
// Any effect that traces the scene BVH (needs triangle recording even without RTGI).
bool needs_geometry() noexcept;
// Any effect at all (needs the main-pass depth snapshot).
bool any_enabled() noexcept;

// Applies the enabled effects to `lit` (the main pass colour after GI). `depth` is the R32F raw depth
// snapshot of the same pass. When the BVH was not uploaded by RTGI this frame, `triangles`/`nodes` are
// uploaded here. Replays (interpolated / idle re-renders) reuse the last native trace and froxel volume.
const TextureWithSampler& apply(const wgpu::CommandEncoder& encoder, const TextureWithSampler& lit,
                                const wgpu::TextureView& depth, std::array<float, 4> projection,
                                std::array<float, 2> screenCenter, std::span<const rtgi::Triangle> triangles,
                                std::span<const rtgi::Node> nodes, bool bvhUploaded, const Frame& frame, bool replay);

void shutdown() noexcept;
} // namespace aurora::webgpu::scene_fx
