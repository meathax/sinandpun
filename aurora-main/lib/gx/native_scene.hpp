#pragma once
#include "gx.hpp"
#include <memory>
#include <vector>

namespace aurora::gx {
// Only the renderer consumes these snapshots. Guest memory and clocks are never
// changed to evaluate an intermediate pose.
void begin_velocity_frame() noexcept;
bool velocity_capture_enabled() noexcept;
void append_velocity_chunk(const ShaderConfig&, GXPrimitive, const uint8_t*, uint16_t, uint32_t& base);
void end_velocity_batch();
// Turns an additive perspective glow draw into Scene FX point lights (one per sprite quad, at most 8).
void record_emissive_light(const ShaderConfig& config, GXPrimitive prim, const uint8_t* vertices, uint16_t count) noexcept;
// A translucent decal whose combined colour is (near) black: the game's projected actor shadow.
bool is_shadow_decal(const ShaderConfig& config, const uint8_t* vertices, uint16_t count) noexcept;
uint32_t record_previous_clip(const ShaderConfig&, GXPrimitive, const uint8_t*, uint16_t,
                              const Mat4x4<float>&, HashType material, HashType attrsHash = 0);
bool native_scene_enabled() noexcept;
// True when retained-scene capture is both enabled and not currently backed off (see
// presentation::capture_allowed). All capture/seal sites use this.
bool native_scene_capturing() noexcept;
void begin_native_scene() noexcept;
void discard_native_scene() noexcept;
struct NativeSceneDraw {
  uint32_t base = 0;
  bool velocity = false;
};
void append_native_scene(const ShaderConfig&, const uint8_t*, uint16_t) noexcept;
std::vector<std::shared_ptr<NativeSceneDraw>> retain_native_scene();
NativeSceneDraw* record_native_scene(const ShaderConfig&, GXPrimitive, const uint8_t*, uint16_t, const Mat4x4<float>&,
                                     HashType material, bool translucent) noexcept;
void record_ray_trace_geometry(const ShaderConfig&, GXPrimitive, const uint8_t*, uint16_t);
bool seal_native_scene() noexcept;
// Call at the start of every draw chunk: record_ray_trace_geometry's decoded positions are reused by the
// native-scene capture of the same chunk only.
void reset_decoded_chunk() noexcept;
extern thread_local float g_nativeSceneWeight;
extern thread_local uint64_t g_velocityFrame, g_presentedVelocityFrame;
extern thread_local float g_velocityWeight, g_presentedVelocityWeight;
} // namespace aurora::gx
