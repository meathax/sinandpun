#pragma once

#include "gx.hpp"

namespace aurora::gx {
ShaderInfo build_shader_info(const ShaderConfig& config) noexcept;
gfx::Range build_uniform(const ShaderInfo& info) noexcept;
const uint8_t* last_uniform_data() noexcept;
u8 color_channel(GXChannelID id) noexcept;
}; // namespace aurora::gx
