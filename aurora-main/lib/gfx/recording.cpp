#include "recording.hpp"
#include <atomic>
#include <aurora/gfx.h>

static std::atomic<AuroraRtCameraProvider> s_cameraProvider{nullptr};
extern "C" void aurora_set_rt_camera_provider(AuroraRtCameraProvider provider) { s_cameraProvider.store(provider); }

static std::atomic<bool> s_ambientOcclusion{false};
static std::atomic<bool> s_globalIllumination{false};
static std::atomic<bool> s_rayTracedGi{false};
static std::atomic<bool> s_retainCulledGi{false};
static std::atomic<bool> s_strongBounce{true};
extern "C" bool aurora_ambient_occlusion_enabled() { return s_ambientOcclusion.load(std::memory_order_relaxed); }
extern "C" bool aurora_global_illumination_enabled() { return s_globalIllumination.load(std::memory_order_relaxed); }
extern "C" bool aurora_ray_traced_gi_enabled() { return s_rayTracedGi.load(std::memory_order_relaxed); }
extern "C" bool aurora_retain_culled_gi_enabled() { return s_retainCulledGi.load(std::memory_order_relaxed); }
extern "C" bool aurora_strong_bounce_enabled() { return s_strongBounce.load(std::memory_order_relaxed); }
extern "C" void aurora_set_ambient_occlusion(bool enabled) { s_ambientOcclusion.store(enabled); }
extern "C" void aurora_set_global_illumination(bool enabled) { s_globalIllumination.store(enabled); }
extern "C" void aurora_set_ray_traced_gi(bool enabled) { s_rayTracedGi.store(enabled); }
extern "C" void aurora_set_retain_culled_gi(bool enabled) { s_retainCulledGi.store(enabled); }
extern "C" void aurora_set_strong_bounce(bool enabled) { s_strongBounce.store(enabled); }

#include "encoding.hpp"
#include "color_peek.hpp"
#include "frame.hpp"
#include "lru_cache.hpp"
#include "resource_cache.hpp"

#include "clear.hpp"
#include "pipeline_cache.hpp"
#include "readback/readback.hpp"
#include "render_worker.hpp"
#include "tex_copy_conv.hpp"
#include "tex_palette_conv.hpp"
#include "texture.hpp"
#include "../gx/fifo.hpp"
#include "../gx/gx.hpp"
#include "../gx/pipeline.hpp"
#ifdef AURORA_ENABLE_RMLUI
#include "../rmlui/pipeline.hpp"
#endif
#include "../window.hpp"
#include "../webgpu/upscale.hpp"
#include "../webgpu/rtgi_history.hpp"

#include <array>
#include "../thread.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <mutex>
#include <deque>
#include <condition_variable>
#include <cstring>
#include <new>
#include <optional>
#include <ranges>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <magic_enum.hpp>
#include <tracy/Tracy.hpp>

namespace aurora::gfx {
using namespace detail;

namespace {
constexpr Module Log{"aurora::gfx"};

// Per-pass command reserve. Passes hold tens to a few hundred commands, so a small initial block
// avoids allocating and freeing hundreds of kilobytes per pass every frame; a large pass grows
// geometrically once instead. (Command carries a 144-byte inline draw payload.)
constexpr size_t InitialPassCommands = 256;

struct FrameRecorder {
  FramePacket* packet = nullptr;
  size_t frameSlot = 0;
  uint32_t currentRenderPass = UINT32_MAX;
  // Select the dominant opaque pass before handing it to the asynchronous encoder.
  // Previous-frame geometry counts let us recognize it without revisiting sealed passes.
  unsigned giLastPeak = 0, giPeak = 0;
  uint32_t giLastPass = UINT32_MAX, giPeakPass = UINT32_MAX;
  bool giScheduled = false;
  bool giCameraSampled = false;
  webgpu::rtgi::Camera giCamera;
  webgpu::rtgi::GeometryHistory giHistory;
  // Scene FX inputs: the stage light and fog seen in this frame's opaque world draws, and emissive
  // lights (shots, explosions) gathered over the whole frame. Lights reach the next frame's main pass,
  // because effects are drawn after the main pass is handed to the encoder.
  float sunWeight = 0.f;
  webgpu::scene_fx::Frame sceneFx;
  uint32_t lightCount = 0, lastLightCount = 0;
  std::array<webgpu::scene_fx::PointLight, webgpu::scene_fx::MaxLights * 2> lights, lastLights;
  uint32_t drawCallCount = 0;
  uint32_t mergedDrawCallCount = 0;
  bool inOffscreen = false;
  std::optional<RenderPass> suspendedEfbPass;
  Viewport suspendedEfbViewport;
  ClipRect suspendedEfbScissor;
  webgpu::TextureWithSampler offscreenColor;
  webgpu::TextureWithSampler offscreenDepth;
  Viewport cachedViewport;
  ClipRect cachedScissor;
  bool suppressRenderWorker = false;
  bool normalRequested = false;
  pixel_perfect::GuiProjectionTracker projectionTracker;
#ifdef AURORA_GFX_DEBUG_GROUPS
  std::vector<std::string> debugGroupStack;
#endif

  [[nodiscard]] bool active() const noexcept { return packet != nullptr; }

  FramePacket& frame() const {
    CHECK(packet != nullptr, "No active recording session");
    return *packet;
  }

  RenderPassList& passes() const { return frame().renderPasses; }
};

FrameRecorder g_recorder;

std::string pass_label(std::string_view kind) {
#ifdef AURORA_GFX_DEBUG_GROUPS
  if (!g_recorder.debugGroupStack.empty()) {
    return fmt::format("{} ({})", kind, g_recorder.debugGroupStack.back());
  }
#endif
  return std::string{kind};
}

wgpu::Texture velocityTarget, resolvedVelocity;

void set_efb_targets(RenderPass& pass) {
  const auto layout = scene_render_target_layout();
  pass.colorAttachmentCount = layout.colorAttachmentCount;
  auto& sceneColor = pass.colorAttachments[SceneColorAttachmentIndex];
  sceneColor.semantic = ColorAttachmentSemantic::SceneColor;
  sceneColor.format = layout.colorAttachments[SceneColorAttachmentIndex].format;
  sceneColor.size = webgpu::g_frameBuffer.size;
  sceneColor.view = webgpu::g_frameBuffer.view;
  sceneColor.resolveView = layout.sampleCount > 1 ? webgpu::g_frameBufferResolved.view : nullptr;
  for (uint32_t i = SceneColorAttachmentIndex + 1; i < layout.colorAttachmentCount; ++i) {
    auto& color = pass.colorAttachments[i];
    color.semantic = layout.colorAttachments[i].semantic;
    color.format = layout.colorAttachments[i].format;
    if (color.semantic == ColorAttachmentSemantic::Normal) {
      color.size = webgpu::g_normalBuffer.size;
      color.view = webgpu::g_normalBuffer.view;
    } else if (color.semantic == ColorAttachmentSemantic::Velocity) {
      const auto samples = layout.sampleCount;
      const auto size = webgpu::g_frameBuffer.size;
      if (!velocityTarget || velocityTarget.GetWidth() != size.width || velocityTarget.GetHeight() != size.height ||
          velocityTarget.GetSampleCount() != samples) {
        wgpu::TextureDescriptor desc{.label = "GX velocity", .usage = wgpu::TextureUsage::RenderAttachment,
            .size = size, .format = color.format, .sampleCount = samples};
        if (samples == 1) desc.usage |= wgpu::TextureUsage::CopySrc;
        velocityTarget = webgpu::g_device.CreateTexture(&desc);
        resolvedVelocity = {};
        if (samples > 1) {
          desc.sampleCount = 1;
          desc.usage |= wgpu::TextureUsage::CopySrc;
          resolvedVelocity = webgpu::g_device.CreateTexture(&desc);
        }
      }
      color.size = size;
      color.view = velocityTarget.CreateView();
      if (resolvedVelocity) color.resolveView = resolvedVelocity.CreateView();
      pass.velocitySource = resolvedVelocity ? resolvedVelocity : velocityTarget;
    } else {
      AURORA_ASSERT(false, "Scene render-target attachment {} has no backing texture", i);
    }
  }
  pass.depthStencilView = webgpu::g_depthBuffer.view;
  pass.depthStencilFormat = layout.depthStencilFormat;
  pass.copySourceTexture =
      webgpu::g_graphicsConfig.msaaSamples > 1 ? webgpu::g_frameBufferResolved.texture : webgpu::g_frameBuffer.texture;
  pass.copySourceView =
      webgpu::g_graphicsConfig.msaaSamples > 1 ? webgpu::g_frameBufferResolved.view : webgpu::g_frameBuffer.view;
  pass.copySourceDepthView = webgpu::g_depthBuffer.view;
  if (webgpu::g_graphicsConfig.normalBuffer) {
    pass.copySourceNormalTexture = webgpu::g_normalBuffer.texture;
  }
  pass.msaaSamples = layout.sampleCount;
  pass.hasDepth = true;
  pass.hasStencil = false;
}

void set_single_color_target(RenderPass& pass, wgpu::TextureFormat format, const wgpu::Extent3D size,
                             wgpu::TextureView view, wgpu::TextureView resolveView = {}) {
  auto& color = pass.colorAttachments[SceneColorAttachmentIndex];
  color.semantic = ColorAttachmentSemantic::SceneColor;
  color.format = format;
  color.size = size;
  color.view = std::move(view);
  color.resolveView = std::move(resolveView);
  pass.colorAttachmentCount = 1;
}

struct OffscreenCacheKey {
  uint32_t width;
  uint32_t height;
  wgpu::TextureFormat colorFormat;
  wgpu::TextureFormat depthFormat;

  bool operator==(const OffscreenCacheKey&) const = default;
  template <typename H>
  friend H AbslHashValue(H h, const OffscreenCacheKey& key) {
    return H::combine(std::move(h), key.width, key.height, key.colorFormat, key.depthFormat);
  }
};
struct OffscreenCacheEntry {
  webgpu::TextureWithSampler color;
  webgpu::TextureWithSampler depth;

  uint64_t size_bytes() const {
    return calc_texture_size(color.format, color.size.width, color.size.height, 1) +
           calc_texture_size(depth.format, depth.size.width, depth.size.height, 1);
  }
};
LruCache<OffscreenCacheKey, OffscreenCacheEntry> g_offscreenCache{RenderTextureCacheLimits};

// Pooled destinations for the public resolve_pass API. Entries are recycled
// per frame slot: a slot is only re-acquired after the render worker has
// submitted its previous frame, and queue serialization orders the new frame's
// copies after the old frame's reads.
struct PassSnapshotEntry {
  webgpu::TextureWithSampler color;
  webgpu::TextureWithSampler depth; // R32Float raw depth
  webgpu::TextureWithSampler normal;
  wgpu::Texture velocity;
};
struct PassSnapshotPool {
  std::vector<PassSnapshotEntry> entries;
  size_t used = 0;
};
std::array<PassSnapshotPool, FrameSlotCount> g_passSnapshotPools;

PassSnapshotEntry& acquire_pass_snapshot(uint32_t width, uint32_t height, bool wantColor, bool wantDepth,
                                         bool wantNormal) {
  auto& pool = g_passSnapshotPools[g_recorder.frameSlot];
  if (pool.used == pool.entries.size()) {
    pool.entries.emplace_back();
  }
  auto& entry = pool.entries[pool.used++];
  const wgpu::Extent3D size{width, height, 1};
  if (wantColor && (!entry.color.texture || entry.color.size.width != width || entry.color.size.height != height ||
                    entry.color.format != webgpu::g_graphicsConfig.surfaceConfiguration.format)) {
    const auto format = webgpu::g_graphicsConfig.surfaceConfiguration.format;
    const wgpu::TextureDescriptor desc{
        .label = "Pass Snapshot Color",
        .usage = wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc,
        .dimension = wgpu::TextureDimension::e2D,
        .size = size,
        .format = format,
        .mipLevelCount = 1,
        .sampleCount = 1,
    };
    auto texture = webgpu::g_device.CreateTexture(&desc);
    auto view = texture.CreateView();
    entry.color = webgpu::TextureWithSampler{
        .texture = std::move(texture),
        .view = std::move(view),
        .size = size,
        .format = format,
    };
  }
  if (wantDepth && (!entry.depth.texture || entry.depth.size.width != width || entry.depth.size.height != height)) {
    const wgpu::TextureDescriptor desc{
        .label = "Pass Snapshot Depth",
        .usage =
            wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc,
        .dimension = wgpu::TextureDimension::e2D,
        .size = size,
        .format = wgpu::TextureFormat::R32Float,
        .mipLevelCount = 1,
        .sampleCount = 1,
    };
    auto texture = webgpu::g_device.CreateTexture(&desc);
    auto view = texture.CreateView();
    entry.depth = webgpu::TextureWithSampler{
        .texture = std::move(texture),
        .view = std::move(view),
        .size = size,
        .format = wgpu::TextureFormat::R32Float,
    };
  }
  if (wantNormal && (!entry.normal.texture || entry.normal.size.width != width || entry.normal.size.height != height)) {
    const wgpu::TextureDescriptor desc{
        .label = "Pass Snapshot Normal",
        .usage = wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc,
        .dimension = wgpu::TextureDimension::e2D,
        .size = size,
        .format = webgpu::NormalBufferFormat,
        .mipLevelCount = 1,
        .sampleCount = 1,
    };
    auto texture = webgpu::g_device.CreateTexture(&desc);
    auto view = texture.CreateView();
    entry.normal = webgpu::TextureWithSampler{
        .texture = std::move(texture),
        .view = std::move(view),
        .size = size,
        .format = webgpu::NormalBufferFormat,
    };
  }
  return entry;
}

wgpu::TextureView snapshot_velocity(RenderPass& pass) {
  if (!pass.velocitySource) return {};
  const auto size = pass.colorAttachments[SceneColorAttachmentIndex].size;
  auto& snapshot = acquire_pass_snapshot(size.width, size.height, false, false, false).velocity;
  if (!snapshot || snapshot.GetWidth() != size.width || snapshot.GetHeight() != size.height) {
    const wgpu::TextureDescriptor desc{.label = "Display velocity snapshot",
        .usage = wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::TextureBinding,
        .size = size, .format = wgpu::TextureFormat::RGBA16Float};
    snapshot = webgpu::g_device.CreateTexture(&desc);
  }
  pass.velocitySnapshot = snapshot;
  return snapshot.CreateView();
}

void snapshot_current_pass_color(webgpu::TextureWithSampler& output, wgpu::TextureView& depth) {
  auto& pass = g_recorder.passes()[g_recorder.currentRenderPass];
  const auto& size = pass.colorAttachments[SceneColorAttachmentIndex].size;
  const auto mode = webgpu::upscale::settings().mode;
  const bool captureDepth = (mode == AURORA_UPSCALER_FSR3 || mode == AURORA_UPSCALER_DLSS) &&
      pass.copySourceDepthView && !pass.snapshotDepthDst && tex_copy_conv::snapshot_depth_supported();
  auto& entry = acquire_pass_snapshot(size.width, size.height, true, captureDepth, false);
  depth = captureDepth ? entry.depth.view : wgpu::TextureView{};
  if (captureDepth) pass.snapshotDepthDst = depth;
  AURORA_ASSERT(!pass.snapshotColorDst, "Pixel-perfect GUI snapshot collided with another color consumer");
  pass.snapshotColorDst = entry.color.texture;
  output = entry.color;
  output.sampler = webgpu::present_source().sampler;
}

FramePacket& current_frame_packet() { return g_recorder.frame(); }

RenderPassList& current_render_passes() { return g_recorder.passes(); }

StagingHighWater current_high_water(const FramePacket& frame) noexcept {
  return {
      .verts = static_cast<uint32_t>(frame.verts.size()),
      .uniforms = static_cast<uint32_t>(frame.uniforms.size()),
      .indices = static_cast<uint32_t>(frame.indices.size()),
      .storage = static_cast<uint32_t>(frame.storage.size()),
      .textureUpload = static_cast<uint32_t>(frame.textureUpload.size()),
      .textureUploadCount = frame.textureUploads.size(),
  };
}

FrameOp capture_frame_op(FramePacket& frame, FrameOpType type, uint32_t index) {
  FrameOp op{
      .type = type,
      .index = index,
      .renderPass =
          type == FrameOpType::RenderPass && index < frame.renderPasses.size() ? &frame.renderPasses[index] : nullptr,
      .textureCopy = type == FrameOpType::TextureCopy && index < frame.textureCopies.size()
                         ? &frame.textureCopies[index]
                         : nullptr,
      .encoderTask =
          type == FrameOpType::EncoderTask && index < frame.encoderTasks.size() ? &frame.encoderTasks[index] : nullptr,
      .readbackTask =
          type == FrameOpType::Readback && index < frame.readbackTasks.size() ? &frame.readbackTasks[index] : nullptr,
      .highWater = current_high_water(frame),
  };
  // The worker encodes in FIFO order. Publish only uploads added since the
  // previous op, without exposing the producer's growing deque to the worker.
  const size_t first = frame.ops.empty() ? 0 : frame.ops.back().highWater.textureUploadCount;
  op.textureUploads.reserve(op.highWater.textureUploadCount - first);
  for (size_t i = first; i < op.highWater.textureUploadCount; ++i) {
    op.textureUploads.push_back(&frame.textureUploads[i]);
  }
  return op;
}

void seal_pass(FramePacket& frame, uint32_t passIndex) {
  if (passIndex >= frame.renderPasses.size()) {
    return;
  }
  auto& pass = frame.renderPasses[passIndex];
  if (pass.sealed) {
    return;
  }
  pass.sealed = true;
}

Range push(ByteBuffer& target, const uint8_t* data, size_t length, size_t alignment) {
  if (alignment != 0) {
    const size_t begin = target.size();
    const size_t alignedBegin = AURORA_ALIGN(begin, alignment);
    if (alignedBegin > begin) {
      target.append_zeroes(alignedBegin - begin);
    }
  }
  const auto begin = target.size();
  if (length > 0) {
    target.append(data, length);
  }
  return {static_cast<uint32_t>(begin), static_cast<uint32_t>(length)};
}

Range map(ByteBuffer& target, size_t length, size_t alignment) {
  if (alignment != 0) {
    const size_t begin = target.size();
    const size_t alignedBegin = AURORA_ALIGN(begin, alignment);
    if (alignedBegin > begin) {
      target.append_zeroes(alignedBegin - begin);
    }
  }
  auto begin = target.size();
  if (length > 0) {
    target.append_zeroes(length);
  }
  return {static_cast<uint32_t>(begin), static_cast<uint32_t>(length)};
}

// For our public API, warn instead of fatal-ing when called outside an active recording frame.
bool check_recording(const char* name) {
  if (!g_recorder.active())
    UNLIKELY {
      Log.warn("{}: called outside an active frame", name);
      return false;
    }
  return true;
}

void push_command(CommandType type, const Command::Data& data) {
  if (g_recorder.currentRenderPass == UINT32_MAX)
    UNLIKELY {
      Log.warn("Dropping command {}", magic_enum::enum_name(type));
      return;
    }
  auto& renderPass = current_render_passes()[g_recorder.currentRenderPass];
  AURORA_ASSERT(!renderPass.sealed, "Attempted to append command {} to sealed render pass {}",
                magic_enum::enum_name(type), g_recorder.currentRenderPass);
  if (type == CommandType::Draw || type == CommandType::CustomDraw) {
    renderPass.hasDraws = true;
  }
  renderPass.commands.push_back({
      .type = type,
#ifdef AURORA_GFX_DEBUG_GROUPS
      .debugGroupStack = g_recorder.debugGroupStack,
#endif
      .data = data,
  });
}

template <class T>
concept InlinePayload =
    std::is_trivially_copyable_v<T> && std::is_aggregate_v<T> && std::is_trivially_destructible_v<T>;

template <InlinePayload T>
T& inline_payload(void* ptr) noexcept {
  // C++20 equivalent of C++23's std::start_lifetime_as
  return *std::launder(static_cast<T*>(std::memmove(ptr, ptr, sizeof(T))));
}

template <auto Renderer, InlinePayload T>
void encode_draw(void* payload, const wgpu::RenderPassEncoder& pass, const RenderPass& passInfo) {
  const T& data = inline_payload<T>(payload);
  if constexpr (std::is_invocable_v<decltype(Renderer), const T&, const wgpu::RenderPassEncoder&,
                                    const wgpu::Extent3D&>) {
    Renderer(data, pass, passInfo.colorAttachments[SceneColorAttachmentIndex].size);
  } else {
    static_assert(std::is_invocable_v<decltype(Renderer), const T&, const wgpu::RenderPassEncoder&>);
    Renderer(data, pass);
  }
}

template <auto Renderer, InlinePayload T>
DrawCommand make_draw_command(const T& data) {
  static_assert(sizeof(T) <= InlineDrawPayloadSize);
  static_assert(alignof(T) <= alignof(std::max_align_t));
  DrawCommand command{.encoder = encode_draw<Renderer, T>};
  std::memcpy(command.payload.data(), &data, sizeof(data));
  return command;
}

void push_draw_command(DrawCommand data) {
  push_command(CommandType::Draw, Command::Data{.draw = data});
  ++g_recorder.drawCallCount;
}

OffscreenCacheEntry get_offscreen_textures(uint32_t width, uint32_t height) {
  const auto colorFormat = webgpu::g_graphicsConfig.surfaceConfiguration.format;
  const auto depthFormat = webgpu::g_graphicsConfig.depthFormat;
  const OffscreenCacheKey key{width, height, colorFormat, depthFormat};
  if (const auto* entry = g_offscreenCache.find(key)) {
    return *entry;
  }
  const wgpu::Extent3D size{width, height, 1};
  const wgpu::TextureDescriptor colorDesc{
      .label = "Offscreen Color",
      .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc |
               wgpu::TextureUsage::CopyDst,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = colorFormat,
      .mipLevelCount = 1,
      .sampleCount = 1,
  };
  auto colorTexture = webgpu::g_device.CreateTexture(&colorDesc);
  auto colorView = colorTexture.CreateView();
  webgpu::TextureWithSampler color{
      .texture = std::move(colorTexture),
      .view = std::move(colorView),
      .size = size,
      .format = colorFormat,
  };
  const wgpu::TextureDescriptor depthDesc{
      .label = "Offscreen Depth",
      .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = depthFormat,
      .mipLevelCount = 1,
      .sampleCount = 1,
  };
  auto depthTexture = webgpu::g_device.CreateTexture(&depthDesc);
  auto depthView = depthTexture.CreateView();
  webgpu::TextureWithSampler depth{
      .texture = std::move(depthTexture),
      .view = std::move(depthView),
      .size = size,
      .format = depthFormat,
  };
  OffscreenCacheEntry entry{
      .color = std::move(color),
      .depth = std::move(depth),
  };
  g_offscreenCache.insert(key, entry, entry.size_bytes());
  return entry;
}

void enqueue_pass(FramePacket& frame, uint32_t passIndex);

void resume_efb_pass_loading(const RenderPass& prevPass) {
  RenderPass newPass{
      .label = pass_label("EFB"),
      .colorAttachments = prevPass.colorAttachments,
      .colorAttachmentCount = prevPass.colorAttachmentCount,
      .depthStencilView = prevPass.depthStencilView,
      .depthStencilFormat = prevPass.depthStencilFormat,
      .copySourceTexture = prevPass.copySourceTexture,
      .copySourceView = prevPass.copySourceView,
      .copySourceDepthView = prevPass.copySourceDepthView,
      .copySourceNormalTexture = prevPass.copySourceNormalTexture,
      .velocitySource = prevPass.velocitySource,
      .msaaSamples = prevPass.msaaSamples,
      .clearDepth = false,
      .hasDepth = prevPass.hasDepth,
      .hasStencil = prevPass.hasStencil,
      .suppressDlssJitter = prevPass.suppressDlssJitter,
  };
  for (uint32_t i = 0; i < newPass.colorAttachmentCount; ++i) {
    newPass.colorAttachments[i].loadOp = wgpu::LoadOp::Undefined;
    newPass.colorAttachments[i].clear = false;
  }
  newPass.commands.reserve(InitialPassCommands);
  current_render_passes().emplace_back(std::move(newPass));
  ++g_recorder.currentRenderPass;
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});
}

void suspend_efb() {
  AURORA_ASSERT(g_recorder.active() && g_recorder.currentRenderPass != UINT32_MAX,
                "suspend_efb called outside of an active recording frame");
  AURORA_ASSERT(!g_recorder.inOffscreen, "suspend_efb called while offscreen rendering is active");
  AURORA_ASSERT(!g_recorder.suspendedEfbPass, "suspend_efb called with an EFB pass already suspended");

  auto& currentPass = current_render_passes()[g_recorder.currentRenderPass];
  if (!currentPass.has_consumer()) {
    g_recorder.suspendedEfbPass = std::move(currentPass);
    current_render_passes().pop_back();
    --g_recorder.currentRenderPass;
  } else {
    enqueue_pass(current_frame_packet(), g_recorder.currentRenderPass);
  }
  g_recorder.suspendedEfbViewport = g_recorder.cachedViewport;
  g_recorder.suspendedEfbScissor = g_recorder.cachedScissor;
}

void finish_current_offscreen() {
  AURORA_ASSERT(g_recorder.active() && g_recorder.currentRenderPass != UINT32_MAX,
                "finish_current_offscreen called outside of an active recording frame");
  AURORA_ASSERT(g_recorder.inOffscreen, "finish_current_offscreen called without an active offscreen pass");

  auto& offscreenPass = current_render_passes()[g_recorder.currentRenderPass];
  offscreenPass.discardable = !offscreenPass.has_consumer();
  enqueue_pass(current_frame_packet(), g_recorder.currentRenderPass);
  g_recorder.offscreenColor = {};
  g_recorder.offscreenDepth = {};
}

void start_offscreen(uint32_t width, uint32_t height) {
  AURORA_ASSERT(width != 0 && height != 0, "start_offscreen requires nonzero dimensions ({}x{})", width, height);
  AURORA_ASSERT(g_recorder.active(), "start_offscreen called outside of an active recording frame");

  auto offscreenEntry = get_offscreen_textures(width, height);
  g_recorder.offscreenColor = std::move(offscreenEntry.color);
  g_recorder.offscreenDepth = std::move(offscreenEntry.depth);

  RenderPass newPass{
      .label = pass_label("Offscreen"),
      .depthStencilView = g_recorder.offscreenDepth.view,
      .depthStencilFormat = g_recorder.offscreenDepth.format,
      .copySourceTexture = g_recorder.offscreenColor.texture,
      .copySourceView = g_recorder.offscreenColor.view,
      .copySourceDepthView = g_recorder.offscreenDepth.view,
      .msaaSamples = 1,
      .clearDepthValue = gx::UseReversedZ ? 0.f : 1.f,
      .clearDepth = true,
      .hasDepth = true,
      .hasStencil = false,
      .requireReadyPipelines = true,
  };
  set_single_color_target(newPass, g_recorder.offscreenColor.format, {width, height}, g_recorder.offscreenColor.view);
  current_render_passes().emplace_back(std::move(newPass));
  ++g_recorder.currentRenderPass;
  g_recorder.inOffscreen = true;

  g_recorder.cachedViewport = {0.f, 0.f, static_cast<float>(width), static_cast<float>(height), 0.f, 1.f};
  g_recorder.cachedScissor = {0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)};
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});
}

void restore_efb() {
  AURORA_ASSERT(g_recorder.active(), "restore_efb called outside of an active recording frame");
  AURORA_ASSERT(g_recorder.inOffscreen, "restore_efb called without a suspended EFB pass");

  g_recorder.inOffscreen = false;
  if (g_recorder.suspendedEfbPass) {
    current_render_passes().emplace_back(std::move(*g_recorder.suspendedEfbPass));
    g_recorder.suspendedEfbPass.reset();
  } else {
    auto& pass = current_render_passes().emplace_back();
    pass.label = pass_label("EFB");
    set_efb_targets(pass);
    for (uint32_t i = 0; i < pass.colorAttachmentCount; ++i) {
      pass.colorAttachments[i].clear = false;
      pass.colorAttachments[i].loadOp = wgpu::LoadOp::Undefined;
    }
    pass.clearDepth = false;
  }
  ++g_recorder.currentRenderPass;
  set_efb_targets(current_render_passes()[g_recorder.currentRenderPass]);

  g_recorder.cachedViewport = g_recorder.suspendedEfbViewport;
  g_recorder.cachedScissor = g_recorder.suspendedEfbScissor;
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});
}

} // namespace
} // namespace aurora::gfx

namespace aurora::webgpu::rtgi {
void submit_bvh_job(std::shared_ptr<BvhJob> job) {
  struct Builder {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::shared_ptr<BvhJob>> queue;
    Builder() {
      std::thread([this] {
        // The render worker joins this build before encoding the lit pass, so it must not wait behind
        // normal-priority work.
        thread::set_current({.name = "Aurora RTGI BVH", .priority = thread::Priority::High});
        for (;;) {
          std::shared_ptr<BvhJob> next;
          {
            std::unique_lock lock{mutex};
            cv.wait(lock, [this] { return !queue.empty(); });
            next = std::move(queue.front());
            queue.pop_front();
          }
          build_bvh_parallel(next->triangles, next->nodes);
          next->done.store(true, std::memory_order_release);
          next->done.notify_all();
        }
      }).detach();
    }
  };
  static Builder* builder = new Builder();  // intentionally leaked: the detached thread outlives statics
  {
    std::lock_guard lock{builder->mutex};
    builder->queue.push_back(std::move(job));
  }
  builder->cv.notify_one();
}
} // namespace aurora::webgpu::rtgi

namespace aurora::gfx {
namespace {
void enqueue_op(FramePacket& frame, uint32_t opIndex) {
  if (opIndex >= frame.ops.size() || g_recorder.suppressRenderWorker) {
    return;
  }
  // Frame ops are immutable deque elements retained until the worker finishes.
  const auto* recorded = &frame.ops[opIndex];
  render_worker::enqueue_encode_pass(frame.frameId, opIndex, [packet = &frame, recorded] {
    const auto& op = *recorded;
    if (op.renderPass == nullptr && op.textureCopy == nullptr && op.encoderTask == nullptr &&
        op.readbackTask == nullptr) {
      return;
    }
    if (op.encoderTask || op.readbackTask) render_worker::clear_idle_render();
    static const bool slowLog = [] {
      const char* v = std::getenv("SIN_GX_SLOW_LOG");
      return v && *v && *v != '0';
    }();
    const auto slowStart = slowLog ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    encode_op(packet->encoder, *packet, op);
    if (slowLog) {
      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - slowStart).count();
      if (ms > 8.0) {
        std::fprintf(stderr, "[encode-slow] op type=%d pass='%s' cmds=%zu uploads=%zu took %.1fms\n",
                     int(op.type), op.renderPass ? op.renderPass->label.c_str() : "", op.renderPass ? op.renderPass->commands.size() : size_t{0}, op.textureUploads.size(), ms);
      }
    }
  });
}

// Off-screen scenery stays in the BVH for RTGI with retention, and always for shadows and volumetrics
// (an occluder above or behind the camera still casts into the view).
bool retain_scene_geometry() noexcept {
  return (aurora_ray_traced_gi_enabled() && aurora_retain_culled_gi_enabled()) || webgpu::scene_fx::shadows_enabled() ||
         webgpu::scene_fx::volumetrics_enabled();
}

// The stage light is the brightest directional GX light (a light position far from the camera) used by
// lit opaque world draws; fog comes from the same draws.
void observe_scene_light() noexcept {
  const auto& gx = gx::g_gxState;
  auto& fx = g_recorder.sceneFx;
  // GX perspective fog: A = n*f / ((f-n)(end-start)), C = start/(end-start); the projection holds
  // -n*f/(f-n) in m2[3], so end-start = -m2[3]/A.
  if (gx.fog.type != GX_FOG_NONE && !fx.fogValid && gx.fog.a > 0.f && gx.proj.m2[3] < 0.f) {
    const float span = -gx.proj.m2[3] / gx.fog.a;
    if (std::isfinite(span) && span > 0.f) {
      fx.fogValid = true;
      fx.fogColor = {gx.fog.color[0], gx.fog.color[1], gx.fog.color[2]};
      fx.fogStart = gx.fog.c * span;
      fx.fogEnd = fx.fogStart + span;
    }
  }
  for (unsigned channel = 0; channel < 2; ++channel) {
    const auto mask = gx.colorChannelState[channel].lightMask;
    for (unsigned i = 0; i < GX::MaxLights; ++i) {
      if (!mask.test(i)) continue;
      const auto& light = gx.lights[i];
      const float px = light.pos[0], py = light.pos[1], pz = light.pos[2];
      const float distance = std::sqrt(px * px + py * py + pz * pz);
      if (!(distance > 1.e4f) || !std::isfinite(distance)) continue;
      const float weight = 0.2126f * light.color[0] + 0.7152f * light.color[1] + 0.0722f * light.color[2];
      if (weight <= g_recorder.sunWeight) continue;
      g_recorder.sunWeight = weight;
      fx.sunValid = true;
      fx.sunDirection = {px / distance, py / distance, pz / distance};
      const float peak = std::max({light.color[0], light.color[1], light.color[2], 1e-4f});
      fx.sunColor = {light.color[0] / peak, light.color[1] / peak, light.color[2] / peak};
    }
  }
}

void fill_scene_fx(webgpu::scene_fx::Frame& out) noexcept {
  out = g_recorder.sceneFx;
  AuroraSceneLight scene{};
  aurora_read_scene_light(&scene);
  const float up = std::sqrt(scene.cameraUp[0] * scene.cameraUp[0] + scene.cameraUp[1] * scene.cameraUp[1] +
                             scene.cameraUp[2] * scene.cameraUp[2]);
  if (up > 0.5f) {
    out.upValid = true;
    out.up = {scene.cameraUp[0] / up, scene.cameraUp[1] / up, scene.cameraUp[2] / up};
  }
  // Emissive lights of the previous frame, temporally stabilised. The game's glow sprites (muzzle flashes,
  // shot cores, charge halos) blink, resize and change alpha every frame or two; turned straight into point
  // lights they switched the whole surrounding light wash on and off each frame. Each light is matched to a
  // tracked light near the same place and follows it smoothly; unmatched tracked lights fade out instead of
  // vanishing, and new ones fade in.
  using webgpu::scene_fx::PointLight;
  struct Tracked {
    PointLight light;
    bool seen;
  };
  static std::vector<Tracked> tracked;
  constexpr float Rise = 0.2f, Fall = 0.15f, Fade = 0.85f, Follow = 0.6f, Drop = 0.02f;
  constexpr size_t TrackLimit = 128;
  for (auto& t : tracked) t.seen = false;
  const uint32_t count = g_recorder.lastLightCount;
  const auto& lights = g_recorder.lastLights;
  std::array<uint32_t, webgpu::scene_fx::MaxLights * 2> order{};
  for (uint32_t i = 0; i < count; ++i) order[i] = i;
  std::sort(order.begin(), order.begin() + count, [&](uint32_t a, uint32_t b) {
    return lights[a].intensity * lights[a].radius > lights[b].intensity * lights[b].radius;
  });
  const auto mix = [](float a, float b, float t) { return a + (b - a) * t; };
  for (uint32_t n = 0; n < count; ++n) {
    const PointLight& l = lights[order[n]];
    Tracked* best = nullptr;
    float bestD2 = 0.f;
    for (auto& t : tracked) {
      if (t.seen) continue;
      float d2 = 0.f;
      for (unsigned k = 0; k < 3; ++k) d2 += (t.light.position[k] - l.position[k]) * (t.light.position[k] - l.position[k]);
      const float reach = 0.6f * std::max(t.light.radius, l.radius);
      if (d2 < reach * reach && (!best || d2 < bestD2)) { best = &t; bestD2 = d2; }
    }
    if (best) {
      auto& s = best->light;
      for (unsigned k = 0; k < 3; ++k) {
        s.position[k] = mix(s.position[k], l.position[k], Follow);
        s.color[k] = mix(s.color[k], l.color[k], Rise);
      }
      s.radius = mix(s.radius, l.radius, Rise);
      s.intensity = mix(s.intensity, l.intensity, l.intensity > s.intensity ? Rise : Fall);
      best->seen = true;
    } else if (tracked.size() < TrackLimit) {
      PointLight s = l;
      s.intensity = l.intensity * Rise;
      tracked.push_back({s, true});
    }
  }
  for (auto& t : tracked)
    if (!t.seen) t.light.intensity *= Fade;
  std::erase_if(tracked, [&](const Tracked& t) { return t.light.intensity < Drop; });
  std::sort(tracked.begin(), tracked.end(), [](const Tracked& a, const Tracked& b) {
    return a.light.intensity * a.light.radius > b.light.intensity * b.light.radius;
  });
  out.lightCount = std::min<uint32_t>(uint32_t(tracked.size()), webgpu::scene_fx::MaxLights);
  for (uint32_t i = 0; i < out.lightCount; ++i) out.lights[i] = tracked[i].light;
}

void enqueue_pass(FramePacket& frame, uint32_t passIndex) {
  auto& pass = frame.renderPasses[passIndex];
  if (pass.giGeometry && pass.copySourceTexture && pass.copySourceDepthView &&
      tex_copy_conv::snapshot_depth_supported()) {
    if (pass.giGeometry >= g_recorder.giPeak) {
      g_recorder.giPeak = pass.giGeometry;
      g_recorder.giPeakPass = passIndex;
    }
    const bool matches = passIndex == g_recorder.giLastPass &&
                         pass.giGeometry >= std::max(1u, g_recorder.giLastPeak / 2);
    const bool substantial = pass.giGeometry >= std::max(4u, g_recorder.giLastPeak);
    if (!g_recorder.giScheduled && (matches || substantial)) {
      const auto& size = pass.colorAttachments[SceneColorAttachmentIndex].size;
      pass.applyAmbientOcclusion = aurora_ambient_occlusion_enabled();
      pass.applyGlobalIllumination = aurora_global_illumination_enabled() || aurora_ray_traced_gi_enabled();
      pass.applyRayTracedGi = aurora_ray_traced_gi_enabled();
      pass.applySceneFx = webgpu::scene_fx::any_enabled();
      if (static const bool fxDebug = std::getenv("SIN_FX_DEBUG") != nullptr; fxDebug)
        std::fprintf(stderr, "[fx-pass] idx=%u geo=%u tris=%zu matches=%d\n", passIndex, pass.giGeometry,
                     pass.giTriangles.size(), int(matches));
      if (pass.applySceneFx) fill_scene_fx(pass.sceneFx);
      pass.giDepth = acquire_pass_snapshot(size.width, size.height, false, true, false).depth;
      if (!pass.giTriangles.empty() && g_recorder.giCameraSampled) {
        const auto liveCount = pass.giTriangles.size();
        pass.giRetainedCount = g_recorder.giHistory.extend(pass.giTriangles, g_recorder.giCamera,
                                                           pass.giProjection, pass.giScreenCenter);
        if (pass.giRetainedCount && webgpu::upscale::culled_comparison_pending()) {
          pass.giUnretained.assign(pass.giTriangles.begin(), pass.giTriangles.begin()+liveCount);
          webgpu::rtgi::build_bvh(pass.giUnretained, pass.giUnretainedNodes);
          Log.info("RTGI comparison uses {} live and {} retained triangles", liveCount, pass.giRetainedCount);
        }
      }
      pass.giNodes.swap(frame.giNodeScratch);
      static const bool deferBvh = [] {
        const char* v = std::getenv("SIN_BVH_DEFER");
        return !(v && *v == '0');
      }();
      if (deferBvh && !pass.giTriangles.empty()) {
        auto job = std::make_shared<webgpu::rtgi::BvhJob>();
        job->triangles.swap(pass.giTriangles);
        job->nodes.swap(pass.giNodes);
        pass.giBvhJob = job;
        webgpu::rtgi::submit_bvh_job(std::move(job));
      } else {
        webgpu::rtgi::build_bvh(pass.giTriangles, pass.giNodes);
      }
      pass.discardable = false;
      g_recorder.giScheduled = true;
    }
  }
  if (pass.giNodes.empty() && !pass.giBvhJob) {
    pass.giTriangles.clear();
    if (pass.giTriangles.capacity() > frame.giTriangleScratch.capacity())
      pass.giTriangles.swap(frame.giTriangleScratch);
  }
  seal_pass(frame, passIndex);
  const auto opIndex = static_cast<uint32_t>(frame.ops.size());
  frame.ops.emplace_back(capture_frame_op(frame, FrameOpType::RenderPass, passIndex));
  enqueue_op(frame, opIndex);
}
} // namespace

namespace detail {

void begin_recording(FramePacket& packet, size_t frameSlot) {
  CHECK(!g_recorder.active(), "A recording session is already active");
  if (g_recorder.normalRequested && webgpu::enable_normal_buffer()) {
    g_recorder.normalRequested = false;
  }
  if (static const bool fxDebug = std::getenv("SIN_FX_DEBUG") != nullptr; fxDebug) {
    const auto& fx = g_recorder.sceneFx;
    std::fprintf(stderr, "[fx-frame] sched=%d peak=%u@%u last=%u@%u sun=%d %.3f %.3f %.3f w=%.3f fog=%d %.0f-%.0f lights=%u\n",
                 int(g_recorder.giScheduled), g_recorder.giPeak, g_recorder.giPeakPass, g_recorder.giLastPeak,
                 g_recorder.giLastPass, int(fx.sunValid), fx.sunDirection[0], fx.sunDirection[1], fx.sunDirection[2],
                 g_recorder.sunWeight, int(fx.fogValid), fx.fogStart, fx.fogEnd, g_recorder.lightCount);
    for (uint32_t i = 0; i < g_recorder.lightCount; ++i) {
      const auto& l = g_recorder.lights[i];
      std::fprintf(stderr, "[fx-l] %.1f %.1f %.1f r=%.1f i=%.2f c=%.2f %.2f %.2f\n", l.position[0], l.position[1], l.position[2],
                   l.radius, l.intensity, l.color[0], l.color[1], l.color[2]);
    }
  }
  g_recorder.giLastPeak = g_recorder.giPeak;
  g_recorder.giLastPass = g_recorder.giPeakPass;
  g_recorder.giPeak = 0;
  g_recorder.giPeakPass = UINT32_MAX;
  g_recorder.giScheduled = false;
  g_recorder.giCameraSampled = false;
  g_recorder.giCamera = {};
  if (!retain_scene_geometry()) g_recorder.giHistory.clear();
  g_recorder.lastLights = g_recorder.lights;
  g_recorder.lastLightCount = g_recorder.lightCount;
  g_recorder.lightCount = 0;
  g_recorder.sunWeight = 0.f;
  g_recorder.sceneFx = {};
  g_recorder.packet = &packet;
  g_recorder.frameSlot = frameSlot;
  g_passSnapshotPools[frameSlot].used = 0;
  g_recorder.drawCallCount = 0;
  g_recorder.mergedDrawCallCount = 0;
  g_recorder.suspendedEfbPass.reset();
  g_recorder.projectionTracker.reset();

  current_render_passes().emplace_back();
  auto& pass = current_render_passes()[0];
  pass.label = pass_label("EFB");
  set_efb_targets(pass);
  pass.colorAttachments[SceneColorAttachmentIndex].clearValue = gx::g_gxState.clearColor;
  pass.clearDepthValue = gx::clear_depth_value();
  g_recorder.currentRenderPass = 0;
  g_recorder.cachedViewport = gx::mapped_render_viewport();
  g_recorder.cachedScissor = gx::mapped_render_scissor();
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});
}

RecordedFrame end_recording() {
  CHECK(g_recorder.active(), "No active recording session");
  AURORA_ASSERT(!g_recorder.inOffscreen, "end_frame called while offscreen rendering is active");
  AURORA_ASSERT(g_recorder.currentRenderPass == UINT32_MAX,
                "end_frame called before finish finalized the current render pass");
  auto& frame = g_recorder.frame();
  frame.stats.drawCallCount = g_recorder.drawCallCount;
  frame.stats.mergedDrawCallCount = g_recorder.mergedDrawCallCount;
  frame.stats.lastVertSize = frame.verts.size();
  frame.stats.lastUniformSize = frame.uniforms.size();
  frame.stats.lastIndexSize = frame.indices.size();
  frame.stats.lastStorageSize = frame.storage.size();
  frame.stats.lastTextureUploadSize = frame.textureUpload.size();

  for (auto& array : gx::g_gxState.arrays) {
    array.cachedRange = {};
  }
#if defined(AURORA_GFX_DEBUG_GROUPS)
  if (!g_recorder.debugGroupStack.empty()) {
    for (auto& item : std::ranges::reverse_view(g_recorder.debugGroupStack)) {
      Log.warn("Debug group was not popped at end of frame: {}", item);
    }
    g_recorder.debugGroupStack.clear();
  }
#endif
  const RecordedFrame recorded{.packet = g_recorder.packet, .frameSlot = g_recorder.frameSlot};
  g_recorder.packet = nullptr;
  g_recorder.frameSlot = 0;
  g_offscreenCache.end_frame();
  TracyPlot("aurora: offscreenCacheBytes", static_cast<int64_t>(g_offscreenCache.cached_bytes()));
  TracyPlot("aurora: offscreenCacheEntries", static_cast<int64_t>(g_offscreenCache.cached_count()));
  return recorded;
}

void shutdown_recording() {
  velocityTarget = {};
  resolvedVelocity = {};
  clear_scene_texture_pool();
  for (auto& pool : g_passSnapshotPools) {
    pool = {};
  }
  g_recorder.currentRenderPass = UINT32_MAX;
  g_offscreenCache.clear();
  g_recorder.offscreenColor = {};
  g_recorder.offscreenDepth = {};
  g_recorder.suspendedEfbPass.reset();
  g_recorder.inOffscreen = false;
  g_recorder.packet = nullptr;
  g_recorder.frameSlot = 0;
  g_recorder.suppressRenderWorker = false;
  g_recorder.normalRequested = false;
}

namespace testing {

void suppress_render_worker(bool suppress) noexcept { g_recorder.suppressRenderWorker = suppress; }

void seed_offscreen_cache(uint32_t width, uint32_t height, wgpu::TextureFormat colorFormat,
                          wgpu::TextureFormat depthFormat) {
  const wgpu::Extent3D size{width, height, 1};
  const OffscreenCacheEntry entry{
      .color = {.size = size, .format = colorFormat},
      .depth = {.size = size, .format = depthFormat},
  };
  g_offscreenCache.insert({width, height, colorFormat, depthFormat}, entry, entry.size_bytes());
}

OffscreenCacheStats offscreen_cache_stats() noexcept {
  return {.bytes = g_offscreenCache.cached_bytes(), .entries = g_offscreenCache.cached_count()};
}

bool is_offscreen_cached(uint32_t width, uint32_t height, wgpu::TextureFormat colorFormat,
                         wgpu::TextureFormat depthFormat) {
  return g_offscreenCache.contains({width, height, colorFormat, depthFormat});
}

} // namespace testing

void increment_merged_draw_count() noexcept {
  if (g_recorder.active()) {
    ++g_recorder.mergedDrawCallCount;
  }
}

} // namespace detail

void queue_texture_upload(TextureUpload upload) {
  if (g_recorder.currentRenderPass != UINT32_MAX) {
    AURORA_ASSERT(!current_render_passes()[g_recorder.currentRenderPass].sealed,
                  "Attempted to append texture upload to sealed render pass {}", g_recorder.currentRenderPass);
  }
  current_frame_packet().textureUploads.emplace_back(std::move(upload));
}

void queue_texture_upload_data(const uint8_t* data, uint32_t bytesPerRow, uint32_t rowsPerImage,
                               wgpu::TexelCopyTextureInfo tex, wgpu::Extent3D size) {
  const auto copyBytesPerRow = AURORA_ALIGN(bytesPerRow, 256);
  auto& frame = current_frame_packet();
  if (frame.textureUpload.size() + copyBytesPerRow * rowsPerImage <= TextureUploadSize) {
    const auto range = push_texture_data(data, bytesPerRow, rowsPerImage);
    const wgpu::TexelCopyBufferLayout layout{
        .offset = range.offset,
        .bytesPerRow = bytesPerRow,
        .rowsPerImage = rowsPerImage,
    };
    queue_texture_upload(TextureUpload{layout, std::move(tex), size});
    return;
  }

  const uint64_t uploadSize = copyBytesPerRow * rowsPerImage;
  const wgpu::BufferDescriptor descriptor{
      .label = "Overflow Texture Upload Buffer",
      .usage = wgpu::BufferUsage::MapWrite | wgpu::BufferUsage::CopySrc,
      .size = uploadSize,
      .mappedAtCreation = true,
  };
  auto buffer = webgpu::g_device.CreateBuffer(&descriptor);
  auto* dst = static_cast<uint8_t*>(buffer.GetMappedRange(0, uploadSize));
  for (uint32_t row = 0; row < rowsPerImage; ++row) {
    memcpy(dst, data, bytesPerRow);
    data += bytesPerRow;
    dst += copyBytesPerRow;
  }
  buffer.Unmap();

  const wgpu::TexelCopyBufferLayout layout{
      .offset = 0,
      .bytesPerRow = bytesPerRow,
      .rowsPerImage = rowsPerImage,
  };
  queue_texture_upload(TextureUpload{layout, std::move(tex), size, std::move(buffer)});
}

void queue_texture_copy(wgpu::TexelCopyTextureInfo src, wgpu::TexelCopyTextureInfo dst, wgpu::Extent3D size) {
  ZoneScoped;
  auto& frame = current_frame_packet();
  if (g_recorder.currentRenderPass != UINT32_MAX) {
    enqueue_pass(frame, g_recorder.currentRenderPass);
    g_recorder.currentRenderPass = UINT32_MAX;
  }

  const auto copyIndex = static_cast<uint32_t>(frame.textureCopies.size());
  frame.textureCopies.emplace_back(TextureCopy{
      .src = std::move(src),
      .dst = std::move(dst),
      .size = size,
  });
  const auto opIndex = static_cast<uint32_t>(frame.ops.size());
  frame.ops.emplace_back(capture_frame_op(frame, FrameOpType::TextureCopy, copyIndex));
  enqueue_op(frame, opIndex);
}

void begin_color_pass(const ColorPassDescriptor& desc) {
  ZoneScoped;
  auto& frame = current_frame_packet();
  if (g_recorder.currentRenderPass != UINT32_MAX) {
    enqueue_pass(frame, g_recorder.currentRenderPass);
  }

  RenderPass pass{
      .label = desc.label != nullptr ? desc.label : "",
      .depthStencilView = desc.depthStencilView,
      .depthStencilFormat = desc.depthStencilFormat,
      .msaaSamples = desc.sampleCount,
      .clearDepthValue = desc.depthClearValue,
      .depthLoadOp = desc.depthLoadOp,
      .depthStoreOp = desc.depthStoreOp,
      .stencilLoadOp = desc.stencilLoadOp,
      .stencilStoreOp = desc.stencilStoreOp,
      .stencilClearValue = desc.stencilClearValue,
      .clearDepth = desc.depthLoadOp == wgpu::LoadOp::Clear,
      .hasDepth = desc.hasDepth,
      .hasStencil = desc.hasStencil,
  };
  set_single_color_target(pass, desc.colorFormat, desc.targetSize, desc.colorView, desc.resolveView);
  auto& color = pass.colorAttachments[SceneColorAttachmentIndex];
  color.clearValue = {
      static_cast<float>(desc.clearColor.r),
      static_cast<float>(desc.clearColor.g),
      static_cast<float>(desc.clearColor.b),
      static_cast<float>(desc.clearColor.a),
  };
  color.loadOp = desc.colorLoadOp;
  color.storeOp = desc.colorStoreOp;
  color.clear = desc.colorLoadOp == wgpu::LoadOp::Clear;
  pass.commands.reserve(128);
  frame.renderPasses.emplace_back(std::move(pass));
  g_recorder.currentRenderPass = static_cast<uint32_t>(frame.renderPasses.size() - 1);

  g_recorder.cachedViewport = {
      0.f, 0.f, static_cast<float>(desc.targetSize.width), static_cast<float>(desc.targetSize.height), 0.f, 1.f};
  g_recorder.cachedScissor = {0, 0, static_cast<int32_t>(desc.targetSize.width),
                              static_cast<int32_t>(desc.targetSize.height)};
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});
}

void end_color_pass() {
  ZoneScoped;
  if (g_recorder.currentRenderPass == UINT32_MAX) {
    return;
  }
  enqueue_pass(current_frame_packet(), g_recorder.currentRenderPass);
  g_recorder.currentRenderPass = UINT32_MAX;
}

template <>
gx::DrawData* get_last_draw_command() {
  if (g_recorder.currentRenderPass >= current_render_passes().size()) {
    return nullptr;
  }
  auto& last = current_render_passes()[g_recorder.currentRenderPass].commands.back();
  if (last.type != CommandType::Draw || last.data.draw.encoder != encode_draw<gx::render, gx::DrawData>) {
    return nullptr;
  }
  return &inline_payload<gx::DrawData>(last.data.draw.payload.data());
}

Vec2<uint32_t> get_render_target_size() noexcept {
  if (g_recorder.currentRenderPass < current_render_passes().size()) {
    const auto& size =
        current_render_passes()[g_recorder.currentRenderPass].colorAttachments[SceneColorAttachmentIndex].size;
    return {size.width, size.height};
  }
  const auto windowSize = window::get_window_size();
  return {windowSize.fb_width, windowSize.fb_height};
}

void set_viewport(const Viewport& cmd) noexcept {
  if (cmd != g_recorder.cachedViewport) {
    push_command(CommandType::SetViewport, Command::Data{.setViewport = cmd});
    g_recorder.cachedViewport = cmd;
  }
}

void set_scissor(const ClipRect& cmd) noexcept {
  if (cmd != g_recorder.cachedScissor) {
    push_command(CommandType::SetScissor, Command::Data{.setScissor = cmd});
    g_recorder.cachedScissor = cmd;
  }
}

template <>
void push_draw_command(clear::DrawData data) {
  push_draw_command(make_draw_command<clear::render>(data));
}

template <>
PipelineRef pipeline_ref(const clear::PipelineConfig& config) {
  return find_pipeline(config, get_render_target_layout(), gx::g_gxState.drawsBlocking);
}

void resolve_pass_into(TextureHandle texture, ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth,
                       Vec4<float> clearColorValue, float clearDepthValue, GXTexFmt resolveFormat,
                       GXPixelFmt sourceFormat, const ResolveOptions& options) {
  // Resolve current render pass
  auto& prevPass = current_render_passes()[g_recorder.currentRenderPass];
  prevPass.requireReadyPipelines |= options.persistent;
  prevPass.resolveTarget = std::move(texture);
  prevPass.resolveRect = rect;
  prevPass.resolveFormat = resolveFormat;
  prevPass.resolveSourceFormat = sourceFormat;
  const auto srcW = static_cast<float>(prevPass.colorAttachments[SceneColorAttachmentIndex].size.width);
  const auto srcH = static_cast<float>(prevPass.colorAttachments[SceneColorAttachmentIndex].size.height);
  const auto& filter = options.copyFilter;
  prevPass.resolveCopyFilterActive = filter[0] != 0 || filter[1] != 64 || filter[2] != 0;
  // The copy clamp pins every filter tap to the first or last source row; without it a filtered
  // copy at internal resolution samples an unrelated EFB row as a visible border.
  const float clampTopPixels = options.clampTop ? static_cast<float>(rect.y) : 0.f;
  const float clampBottomPixels = options.clampBottom ? static_cast<float>(rect.y + rect.height) : srcH;
  const tex_copy_conv::Uniforms uniforms{
      .offset = {static_cast<float>(rect.x) / srcW, static_cast<float>(rect.y) / srcH},
      .scale = {static_cast<float>(rect.width) / srcW, static_cast<float>(rect.height) / srcH},
      .copyFilter = {static_cast<float>(filter[0]), static_cast<float>(filter[1]), static_cast<float>(filter[2]),
                     prevPass.resolveCopyFilterActive ? 1.f : 0.f},
      .flags = {gx::efb_has_alpha(sourceFormat) ? 0.f : 1.f, std::max(options.copyFilterRowStride, 1.f),
                (clampTopPixels + 0.5f) / srcH, (clampBottomPixels - 0.5f) / srcH},
  };
  prevPass.resolveUniformRange = push_uniform(uniforms);
  enqueue_pass(current_frame_packet(), g_recorder.currentRenderPass);

  // Populate new render pass from previous
  const auto msaaSamples = prevPass.msaaSamples;
  const auto& targetSize = prevPass.colorAttachments[SceneColorAttachmentIndex].size;
  const auto left = std::clamp<int32_t>(rect.x, 0, static_cast<int32_t>(targetSize.width));
  const auto top = std::clamp<int32_t>(rect.y, 0, static_cast<int32_t>(targetSize.height));
  const auto right = std::clamp<int32_t>(rect.x + rect.width, left, static_cast<int32_t>(targetSize.width));
  const auto bottom = std::clamp<int32_t>(rect.y + rect.height, top, static_cast<int32_t>(targetSize.height));
  const ClipRect clearRect{.x = left, .y = top, .width = right - left, .height = bottom - top};
  const bool fullTarget = left == 0 && top == 0 && right == targetSize.width && bottom == targetSize.height;
  RenderPass newPass{
      .label = pass_label(g_recorder.inOffscreen ? "Offscreen" : "EFB"),
      .colorAttachments = prevPass.colorAttachments,
      .colorAttachmentCount = prevPass.colorAttachmentCount,
      .depthStencilView = prevPass.depthStencilView,
      .depthStencilFormat = prevPass.depthStencilFormat,
      .copySourceTexture = prevPass.copySourceTexture,
      .copySourceView = prevPass.copySourceView,
      .copySourceDepthView = prevPass.copySourceDepthView,
      .copySourceNormalTexture = prevPass.copySourceNormalTexture,
      .velocitySource = prevPass.velocitySource,
      .msaaSamples = msaaSamples,
      .clearDepthValue = clearDepthValue,
      .clearDepth = clearDepth && fullTarget,
      .hasDepth = prevPass.hasDepth,
      .hasStencil = prevPass.hasStencil,
      .suppressDlssJitter = prevPass.suppressDlssJitter,
      .requireReadyPipelines = g_recorder.inOffscreen,
  };
  const bool fullColorClear = clearColor && clearAlpha && fullTarget;
  for (uint32_t i = 0; i < newPass.colorAttachmentCount; ++i) {
    auto& color = newPass.colorAttachments[i];
    color.loadOp = wgpu::LoadOp::Undefined;
    // Velocity is scene state like depth: a colour-only clear starts a post-process step (the copied scene is
    // redrawn as a screen-space composite), so the 3D motion beneath must survive it.
    if (fullTarget && ((color.semantic == ColorAttachmentSemantic::Normal && clearDepth) ||
                       (color.semantic == ColorAttachmentSemantic::Velocity && clearColor && clearDepth))) {
      color.clear = true;
    } else {
      color.clear = false;
    }
  }
  if (fullColorClear) {
    auto& sceneColor = newPass.colorAttachments[SceneColorAttachmentIndex];
    sceneColor.clear = true;
    sceneColor.clearValue = clearColorValue;
  }
  newPass.commands.reserve(InitialPassCommands);
  current_render_passes().emplace_back(std::move(newPass));
  ++g_recorder.currentRenderPass;

  const bool drawClearColor = clearColor && !fullColorClear;
  const bool drawClearAlpha = clearAlpha && !fullColorClear;
  const bool drawClearDepth = clearDepth && !fullTarget;
  if (clearRect.width > 0 && clearRect.height > 0 && (drawClearColor || drawClearAlpha || drawClearDepth)) {
    // If we're only clearing a portion of the render target (or only one of color/alpha), perform a clear draw
    push_draw_command(clear::DrawData{
        .pipeline = pipeline_ref(clear::PipelineConfig{
            .clearColor = drawClearColor,
            .clearAlpha = drawClearAlpha,
            .clearDepth = drawClearDepth,
        }),
        .color =
            wgpu::Color{
                .r = clearColorValue.x(),
                .g = clearColorValue.y(),
                .b = clearColorValue.z(),
                .a = clearColorValue.w(),
            },
        .depth = clearDepthValue,
        .rect = clearRect,
    });
  }
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});
}

void queue_palette_conv(tex_palette_conv::ConvRequest req) {
  auto& renderPass = current_render_passes()[g_recorder.currentRenderPass];
  AURORA_ASSERT(!renderPass.sealed, "Attempted to append palette conversion to sealed render pass {}",
                g_recorder.currentRenderPass);
  renderPass.paletteConvs.push_back(std::move(req));
}

bool is_offscreen() noexcept { return g_recorder.inOffscreen; }

bool has_normal_attachment() noexcept {
  CHECK(g_recorder.currentRenderPass != UINT32_MAX, "has_normal_attachment called outside of a frame");
  const auto& pass = current_render_passes()[g_recorder.currentRenderPass];
  for (uint32_t i = 0; i < pass.colorAttachmentCount; ++i) {
    if (pass.colorAttachments[i].semantic == ColorAttachmentSemantic::Normal) {
      return true;
    }
  }
  return false;
}

RenderTargetLayout get_render_target_layout() noexcept {
  CHECK(g_recorder.currentRenderPass != UINT32_MAX, "get_render_target_layout called outside of a frame");
  return current_render_passes()[g_recorder.currentRenderPass].target_layout();
}

bool push_custom_draw(DrawTypeId type, const void* payload, size_t payloadSize) {
  if (type == InvalidDrawType) {
    Log.warn("push_custom_draw: invalid draw type");
    return false;
  }
  if (payloadSize > InlineDrawPayloadSize) {
    Log.warn("push_custom_draw: payload size {} exceeds inline payload size {}", payloadSize, InlineDrawPayloadSize);
    return false;
  }
  if (payloadSize > 0 && payload == nullptr) {
    Log.warn("push_custom_draw: non-zero payload size with null payload");
    return false;
  }
  if (!find_runtime_draw_type(type)) {
    Log.warn("push_custom_draw: unregistered draw type {:#x}", type);
    return false;
  }

  gx::fifo::drain();

  if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX) {
    Log.warn("push_custom_draw: called outside an active render pass");
    return false;
  }

  CustomDrawCommand draw{};
  draw.type = type;
  draw.payloadSize = static_cast<uint32_t>(payloadSize);
  if (payloadSize > 0) {
    std::memcpy(draw.payload.data(), payload, payloadSize);
  }
  push_command(CommandType::CustomDraw, Command::Data{.customDraw = draw});
  ++g_recorder.drawCallCount;
  return true;
}

void begin_offscreen(uint32_t width, uint32_t height) {
  ZoneScoped;
  AURORA_ASSERT(width != 0 && height != 0, "begin_offscreen requires nonzero dimensions ({}x{})", width, height);
  AURORA_ASSERT(g_recorder.active() && g_recorder.currentRenderPass != UINT32_MAX,
                "begin_offscreen called outside of an active recording frame");

  if (g_recorder.inOffscreen) {
    finish_current_offscreen();
  } else {
    suspend_efb();
  }
  start_offscreen(width, height);
}

void end_offscreen() {
  ZoneScoped;
  finish_current_offscreen();
  restore_efb();
}

bool create_pass(uint32_t width, uint32_t height) {
  if (width == 0 || height == 0) {
    Log.warn("create_pass: invalid size {}x{}", width, height);
    return false;
  }

  gx::fifo::drain();

  if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX) {
    Log.warn("create_pass: called outside an active render pass");
    return false;
  }
  if (g_recorder.inOffscreen) {
    Log.warn("create_pass: an offscreen pass is already active (nesting is unsupported)");
    return false;
  }

  begin_offscreen(width, height);
  return true;
}

bool resolve_pass(const ResolveDesc& desc, ResolvedTargets& out) {
  out = {};
  gx::fifo::drain();

  if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX) {
    Log.warn("resolve_pass: called outside an active render pass");
    return false;
  }

  bool wantDepth = desc.depth;
  if (wantDepth && !tex_copy_conv::snapshot_depth_supported()) {
    Log.warn("resolve_pass: depth snapshots are unsupported on this device");
    wantDepth = false;
  }

  auto& prevPass = current_render_passes()[g_recorder.currentRenderPass];
  const uint32_t width = prevPass.colorAttachments[SceneColorAttachmentIndex].size.width;
  const uint32_t height = prevPass.colorAttachments[SceneColorAttachmentIndex].size.height;
  const bool wantNormal = desc.normal && prevPass.copySourceNormalTexture;
  if (desc.normal && !g_recorder.inOffscreen && !webgpu::g_graphicsConfig.normalBuffer && webgpu::g_hasCoreFeatures &&
      webgpu::g_graphicsConfig.msaaSamples == 1) {
    g_recorder.normalRequested = true;
  }
  // Requesting no snapshots is a plain pass break (or offscreen close, discarding its output).
  if (desc.color || wantDepth || wantNormal) {
    auto& entry = acquire_pass_snapshot(width, height, desc.color, wantDepth, wantNormal);
    if (desc.color) {
      prevPass.snapshotColorDst = entry.color.texture;
      out.colorTexture = entry.color.texture;
      out.color = entry.color.view;
      out.colorFormat = entry.color.format;
    }
    if (wantDepth) {
      prevPass.snapshotDepthDst = entry.depth.view;
      out.depthTexture = entry.depth.texture;
      out.depth = entry.depth.view;
    }
    if (wantNormal) {
      prevPass.snapshotNormalDst = entry.normal.texture;
      out.normalTexture = entry.normal.texture;
      out.normal = entry.normal.view;
    }
  }
  out.width = width;
  out.height = height;

  if (g_recorder.inOffscreen) {
    // Seal the offscreen pass and resume the EFB.
    end_offscreen();
    return true;
  }

  // Seal the current EFB pass and continue on a new one that loads the existing contents.
  // EFB writes persist into the loading continuation, so content keeps the pass alive even
  // without a consumer.
  prevPass.discardable = !prevPass.has_consumer() && !prevPass.has_content();
  enqueue_pass(current_frame_packet(), g_recorder.currentRenderPass);
  resume_efb_pass_loading(prevPass);
  return true;
}

std::vector<webgpu::rtgi::Triangle>* ray_trace_geometry() noexcept {
  if (!(aurora_ray_traced_gi_enabled() || webgpu::scene_fx::needs_geometry()) || !g_recorder.active() || g_recorder.inOffscreen ||
      g_recorder.giScheduled || g_recorder.currentRenderPass == UINT32_MAX) return nullptr;
  if (retain_scene_geometry() && !g_recorder.giCameraSampled) {
    g_recorder.giCameraSampled = true;
    if (const auto provider = s_cameraProvider.load(); provider &&
        !provider(g_recorder.giCamera.view.data(), &g_recorder.giCamera.scene))
      g_recorder.giCamera = {};
  }
  auto& frame = current_frame_packet();
  auto& triangles = frame.renderPasses[g_recorder.currentRenderPass].giTriangles;
  if (triangles.empty() && triangles.capacity() < frame.giTriangleScratch.capacity())
    triangles.swap(frame.giTriangleScratch);
  return &triangles;
}

void note_emissive_light(const webgpu::scene_fx::PointLight& light) noexcept {
  if (!g_recorder.active() || g_recorder.inOffscreen) return;
  // Merge glows that overlap (a shot's core and halo, explosion layers) into one stronger light.
  for (uint32_t i = 0; i < g_recorder.lightCount; ++i) {
    auto& l = g_recorder.lights[i];
    float d2 = 0.f;
    for (unsigned k = 0; k < 3; ++k) d2 += (l.position[k] - light.position[k]) * (l.position[k] - light.position[k]);
    const float reach = 0.3f * std::max(l.radius, light.radius);
    if (d2 < reach * reach) {
      const float total = l.intensity + light.intensity;
      for (unsigned k = 0; k < 3; ++k)
        l.color[k] = (l.color[k] * l.intensity + light.color[k] * light.intensity) / std::max(total, 1e-6f);
      l.intensity = std::min(total, 4.f);
      l.radius = std::max(l.radius, light.radius);
      return;
    }
  }
  if (g_recorder.lightCount < g_recorder.lights.size()) g_recorder.lights[g_recorder.lightCount++] = light;
}

bool note_projection_draw(bool orthographic) noexcept {
  if (!g_recorder.active() || g_recorder.inOffscreen || g_recorder.currentRenderPass == UINT32_MAX) {
    return false;
  }

  auto& frame = current_frame_packet();
  const bool opaqueWorld = !orthographic && gx::g_gxState.depthCompare && gx::g_gxState.depthUpdate &&
                           gx::g_gxState.colorUpdate && gx::g_gxState.blendMode == GX_BM_NONE;
  auto& current = current_render_passes()[g_recorder.currentRenderPass];
  // Seal geometry before the first effect can contribute color without matching depth.
  if (!opaqueWorld && gx::g_gxState.colorUpdate && current.giGeometry && !g_recorder.giScheduled) {
    current.discardable = false;
    enqueue_pass(frame, g_recorder.currentRenderPass);
    resume_efb_pass_loading(current);
  }
  if (opaqueWorld && webgpu::scene_fx::any_enabled() && !g_recorder.giScheduled) observe_scene_light();
  if (opaqueWorld && (aurora_ambient_occlusion_enabled() || aurora_global_illumination_enabled() ||
                      aurora_ray_traced_gi_enabled() || webgpu::scene_fx::any_enabled())) {
    auto& candidate = current_render_passes()[g_recorder.currentRenderPass];
    const auto& proj = gx::g_gxState.proj;
    const auto& vp = gx::g_gxState.renderViewport;
    const auto& size = current_render_passes()[g_recorder.currentRenderPass].colorAttachments[SceneColorAttachmentIndex].size;
    const float depthMin = std::clamp(1.f - vp.zfar, 0.f, 1.f);
    const float depthRange = std::clamp(1.f - vp.znear, 0.f, 1.f) - depthMin;
    const std::array<float, 4> projection{proj.m0[0] * vp.width / std::max(1u, size.width),
                                          proj.m1[1] * vp.height / std::max(1u, size.height),
                                          depthMin + proj.m2[2] * depthRange, proj.m2[3] * depthRange};
    // Projection offsets use GX clip coordinates, while pixels have a top-left origin.
    const std::array<float, 2> screenCenter{
        (2.f * vp.left + vp.width * (1.f - proj.m0[2])) / std::max(1u, size.width) - 1.f,
        (2.f * vp.top + vp.height * (1.f + proj.m1[2])) / std::max(1u, size.height) - 1.f,
    };
    // Only full-frame perspective draws define the pass projection. A later
    // sub-viewport or degenerate draw must not replace it: GI, AO and RTGI
    // reconstruct every pixel with this frustum and divide by its scale terms.
    if (std::abs(projection[0]) > 0.0001f && std::abs(projection[1]) > 0.0001f &&
        projection[3] < 0.f && vp.width > 0.5f * size.width && vp.height > 0.5f * size.height) {
      candidate.giProjection = projection;
      candidate.giScreenCenter = screenCenter;
      g_recorder.sceneFx.viewport = {vp.left, vp.top, vp.left + vp.width, vp.top + vp.height};
      ++candidate.giGeometry;
    }
  }
  const bool wasOrthographic = g_recorder.projectionTracker.known && g_recorder.projectionTracker.orthographic;
  const auto transition = g_recorder.projectionTracker.observe(orthographic);
  if (transition == pixel_perfect::GuiProjectionTransition::BeginThreeD) {
    frame.hudCandidate = nullptr;
    if (wasOrthographic && current_render_passes()[g_recorder.currentRenderPass].suppressDlssJitter) {
      auto& previous = current_render_passes()[g_recorder.currentRenderPass];
      previous.discardable = false;
      enqueue_pass(frame, g_recorder.currentRenderPass);
      resume_efb_pass_loading(previous);
    }
    return false;
  }
  if (transition != pixel_perfect::GuiProjectionTransition::BeginGui) {
    return frame.hudCandidate == &current_render_passes()[g_recorder.currentRenderPass];
  }

  auto& previous = current_render_passes()[g_recorder.currentRenderPass];
  const auto& surface = webgpu::g_graphicsConfig.surfaceConfiguration;
  const auto& size = previous.colorAttachments[SceneColorAttachmentIndex].size;
  float aspect = 0.f;
  const auto output = window::get_present_aspect_ratio(aspect)
      ? webgpu::calculate_present_viewport_for_aspect(surface.width, surface.height, aspect)
      : webgpu::calculate_present_viewport(surface.width, surface.height, size.width, size.height);
  const auto mode = webgpu::upscale::settings().mode;
  const auto& xfb = gx::g_gxState.displayCopyTexture;
  const bool scaled = output.width != static_cast<float>(size.width) ||
                      output.height != static_cast<float>(size.height) || mode != AURORA_UPSCALER_OFF ||
                      (xfb && (xfb->size.width != size.width || xfb->size.height != size.height));
  const bool sceneEffects = aurora_enhanced_bloom_enabled();
  if ((!scaled && !sceneEffects) || output.width <= 0.f || output.height <= 0.f || !previous.copySourceTexture ||
      previous.snapshotColorDst) {
    return false;
  }
  snapshot_current_pass_color(frame.hudBackground, frame.hudDepth);
  frame.hudVelocity = snapshot_velocity(previous);
  previous.discardable = false;
  enqueue_pass(frame, g_recorder.currentRenderPass);
  resume_efb_pass_loading(previous);
  auto& hud = current_render_passes()[g_recorder.currentRenderPass];
  hud.suppressDlssJitter = true;
  frame.hudCandidate = &hud;
  return true;
}

void capture_pixel_perfect_gui_scene(const ClipRect& source, const wgpu::Extent3D& destination,
                                    const std::array<u32, 3>& filter) {
  if (!g_recorder.active() || g_recorder.inOffscreen || g_recorder.currentRenderPass == UINT32_MAX) {
    return;
  }
  auto& frame = current_frame_packet();
  frame.displayHud = {};
  auto& pass = current_render_passes()[g_recorder.currentRenderPass];
  const auto& size = pass.colorAttachments[SceneColorAttachmentIndex].size;
  const bool fullDestination = source.x == 0 && source.y == 0 && source.width > 0 && source.height > 0 &&
      static_cast<uint32_t>(source.width) <= size.width && static_cast<uint32_t>(source.height) <= size.height &&
      !(destination.width > static_cast<uint32_t>(source.width) &&
        destination.height > static_cast<uint32_t>(source.height));
  const bool identityFilter = filter == std::array<u32, 3>{0, 64, 0};
  const bool terminalHud = frame.hudCandidate == &pass && pass.hasDraws;
  const bool independent = terminalHud && std::ranges::all_of(pass.commands, [](const Command& command) {
        return command.type != CommandType::CustomDraw &&
               (command.type != CommandType::Draw || command.data.draw.presentationPipeline);
      });
  if (fullDestination && identityFilter && independent) {
    frame.displayHud = {frame.hudBackground, &pass, frame.hudDepth};
  }
  const auto mode = webgpu::upscale::settings().mode;
  if ((mode == AURORA_UPSCALER_FSR3 || mode == AURORA_UPSCALER_DLSS) && pass.copySourceDepthView &&
      tex_copy_conv::snapshot_depth_supported()) {
    if (!pass.snapshotDepthDst) {
      auto& snapshot = acquire_pass_snapshot(size.width, size.height, false, true, false);
      pass.snapshotDepthDst = snapshot.depth.view;
    }
    frame.displayHud.temporalDepth = pass.snapshotDepthDst;
    frame.displayHud.depthRect = {float(source.x), float(source.y), float(source.width)/destination.width,
                                  float(source.height)/destination.height};
  }
  if (static const bool trace = std::getenv("SIN_HUD_TRACE") != nullptr; trace) {
    const unsigned flags = fullDestination | (identityFilter << 1) | (terminalHud << 2) | (independent << 3);
    static uint32_t reported = 0;
    if (!(reported & (1u << flags))) {
      reported |= 1u << flags;
      Log.info("[hud-present] source {}x{} at {},{} in {}x{}, XFB {}x{}, filter {}/{}/{}, terminal={}, independent={}, split={}",
               source.width, source.height, source.x, source.y, size.width, size.height, destination.width,
               destination.height, filter[0], filter[1], filter[2], terminalHud, independent, frame.displayHud.pass != nullptr);
    }
  }
  if (pass.velocitySource) {
    frame.displayHud.hudVelocity = frame.hudVelocity;
    frame.displayHud.velocity = snapshot_velocity(pass);
    frame.displayHud.depthRect = {float(source.x), float(source.y), float(source.width)/destination.width,
                                  float(source.height)/destination.height};
  }
  frame.hudCandidate = nullptr;
  frame.hudBackground = {};
  frame.hudDepth = {};
}

PixelPerfectGuiPresent pixel_perfect_gui_present() noexcept {
  if (!g_recorder.active()) {
    return {};
  }
  return current_frame_packet().displayHud;
}

ReadbackCapture readback_capture() noexcept {
  if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX) {
    return {};
  }
  const auto& pass = current_render_passes()[g_recorder.currentRenderPass];
  const auto& size = pass.colorAttachments[SceneColorAttachmentIndex].size;
  return {
      .active = true,
      .offscreen = g_recorder.inOffscreen,
      .width = size.width,
      .height = size.height,
  };
}

bool push_readback_op(std::shared_ptr<readback::Job> job, bool efbSource) {
  if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX || !job) {
    return false;
  }
  auto& frame = current_frame_packet();
  if (efbSource) {
    if (g_recorder.inOffscreen) {
      return false;
    }
    auto& pass = current_render_passes()[g_recorder.currentRenderPass];
    job->depthView = pass.copySourceDepthView;
    job->colorView = pass.copySourceView;
    if (pass.has_content()) {
      pass.discardable = !pass.has_consumer() && !pass.has_content();
      enqueue_pass(frame, g_recorder.currentRenderPass);
      resume_efb_pass_loading(pass);
    }
  }
  const auto taskIndex = static_cast<uint32_t>(frame.readbackTasks.size());
  frame.readbackTasks.emplace_back(ReadbackTask{.job = std::move(job)});
  const auto opIndex = static_cast<uint32_t>(frame.ops.size());
  frame.ops.emplace_back(capture_frame_op(frame, FrameOpType::Readback, taskIndex));
  enqueue_op(frame, opIndex);
  return true;
}

bool push_encoder_task(EncoderTaskId type, const void* payload, size_t payloadSize) {
	gx::fifo::drain();
	return push_encoder_task_from_fifo(type, payload, payloadSize);
}

bool queue_draw_sync(uint16_t token, void (*callback)(uint16_t)) {
	if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX || g_recorder.inOffscreen) {
		return false;
	}

	const auto& pass = current_render_passes()[g_recorder.currentRenderPass];
	return color_peek::queue(pass.copySourceTexture, pass.copySourceDepthView, pass.msaaSamples, token, callback);
}

bool push_encoder_task_from_fifo(EncoderTaskId type, const void* payload, size_t payloadSize) {
  if (type == InvalidEncoderTask) {
    Log.warn("push_encoder_task: invalid encoder task type");
    return false;
  }
  if (payloadSize > InlineDrawPayloadSize) {
    Log.warn("push_encoder_task: payload size {} exceeds inline payload size {}", payloadSize, InlineDrawPayloadSize);
    return false;
  }
  if (payloadSize > 0 && payload == nullptr) {
    Log.warn("push_encoder_task: non-zero payload size with null payload");
    return false;
  }
  if (!find_runtime_encoder_task_type(type)) {
    Log.warn("push_encoder_task: unregistered encoder task type {:#x}", type);
    return false;
  }

  if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX) {
    Log.warn("push_encoder_task: called outside an active render pass");
    return false;
  }
  if (g_recorder.inOffscreen) {
    Log.warn("push_encoder_task: unsupported while an offscreen pass is active");
    return false;
  }

  // Seal the current EFB pass, record the task between it and a continuation
  // pass that loads the existing contents. EFB writes persist into the continuation, so
  // content keeps the sealed pass alive even without a consumer.
  auto& frame = current_frame_packet();
  auto& prevPass = current_render_passes()[g_recorder.currentRenderPass];
  prevPass.discardable = !prevPass.has_consumer() && !prevPass.has_content();
  enqueue_pass(frame, g_recorder.currentRenderPass);

  const auto taskIndex = static_cast<uint32_t>(frame.encoderTasks.size());
  auto& task = frame.encoderTasks.emplace_back(EncoderTask{.type = type});
  task.payloadSize = static_cast<uint32_t>(payloadSize);
  if (payloadSize > 0) {
    std::memcpy(task.payload.data(), payload, payloadSize);
  }
  const auto opIndex = static_cast<uint32_t>(frame.ops.size());
  frame.ops.emplace_back(capture_frame_op(frame, FrameOpType::EncoderTask, taskIndex));
  enqueue_op(frame, opIndex);

  resume_efb_pass_loading(prevPass);
  return true;
}

template <>
void push_draw_command(gx::DrawData data) {
  auto command = make_draw_command<gx::render>(data);
  command.presentationPipeline = data.presentationPipeline;
  push_draw_command(command);
}

#ifdef AURORA_ENABLE_RMLUI
template <>
void push_draw_command(rmlui::DrawData data) {
  push_draw_command(make_draw_command<rmlui::render>(data));
}
#endif

template <>
PipelineRef pipeline_ref(const gx::PipelineConfig& config) {
  return find_pipeline(config, get_render_target_layout(), gx::g_gxState.drawsBlocking);
}

#ifdef AURORA_ENABLE_RMLUI
template <>
PipelineRef pipeline_ref(const rmlui::PipelineConfig& config) {
  return find_pipeline(config);
}
#endif

void finish() {
  ZoneScoped;
  if (!g_recorder.active()) {
    return;
  }
  AURORA_ASSERT(!g_recorder.inOffscreen, "finish called while offscreen rendering is active");
  if (g_recorder.currentRenderPass != UINT32_MAX) {
    auto& frame = current_frame_packet();
    frame.uniforms.append_zeroes(gx::MaxUniformSize);
    frame.renderPasses[g_recorder.currentRenderPass].captureDepthSnapshot = true;
    enqueue_pass(frame, g_recorder.currentRenderPass);
    g_recorder.currentRenderPass = UINT32_MAX;
  }
}

Range push_verts(const uint8_t* data, size_t length, size_t alignment) {
  ZoneScoped;
  if (!check_recording("push_verts")) {
    return {};
  }
  return push(current_frame_packet().verts, data, length, alignment);
}

Range push_indices(const uint8_t* data, size_t length, size_t alignment) {
  ZoneScoped;
  if (!check_recording("push_indices")) {
    return {};
  }
  return push(current_frame_packet().indices, data, length, alignment);
}

Range push_uniform(const uint8_t* data, size_t length) {
  ZoneScoped;
  if (!check_recording("push_uniform")) {
    return {};
  }
  return push(current_frame_packet().uniforms, data, length, resources().limits.minUniformBufferOffsetAlignment);
}

std::pair<std::span<uint8_t>, Range> map_uniform(size_t length) {
  if (!check_recording("map_uniform")) {
    return {};
  }
  auto& uniforms = current_frame_packet().uniforms;
  const auto range = map(uniforms, length, resources().limits.minUniformBufferOffsetAlignment);
  return {std::span{uniforms.data() + range.offset, range.size}, range};
}

bool uniform_space_available(size_t length, size_t count, size_t reserve) noexcept {
  if (!g_recorder.active()) {
    return false;
  }
  const auto& uniforms = current_frame_packet().uniforms;
  if (uniforms.owned()) {
    return true;
  }
  const size_t alignment = resources().limits.minUniformBufferOffsetAlignment;
  const size_t needed = count * AURORA_ALIGN(length, alignment) + alignment + reserve;
  return uniforms.size() + needed <= uniforms.capacity();
}

const uint8_t* uniform_data(const Range& range) noexcept {
  return current_frame_packet().uniforms.data() + range.offset;
}

const uint8_t* vertex_data(const Range& range) noexcept { return current_frame_packet().verts.data() + range.offset; }

Range reserve_scene_storage(size_t length, uint32_t appendAt) {
  if (!g_recorder.active()) return {};
  auto& storage = current_frame_packet().storage;
  if (!storage.owned() && storage.size() + length + 256 > storage.capacity()) return {};
  if (appendAt != UINT32_MAX && appendAt != storage.size()) return {};
  const size_t aligned = appendAt == UINT32_MAX ? AURORA_ALIGN(storage.size(), 256) : appendAt;
  storage.append_zeroes(aligned-storage.size());
  storage.append_uninitialized(length);
  return {static_cast<uint32_t>(aligned), static_cast<uint32_t>(length)};
}
uint8_t* scene_storage_data(Range range) {
  return current_frame_packet().storage.data() + range.offset;
}

Range push_storage(const uint8_t* data, size_t length) {
  ZoneScoped;
  if (!check_recording("push_storage")) {
    return {};
  }
  return push(current_frame_packet().storage, data, length, resources().limits.minStorageBufferOffsetAlignment);
}

Range push_texture_data(const uint8_t* data, u32 bytesPerRow, u32 rowsPerImage) {
  // For CopyBufferToTexture, we need an alignment of 256 per row (see Dawn kTextureBytesPerRowAlignment)
  const auto copyBytesPerRow = AURORA_ALIGN(bytesPerRow, 256);
  const auto range = map(current_frame_packet().textureUpload, copyBytesPerRow * rowsPerImage, 0);
  u8* dst = current_frame_packet().textureUpload.data() + range.offset;
  for (u32 i = 0; i < rowsPerImage; ++i) {
    memcpy(dst, data, bytesPerRow);
    data += bytesPerRow;
    dst += copyBytesPerRow;
  }
  return range;
}

uint32_t align_uniform(uint32_t value) {
  return AURORA_ALIGN(value, detail::resources().limits.minUniformBufferOffsetAlignment);
}

void insert_debug_marker(std::string label) {
#if defined(AURORA_GFX_DEBUG_GROUPS)
  auto& markers = current_frame_packet().debugMarkers;
  const auto idx = markers.size();
  markers.emplace_back(std::move(label));
  push_command(CommandType::DebugMarker, {.debugMarkerIndex = idx});
#endif
}

void push_debug_group(std::string label) {
#if defined(AURORA_GFX_DEBUG_GROUPS)
  g_recorder.debugGroupStack.push_back(std::move(label));
#endif
}
} // namespace aurora::gfx

void push_debug_group(const char* label) {
#ifdef AURORA_GFX_DEBUG_GROUPS
  aurora::gfx::g_recorder.debugGroupStack.emplace_back(label);
#endif
}
void pop_debug_group() {
#ifdef AURORA_GFX_DEBUG_GROUPS
  if (aurora::gfx::g_recorder.debugGroupStack.empty()) {
    aurora::gfx::Log.error("Debug group stack underflowed!");
    return;
  }

  aurora::gfx::g_recorder.debugGroupStack.pop_back();
#endif
}
