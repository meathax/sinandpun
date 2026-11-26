#pragma once

#include "gx.hpp"

namespace aurora::gx {
ShaderInfo build_shader_info(const ShaderConfig& config) noexcept;
gfx::Range build_uniform(const ShaderInfo& info, OrthoAdjust orthoAdjust = OrthoAdjust::CenterFit,
                         float orthoCenterX = 0.f) noexcept;
u8 color_channel(GXChannelID id) noexcept;
}; // namespace aurora::gx
