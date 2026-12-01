#include "pipeline.hpp"
#include "frame_interpolation.hpp"
#include "native_scene.hpp"

#include "../gfx/encoding.hpp"
#include "../gfx/recording.hpp"
#include "../gfx/resources.hpp"
#include "../gfx/pipeline_cache.hpp"
#include "../gfx/resource_cache.hpp"

#include "gx_fmt.hpp"
#include "shader_info.hpp"

#include <tracy/Tracy.hpp>

namespace aurora::gx {

gfx::CompiledPipeline create_pipeline(const PipelineConfig& config, const gfx::RenderTargetLayout& layout) {
  ZoneScoped;
  const auto hash = xxh3_hash(layout.key, xxh3_hash(config, static_cast<HashType>(gfx::ShaderType::GX)));
  const auto create = [&](const PipelineOptions& options, const char* passName) {
    const bool velocityCoverage = config.blendMode == GX_BM_BLEND && config.blendFacSrc == GX_BL_SRCALPHA &&
                                  config.blendFacDst == GX_BL_INVSRCALPHA && !(config.depthCompare && options.depthUpdate);
    // Opaque depth-writing surfaces receive HD material relief even when the game draws them unlit.
    const bool opaqueSurface = config.blendMode == GX_BM_NONE && config.depthCompare && options.depthUpdate &&
                               options.colorUpdate && config.shaderConfig.lineMode == 0;
    const auto shader = build_shader(config.shaderConfig, layout, options.dstAlphaMode, velocityCoverage, opaqueSurface);
    const auto label = fmt::format("GX Pipeline {:x} {}", hash, passName);
    return build_pipeline(config, layout, options, {}, shader, label.c_str());
  };

  PipelineOptions options{
      .colorUpdate = config.colorUpdate,
      .alphaUpdate = config.alphaUpdate,
      .depthUpdate = config.depthUpdate,
  };
  gfx::CompiledPipeline pipeline;
  if (config.alphaUpdate && config.dstAlpha != UINT32_MAX && config.dstAlpha != 0) {
    const auto usesSourceAlpha = [](GXBlendFactor factor) {
      return factor == GX_BL_SRCALPHA || factor == GX_BL_INVSRCALPHA;
    };
    const bool needsSourceAlpha = config.colorUpdate && config.blendMode == GX_BM_BLEND &&
                                  (usesSourceAlpha(config.blendFacSrc) || usesSourceAlpha(config.blendFacDst));
    if (!needsSourceAlpha) {
      options.dstAlphaMode = DstAlphaMode::Replace;
    } else if (webgpu::g_dualSourceBlendingSupported && layout.colorAttachmentCount == 1) {
      options.dstAlphaMode = DstAlphaMode::DualSource;
    } else {
      // Write alpha before RGB, no depth write
      auto alpha = options;
      alpha.dstAlphaMode = DstAlphaMode::Replace;
      alpha.colorUpdate = false;
      alpha.depthUpdate = false;
      pipeline.prepass = create(alpha, "alpha");
      if (!pipeline.prepass) {
        return {};
      }
      options.alphaUpdate = false;
    }
  }
  pipeline.main = create(options, "main");
  if (!pipeline.main) {
    return {};
  }
  return pipeline;
}

void render(const DrawData& data, const wgpu::RenderPassEncoder& pass) {
  // instanceCount 0: recorded but not drawn (the game's blob shadows while ray-traced shadows replace them).
  if (data.instanceCount == 0) return;
  gfx::CompiledPipeline pipeline;
  if (!gfx::get_pipeline_cached(data.pipeline, pipeline)) {
    return;
  }
  const auto& resources = gfx::detail::resources();
  auto immediates = data.immediateData;
  if (g_nativeSceneWeight >= 0.f && data.scene && data.scene->base != 0) {
    immediates._pad = data.scene->base;
    if (data.scene->velocity) {
      const bool same = g_presentedVelocityFrame == g_velocityFrame;
      const bool adjacent = g_presentedVelocityFrame != UINT64_MAX && g_presentedVelocityFrame + 1 == g_velocityFrame;
      const float before = same || adjacent ? g_presentedVelocityWeight : g_nativeSceneWeight;
      const auto quantize = [](float t) { return static_cast<uint32_t>(std::clamp(t,0.f,1.f)*2047.f + 0.5f); };
      immediates.currentPnMtx |= 0x80000000u | (adjacent ? 0x40000000u : 0u) |
                                 (quantize(before) << 19) | (quantize(g_nativeSceneWeight) << 8);
    } else immediates.currentPnMtx |= static_cast<uint32_t>(std::clamp(g_nativeSceneWeight, 0.f, 1.f) * 16777215.f) << 8;
  }
  if (g_interpolationEncodeSlot >= 0 && (immediates._pad & 0x80000000u)) {
    const bool same = g_presentedVelocityFrame == g_velocityFrame;
    const bool adjacent = g_presentedVelocityFrame != UINT64_MAX && g_presentedVelocityFrame + 1 == g_velocityFrame;
    if (same || adjacent) {
      const auto weight = static_cast<uint32_t>(std::clamp(g_presentedVelocityWeight,0.f,1.f)*2047.f + 0.5f);
      immediates.currentPnMtx |= 0x80000000u | (adjacent ? 0x40000000u : 0u) | (weight << 19);
    } else immediates._pad = 0;
  }
  pass.SetImmediates(0, &immediates, sizeof(immediates));
  uint32_t uniformOffset = data.uniformRange.offset;
  if (const int slot = g_interpolationEncodeSlot; slot >= 0 && data.interpUniformBase != UINT32_MAX) {
    uniformOffset = data.interpUniformBase + static_cast<uint32_t>(slot) * gfx::align_uniform(data.uniformRange.size);
  }
  const std::array offsets{uniformOffset};
  pass.SetBindGroup(1, resources.uniformBindGroup, offsets.size(), offsets.data());
  if (data.bindGroups.textureBindGroup) {
    pass.SetBindGroup(2, gfx::find_bind_group(data.bindGroups.textureBindGroup));
  }
  pass.SetIndexBuffer(resources.indexBuffer, wgpu::IndexFormat::Uint16, data.idxRange.offset, data.idxRange.size);
  if (data.dstAlpha != UINT32_MAX) {
    const wgpu::Color color{0.f, 0.f, 0.f, data.dstAlpha / 255.f};
    pass.SetBlendConstant(&color);
  }
  const auto draw = [&] {
    if (data.indexCount == 0) {
      pass.Draw(data.vtxCount, data.instanceCount);
    } else {
      pass.DrawIndexed(data.indexCount, data.instanceCount);
    }
  };
  if (pipeline.prepass) {
    gfx::bind_pipeline(pipeline.prepass, pass);
    draw();
  }
  gfx::bind_pipeline(pipeline.main, pass);
  draw();
}

} // namespace aurora::gx
