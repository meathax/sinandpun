#pragma once

#include "types.hpp"

namespace aurora::gfx {

BindGroupRef bind_group_ref(const WGPUBindGroupDescriptor& descriptor);
wgpu::BindGroup find_bind_group(BindGroupRef id);
// Content-addressed lookup that creates the bind group on a miss. Use this instead of
// g_device.CreateBindGroup() for per-frame/per-draw descriptors: the same content recurs every
// frame, and recreating the group costs more than the cache lookup.
wgpu::BindGroup get_bind_group(const WGPUBindGroupDescriptor& descriptor);
wgpu::Sampler sampler_ref(const wgpu::SamplerDescriptor& descriptor);

namespace detail {
void clear_bind_group_cache();
void expire_cached_bind_groups();
void shutdown_resource_cache();
} // namespace detail

} // namespace aurora::gfx
