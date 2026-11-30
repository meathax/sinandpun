#include "post_fx.hpp"

#include "../gfx/resource_cache.hpp"
#include "../gx/gx.hpp"

#include <algorithm>
#include <array>
#include <atomic>

namespace aurora::webgpu::post_fx {
namespace {

struct Uniforms {
  std::array<float, 2> resolution{};
  std::array<float, 2> sourceSize{};
  std::array<float, 4> params0{}; // intensity, crt, cinematic, time
  std::array<float, 4> params1{}; // god rays, particles, grain, anamorphic
  std::array<float, 4> grade{};   // tint rgb, strength
  std::array<float, 4> light{};   // light uv, decay, atmosphere
  std::array<float, 4> params2{}; // curvature on, vignette on, amounts
};
static_assert(sizeof(Uniforms) == 96);

constexpr const char* kShader = R"(
struct Uniforms {
    resolution: vec2f,
    source_size: vec2f,
    params0: vec4f,
    params1: vec4f,
    grade: vec4f,
    light: vec4f,
    params2: vec4f,
};
@group(0) @binding(0) var src_samp: sampler;
@group(0) @binding(1) var src: texture_2d<f32>;
@group(0) @binding(2) var<uniform> U: Uniforms;

struct VertexOutput {
    @builtin(position) pos: vec4f,
    @location(0) uv: vec2f,
};
var<private> positions: array<vec2f, 3> = array<vec2f, 3>(
    vec2f(-1.0, 1.0), vec2f(-1.0, -3.0), vec2f(3.0, 1.0));
var<private> uvs: array<vec2f, 3> = array<vec2f, 3>(
    vec2f(0.0, 0.0), vec2f(0.0, 2.0), vec2f(2.0, 0.0));

@vertex fn vs_main(@builtin(vertex_index) i: u32) -> VertexOutput {
    var out: VertexOutput;
    out.pos = vec4f(positions[i], 0.0, 1.0);
    out.uv = uvs[i];
    return out;
}

fn hash21(p: vec2f) -> f32 {
    let q = fract(p * vec2f(123.34, 456.21));
    let d = q.x * q.y + 37.0;
    return fract((q.x + q.y) * d);
}

fn luma(c: vec3f) -> f32 { return dot(c, vec3f(0.2126, 0.7152, 0.0722)); }

fn sample_ca(uv: vec2f, amount: f32) -> vec3f {
    let d = uv - vec2f(0.5);
    let o = d * amount * 0.0011;
    return vec3f(textureSample(src, src_samp, uv + o).r,
                 textureSample(src, src_samp, uv).g,
                 textureSample(src, src_samp, uv - o).b);
}

fn halation(uv: vec2f, radius: f32) -> vec3f {
    var sum = vec3f(0.0);
    let texel = 1.0 / max(U.resolution, vec2f(1.0));
    for (var i = 0; i < 6; i++) {
        let a = f32(i) * 1.047198;
        let c = textureSample(src, src_samp, uv + vec2f(cos(a), sin(a)) * radius * texel).rgb;
        sum += max(c - vec3f(0.62), vec3f(0.0));
    }
    return sum * 0.1667;
}

fn god_rays(uv: vec2f, strength: f32) -> vec3f {
    let light_uv = U.light.xy;
    let step = (light_uv - uv) / 6.0;
    var p = uv;
    var sum = vec3f(0.0);
    for (var i = 0; i < 6; i++) {
        p += step;
        let c = textureSample(src, src_samp, p).rgb;
        sum += max(c - vec3f(0.68), vec3f(0.0)) * (1.0 - f32(i) / 6.0);
    }
    return sum * strength * 0.065;
}

fn anamorphic(uv: vec2f, strength: f32) -> vec3f {
    var sum = vec3f(0.0);
    let texel = 1.0 / max(U.resolution, vec2f(1.0));
    for (var i = 1; i <= 4; i++) {
        let x = f32(i) * 5.0 * texel.x;
        sum += max(textureSample(src, src_samp, uv + vec2f(x, 0.0)).rgb - vec3f(0.72), vec3f(0.0));
        sum += max(textureSample(src, src_samp, uv - vec2f(x, 0.0)).rgb - vec3f(0.72), vec3f(0.0));
    }
    return sum * strength * 0.030 * vec3f(0.55, 0.75, 1.0);
}

fn particles(uv: vec2f, time: f32, strength: f32, atmosphere: f32) -> vec3f {
    if (strength <= 0.0 || atmosphere < 0.5) {
        return vec3f(0.0);
    }
    var amount = 0.0;
    let aspect = U.resolution.x / max(U.resolution.y, 1.0);
    for (var layer = 0; layer < 3; layer++) {
        let l = f32(layer);
        let scale = vec2f(aspect * 18.0, 18.0) * (1.0 + l * 0.9);
        var q = uv * scale;
        q.y += time * (0.05 + 0.025 * l);
        let cell = floor(q);
        let h = hash21(cell + vec2f(l * 17.0, l * 31.0));
        let h2 = hash21(cell + vec2f(11.0, 7.0));
        let center = (cell + vec2f(h, h2)) / scale;
        let center_drift = center + vec2f(0.0, -fract(time * (0.02 + 0.01 * l)));
        let d = length((uv - center_drift) * vec2f(aspect, 1.0));
        let radius = (0.0025 + 0.0035 * h) * (1.0 + l * 0.7);
        amount += smoothstep(radius, 0.0, d) * (0.35 + 0.65 * h2);
    }
    let tint = select(vec3f(0.82, 0.90, 1.0), vec3f(0.52, 0.86, 1.0), atmosphere > 1.5);
    return tint * amount * strength * 0.30;
}

@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let intensity = U.params0.x;
    let crt = U.params0.y;
    let cinematic = U.params0.z;
    // Curvature stays optional. No early return here: WGSL requires uniform control flow for
    // textureSample, so out-of-bounds samples are clamped and blackened at the end instead.
    let d = in.uv - vec2f(0.5);
    let warped = 0.5 + d * (1.0 + U.params2.z * dot(d, d));
    let curved = U.params2.x > 0.5;
    let outside = select(0.0, 1.0, curved && (warped.x < 0.0 || warped.x > 1.0 || warped.y < 0.0 || warped.y > 1.0));
    let uv = clamp(select(in.uv, warped, curved), vec2f(0.0), vec2f(1.0));
    var color = textureSample(src, src_samp, uv).rgb;

    if (crt > 0.5) {
        color = sample_ca(uv, 0.6 + 1.0 * intensity);
        let source_y = max(U.source_size.y, 1.0);
        let scan_scale = max(U.resolution.y / source_y, 1.0);
        let phase = fract(in.pos.y / scan_scale);
        let beam = pow(max(sin(phase * 3.14159265), 0.0), 0.7);
        let scan = mix(1.0, 0.64 + 0.52 * beam, 0.70 * intensity);
        let triad = in.pos.x - floor(in.pos.x / 3.0) * 3.0;
        var mask = vec3f(1.0);
        if (triad < 1.0) { mask = vec3f(1.0, 0.88, 0.80); }
        else if (triad < 2.0) { mask = vec3f(0.84, 1.0, 0.86); }
        else { mask = vec3f(0.82, 0.86, 1.0); }
        mask = mix(vec3f(1.0), mask, 0.25 + 0.40 * intensity);
        color = color * scan * mask * (1.04 + 0.10 * intensity);
        color += halation(uv, 1.5 + 2.2 * intensity) * (0.30 * intensity);
    }

    if (cinematic > 0.5) {
        color += god_rays(uv, U.params1.x * intensity);
        color += anamorphic(uv, U.params1.w * intensity);
        let neutral = vec3f(luma(color));
        color = mix(neutral, color, 1.0 + 0.10 * intensity);
        color = mix(color, color * U.grade.rgb, U.grade.a * intensity);
    }

    color += particles(uv, U.params0.w, U.params1.y, U.light.w) * intensity;
    let grain = (hash21(in.pos.xy + fract(U.params0.w) * 97.0) - 0.5) * 0.045 * U.params1.z * intensity;
    color += vec3f(grain);

    if (U.params2.y > 0.5) {
        let r2 = dot(in.uv - vec2f(0.5), in.uv - vec2f(0.5));
        color *= pow(clamp(1.0 - 0.85 * U.params2.w * r2, 0.0, 1.0), 1.4);
    }

    return vec4f(clamp(color, vec3f(0.0), vec3f(1.0)) * (1.0 - outside), 1.0);
}
)";

std::atomic_uint32_t g_mode{0};
std::atomic<float> g_intensity{0.f};
std::atomic_bool g_curvature{false};
std::atomic_bool g_vignette{false};

wgpu::BindGroupLayout g_bindGroupLayout;
wgpu::RenderPipeline g_pipeline;
wgpu::Buffer g_uniformBuffer;
std::array<TextureWithSampler, 2> g_targets;
size_t g_targetIndex = 0;

} // namespace

void set_settings(const Settings& settings) noexcept {
  g_mode.store(settings.mode, std::memory_order_release);
  g_intensity.store(std::clamp(settings.intensity, 0.f, 1.f), std::memory_order_release);
  g_curvature.store(settings.curvature, std::memory_order_release);
  g_vignette.store(settings.vignette, std::memory_order_release);
}

Settings settings() noexcept {
  return {g_mode.load(std::memory_order_acquire), g_intensity.load(std::memory_order_acquire),
          g_curvature.load(std::memory_order_acquire), g_vignette.load(std::memory_order_acquire)};
}

void initialize() {
  wgpu::ShaderSourceWGSL sourceDescriptor{};
  sourceDescriptor.code = kShader;
  const wgpu::ShaderModuleDescriptor moduleDescriptor{
      .nextInChain = &sourceDescriptor,
      .label = "Post effects module",
  };
  const auto module = g_device.CreateShaderModule(&moduleDescriptor);

  const std::array bindGroupLayoutEntries{
      wgpu::BindGroupLayoutEntry{
          .binding = 0,
          .visibility = wgpu::ShaderStage::Fragment,
          .sampler = wgpu::SamplerBindingLayout{.type = wgpu::SamplerBindingType::Filtering},
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 1,
          .visibility = wgpu::ShaderStage::Fragment,
          .texture = wgpu::TextureBindingLayout{.sampleType = wgpu::TextureSampleType::Float,
                                                 .viewDimension = wgpu::TextureViewDimension::e2D},
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 2,
          .visibility = wgpu::ShaderStage::Fragment,
          .buffer = wgpu::BufferBindingLayout{.type = wgpu::BufferBindingType::Uniform,
                                               .minBindingSize = sizeof(Uniforms)},
      },
  };
  const wgpu::BindGroupLayoutDescriptor bindGroupLayoutDescriptor{
      .label = "Post effects bind group layout",
      .entryCount = bindGroupLayoutEntries.size(),
      .entries = bindGroupLayoutEntries.data(),
  };
  g_bindGroupLayout = g_device.CreateBindGroupLayout(&bindGroupLayoutDescriptor);

  const wgpu::PipelineLayoutDescriptor pipelineLayoutDescriptor{
      .label = "Post effects pipeline layout",
      .bindGroupLayoutCount = 1,
      .bindGroupLayouts = &g_bindGroupLayout,
  };
  const auto pipelineLayout = g_device.CreatePipelineLayout(&pipelineLayoutDescriptor);
  const std::array colorTargets{wgpu::ColorTargetState{
      .format = g_graphicsConfig.surfaceConfiguration.format,
      .writeMask = wgpu::ColorWriteMask::All,
  }};
  const wgpu::FragmentState fragmentState{
      .module = module,
      .entryPoint = "fs_main",
      .targetCount = colorTargets.size(),
      .targets = colorTargets.data(),
  };
  const wgpu::RenderPipelineDescriptor pipelineDescriptor{
      .label = "Post effects pipeline",
      .layout = pipelineLayout,
      .vertex = wgpu::VertexState{.module = module, .entryPoint = "vs_main"},
      .primitive = wgpu::PrimitiveState{.topology = wgpu::PrimitiveTopology::TriangleList},
      .fragment = &fragmentState,
  };
  g_pipeline = g_device.CreateRenderPipeline(&pipelineDescriptor);

  const wgpu::BufferDescriptor uniformDescriptor{
      .label = "Post effects uniforms",
      .usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Uniform,
      .size = sizeof(Uniforms),
  };
  g_uniformBuffer = g_device.CreateBuffer(&uniformDescriptor);
  g_targets = {};
  g_targetIndex = 0;
}

void shutdown() {
  g_bindGroupLayout = {};
  g_pipeline = {};
  g_uniformBuffer = {};
  g_targets = {};
  g_targetIndex = 0;
}

const TextureWithSampler& dispatch(const wgpu::CommandEncoder& encoder, const TextureWithSampler& source,
                                   uint32_t width, uint32_t height, float timeSeconds) {
  const Settings current = settings();
  if (current.mode == 0 || !g_pipeline || width == 0 || height == 0) {
    return source;
  }

  TextureWithSampler& target = g_targets[g_targetIndex++ % g_targets.size()];
  if (!target.texture || target.size.width != width || target.size.height != height) {
    target = create_render_texture(width, height, false);
  }

  const bool crt = (current.mode & 1u) != 0;
  const bool cinematic = (current.mode & 2u) != 0;
  const auto atmosphere = static_cast<uint32_t>(gx::atmosphere_type());
  Uniforms uniforms{};
  uniforms.resolution = {static_cast<float>(width), static_cast<float>(height)};
  uniforms.sourceSize = {static_cast<float>(source.size.width), static_cast<float>(source.size.height)};
  uniforms.params0 = {current.intensity, crt ? 1.f : 0.f, cinematic ? 1.f : 0.f, timeSeconds};
  uniforms.params1 = {1.f, 1.f, 0.55f, 1.f};
  uniforms.params2 = {current.curvature ? 1.f : 0.f, current.vignette ? 1.f : 0.f,
                      0.06f + 0.10f * current.intensity, 0.25f + 0.40f * current.intensity};
  if (atmosphere == AURORA_ATMOSPHERE_UNDERWATER) {
    uniforms.grade = {0.80f, 0.97f, 1.05f, 0.12f};
    uniforms.light = {0.5f, 0.10f, 0.9f, 1.f};
  } else if (atmosphere == AURORA_ATMOSPHERE_DUST) {
    uniforms.grade = {1.06f, 1.00f, 0.92f, 0.10f};
    uniforms.light = {0.78f, 0.16f, 0.9f, 2.f};
  } else {
    uniforms.grade = {1.02f, 1.00f, 1.03f, 0.06f};
    uniforms.light = {0.5f, 0.08f, 0.9f, 0.f};
  }
  g_queue.WriteBuffer(g_uniformBuffer, 0, &uniforms, sizeof(uniforms));

  const std::array bindGroupEntries{
      wgpu::BindGroupEntry{.binding = 0, .sampler = source.sampler ? source.sampler : target.sampler},
      wgpu::BindGroupEntry{.binding = 1, .textureView = source.view},
      wgpu::BindGroupEntry{.binding = 2, .buffer = g_uniformBuffer, .size = sizeof(Uniforms)},
  };
  const wgpu::BindGroupDescriptor bindGroupDescriptor{
      .label = "Post effects bind group",
      .layout = g_bindGroupLayout,
      .entryCount = bindGroupEntries.size(),
      .entries = bindGroupEntries.data(),
  };
  const auto bindGroup = gfx::get_bind_group(bindGroupDescriptor);

  const std::array attachments{
      wgpu::RenderPassColorAttachment{
          .view = target.view,
          .loadOp = wgpu::LoadOp::Clear,
          .storeOp = wgpu::StoreOp::Store,
          .clearValue = {0.f, 0.f, 0.f, 1.f},
      },
  };
  const wgpu::RenderPassDescriptor passDescriptor{
      .label = "Post effects pass",
      .colorAttachmentCount = attachments.size(),
      .colorAttachments = attachments.data(),
  };
  const auto pass = encoder.BeginRenderPass(&passDescriptor);
  pass.SetPipeline(g_pipeline);
  pass.SetBindGroup(0, bindGroup, 0, nullptr);
  pass.Draw(3);
  pass.End();
  return target;
}

} // namespace aurora::webgpu::post_fx
