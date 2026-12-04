#include <array>
#include <cmath>
#include "resources.hpp"
#include "recording.hpp"

#include "../internal.hpp"
#include "../webgpu/gpu.hpp"
#include "aurora/aurora.h"
#include "texture.hpp"
#include "texture_convert.hpp"
#include "../gx/gx_fmt.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <utility>

#include <fmt/format.h>
#include <tracy/Tracy.hpp>
#include <webgpu/webgpu_cpp.h>

namespace aurora::gfx {
using webgpu::g_device;
using webgpu::g_queue;

namespace {
constexpr Module Log{"aurora::gfx"};

wgpu::Extent3D physical_size(wgpu::Extent3D size, TextureFormatInfo info) {
  const uint32_t width = ((size.width + info.blockWidth - 1) / info.blockWidth) * info.blockWidth;
  const uint32_t height = ((size.height + info.blockHeight - 1) / info.blockHeight) * info.blockHeight;
  return {.width = width, .height = height, .depthOrArrayLayers = size.depthOrArrayLayers};
}

bool setup_swizzle(wgpu::TextureComponentSwizzleDescriptor& swizzle, u32 format) noexcept {
  if (!webgpu::g_textureComponentSwizzleSupported) {
    return false;
  }

  switch (format) {
  case GX_TF_R8_PC:
    swizzle.swizzle.r = wgpu::ComponentSwizzle::R;
    swizzle.swizzle.g = wgpu::ComponentSwizzle::R;
    swizzle.swizzle.b = wgpu::ComponentSwizzle::R;
    swizzle.swizzle.a = wgpu::ComponentSwizzle::R;
    return true;
  case GX_TF_RG8_PC:
    swizzle.swizzle.r = wgpu::ComponentSwizzle::R;
    swizzle.swizzle.g = wgpu::ComponentSwizzle::R;
    swizzle.swizzle.b = wgpu::ComponentSwizzle::R;
    swizzle.swizzle.a = wgpu::ComponentSwizzle::G;
    return true;
  default:
    return false;
  }
}

wgpu::AddressMode wgpu_address_mode(GXTexWrapMode mode) {
  switch (mode) {
    DEFAULT_FATAL("invalid wrap mode {}", underlying(mode));
  case GX_CLAMP:
    return wgpu::AddressMode::ClampToEdge;
  case GX_REPEAT:
    return wgpu::AddressMode::Repeat;
  case GX_MIRROR:
    return wgpu::AddressMode::MirrorRepeat;
  }
}

std::pair<wgpu::FilterMode, wgpu::MipmapFilterMode> wgpu_filter_mode(GXTexFilter filter) {
  switch (filter) {
    DEFAULT_FATAL("invalid filter mode {}", static_cast<int>(filter));
  case GX_NEAR:
    return {wgpu::FilterMode::Nearest, wgpu::MipmapFilterMode::Undefined};
  case GX_LINEAR:
    return {wgpu::FilterMode::Linear, wgpu::MipmapFilterMode::Undefined};
  case GX_NEAR_MIP_NEAR:
    return {wgpu::FilterMode::Nearest, wgpu::MipmapFilterMode::Nearest};
  case GX_LIN_MIP_NEAR:
    return {wgpu::FilterMode::Linear, wgpu::MipmapFilterMode::Nearest};
  case GX_NEAR_MIP_LIN:
    return {wgpu::FilterMode::Nearest, wgpu::MipmapFilterMode::Linear};
  case GX_LIN_MIP_LIN:
    return {wgpu::FilterMode::Linear, wgpu::MipmapFilterMode::Linear};
  }
}

u16 wgpu_aniso(GXAnisotropy aniso) {
  switch (aniso) {
    DEFAULT_FATAL("invalid aniso {}", static_cast<int>(aniso));
  case GX_ANISO_1:
  case GX_MAX_ANISOTROPY:
    return 1;
  case GX_ANISO_2:
    return std::max<u16>(webgpu::g_graphicsConfig.textureAnisotropy / 2, 1);
  case GX_ANISO_4:
    return std::max<u16>(webgpu::g_graphicsConfig.textureAnisotropy, 1);
  }
}
} // namespace

// Samples at most ~4096 texels (or 4x4 blocks) of mip 0.
static void update_average_color(TextureRef& ref, ArrayRef<uint8_t> data) noexcept {
  const uint32_t w = ref.size.width, h = ref.size.height;
  double r = 0, g = 0, b = 0, a = 0, weight = 0;
  size_t count = 0;
  const auto add = [&](double cr, double cg, double cb, double ca) {
    r += cr * ca; g += cg * ca; b += cb * ca; a += ca; weight += ca; ++count;
  };
  const auto rgb565 = [](uint16_t c, double out[3]) {
    out[0] = ((c >> 11) & 31) / 31.0; out[1] = ((c >> 5) & 63) / 63.0; out[2] = (c & 31) / 31.0;
  };
  switch (ref.format) {
  case wgpu::TextureFormat::RGBA8Unorm:
  case wgpu::TextureFormat::R8Unorm:
  case wgpu::TextureFormat::RG8Unorm: {
    const uint32_t bpp = ref.format == wgpu::TextureFormat::RGBA8Unorm ? 4 : ref.format == wgpu::TextureFormat::RG8Unorm ? 2 : 1;
    if (data.size() < size_t(w) * h * bpp) return;
    const uint32_t step = std::max(1u, uint32_t(std::sqrt(double(w) * h / 4096.0)));
    for (uint32_t y = 0; y < h; y += step)
      for (uint32_t x = 0; x < w; x += step) {
        const uint8_t* p = data.data() + (size_t(y) * w + x) * bpp;
        if (bpp == 4) add(p[0] / 255.0, p[1] / 255.0, p[2] / 255.0, p[3] / 255.0);
        else if (bpp == 2) add(p[0] / 255.0, p[0] / 255.0, p[0] / 255.0, p[1] / 255.0);
        else add(p[0] / 255.0, p[0] / 255.0, p[0] / 255.0, 1.0);
      }
    break;
  }
  case wgpu::TextureFormat::BC1RGBAUnorm:
  case wgpu::TextureFormat::BC3RGBAUnorm: {
    const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
    const uint32_t blockSize = ref.format == wgpu::TextureFormat::BC1RGBAUnorm ? 8 : 16;
    if (data.size() < size_t(bw) * bh * blockSize) return;
    const uint32_t step = std::max(1u, uint32_t(std::sqrt(double(bw) * bh / 4096.0)));
    for (uint32_t y = 0; y < bh; y += step)
      for (uint32_t x = 0; x < bw; x += step) {
        const uint8_t* p = data.data() + (size_t(y) * bw + x) * blockSize;
        double alpha = 1.0;
        if (blockSize == 16) { alpha = (p[0] + p[1]) / 510.0; p += 8; }
        const uint16_t c0 = uint16_t(p[0] | (p[1] << 8)), c1 = uint16_t(p[2] | (p[3] << 8));
        double e0[3], e1[3];
        rgb565(c0, e0);
        rgb565(c1, e1);
        add(0.5 * (e0[0] + e1[0]), 0.5 * (e0[1] + e1[1]), 0.5 * (e0[2] + e1[2]), alpha);
      }
    break;
  }
  default:
    return;
  }
  if (count == 0) return;
  const double norm = weight > 1e-6 ? 1.0 / weight : 0.0;
  ref.averageColor = {float(r * norm), float(g * norm), float(b * norm), float(a / double(count))};
  ref.hasAverageColor = true;
}

TextureHandle new_static_texture_2d(uint32_t width, uint32_t height, uint32_t mips, u32 format, ArrayRef<uint8_t> data,
                                    bool tlut, const char* label) noexcept {
  ZoneScoped;

  auto handle = new_dynamic_texture_2d(width, height, mips, format, label);
  auto& ref = *handle;

  ConvertedTexture converted;
  if (ref.gxFormat != InvalidTextureFormat) {
    if (tlut) {
      CHECK(ref.size.height == 1, "new_static_texture_2d[{}]: expected tlut height 1, got {}", label, ref.size.height);
      CHECK(ref.mipCount == 1, "new_static_texture_2d[{}]: expected tlut mipCount 1, got {}", label, ref.mipCount);
      converted = convert_tlut(ref.gxFormat, ref.size.width, data);
    } else {
      converted = convert_texture(ref.gxFormat, ref.size.width, ref.size.height, ref.mipCount, data);
    }
    if (!converted.data.empty()) {
      data = converted.data;
      ref.hasArbitraryMips = converted.hasArbitraryMips;
    }
  }
  if (!tlut) update_average_color(ref, data);

  uint32_t offset = 0;
  for (uint32_t mip = 0; mip < mips; ++mip) {
    const wgpu::Extent3D mipSize{
        .width = std::max(ref.size.width >> mip, 1u),
        .height = std::max(ref.size.height >> mip, 1u),
        .depthOrArrayLayers = ref.size.depthOrArrayLayers,
    };
    const auto info = format_info(ref.format);
    const auto physicalSize = physical_size(mipSize, info);
    const uint32_t widthBlocks = physicalSize.width / info.blockWidth;
    const uint32_t heightBlocks = physicalSize.height / info.blockHeight;
    const uint32_t bytesPerRow = widthBlocks * info.blockSize;
    const uint32_t dataSize = bytesPerRow * heightBlocks * mipSize.depthOrArrayLayers;
    CHECK(offset + dataSize <= data.size(), "new_static_texture_2d[{}]: expected at least {} bytes, got {}", label,
          offset + dataSize, data.size());
    const wgpu::TexelCopyTextureInfo dstView{
        .texture = ref.texture,
        .mipLevel = mip,
    };
    if constexpr (UseTextureBuffer) {
      queue_texture_upload_data(data.data() + offset, bytesPerRow, heightBlocks, std::move(dstView), physicalSize);
    } else {
      const wgpu::TexelCopyBufferLayout dataLayout{
          .bytesPerRow = bytesPerRow,
          .rowsPerImage = heightBlocks,
      };
      g_queue.WriteTexture(&dstView, data.data() + offset, dataSize, &dataLayout, &physicalSize);
    }
    offset += dataSize;
  }
  if (data.size() != UINT32_MAX && offset < data.size()) {
    Log.warn("new_static_texture_2d[{}]: texture used {} bytes, but given {} bytes", label, offset, data.size());
  }
  return handle;
}

TextureHandle new_dynamic_texture_2d(uint32_t width, uint32_t height, uint32_t mips, u32 gxFormat,
                                     const char* label) noexcept {
  ZoneScopedS(3);
  const auto wgpuFormat = to_wgpu(gxFormat);
  const wgpu::Extent3D size{
      .width = width,
      .height = height,
      .depthOrArrayLayers = 1,
  };
  const wgpu::TextureDescriptor textureDescriptor{
      .label = label,
      .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::CopySrc,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = wgpuFormat,
      .mipLevelCount = mips,
      .sampleCount = 1,
  };
  auto texture = g_device.CreateTexture(&textureDescriptor);
  const auto viewLabel = fmt::format("{} view", label);
  wgpu::TextureViewDescriptor textureViewDescriptor{
      .label = viewLabel.c_str(),
      .format = wgpuFormat,
      .dimension = wgpu::TextureViewDimension::e2D,
      .mipLevelCount = mips,
  };
  wgpu::TextureComponentSwizzleDescriptor swizzle;
  if (setup_swizzle(swizzle, gxFormat)) {
    textureViewDescriptor.nextInChain = &swizzle;
  }
  auto textureView = texture.CreateView(&textureViewDescriptor);
  return std::make_shared<TextureRef>(std::move(texture), std::move(textureView), wgpu::TextureView{}, size, wgpuFormat,
                                      mips, gxFormat);
}

TextureHandle new_render_texture(uint32_t width, uint32_t height, u32 gxFormat, const char* label) noexcept {
  ZoneScoped;

  const auto wgpuFormat = webgpu::g_graphicsConfig.surfaceConfiguration.format;
  const wgpu::Extent3D size{
      .width = width,
      .height = height,
      .depthOrArrayLayers = 1,
  };
  const wgpu::TextureDescriptor textureDescriptor{
      .label = label,
      .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::RenderAttachment,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = wgpuFormat,
      .mipLevelCount = 1,
      .sampleCount = 1,
  };
  auto texture = g_device.CreateTexture(&textureDescriptor);

  // Create texture view for color attachments
  const auto viewLabel = fmt::format("{} view", label);
  wgpu::TextureViewDescriptor textureViewDescriptor{
      .label = viewLabel.c_str(),
      .format = wgpuFormat,
      .dimension = wgpu::TextureViewDimension::e2D,
  };
  auto attachmentTextureView = texture.CreateView(&textureViewDescriptor);
  wgpu::TextureView sampleTextureView = attachmentTextureView;
  return std::make_shared<TextureRef>(std::move(texture), std::move(sampleTextureView),
                                      std::move(attachmentTextureView), size, wgpuFormat, 1, gxFormat);
}

TextureHandle new_conv_texture(uint32_t width, uint32_t height, u32 gxFormat, const char* label) noexcept {
  ZoneScoped;

  const auto wgpuFormat = to_wgpu(gxFormat);
  const wgpu::Extent3D size{
      .width = width,
      .height = height,
      .depthOrArrayLayers = 1,
  };
  const wgpu::TextureDescriptor textureDescriptor{
      .label = label,
      .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::CopyDst,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = wgpuFormat,
      .mipLevelCount = 1,
      .sampleCount = 1,
  };
  auto texture = g_device.CreateTexture(&textureDescriptor);

  // Create texture view for color attachments
  const auto viewLabel = fmt::format("{} view", label);
  wgpu::TextureViewDescriptor textureViewDescriptor{
      .label = viewLabel.c_str(),
      .format = wgpuFormat,
      .dimension = wgpu::TextureViewDimension::e2D,
  };
  auto attachmentTextureView = texture.CreateView(&textureViewDescriptor);
  wgpu::TextureView sampleTextureView = attachmentTextureView;
  return std::make_shared<TextureRef>(std::move(texture), std::move(sampleTextureView),
                                      std::move(attachmentTextureView), size, wgpuFormat, 1, gxFormat);
}

void write_texture(TextureRef& ref, ArrayRef<uint8_t> data) noexcept {
  ZoneScoped;

  ConvertedTexture converted;
  if (ref.gxFormat != InvalidTextureFormat) {
    converted = convert_texture(ref.gxFormat, ref.size.width, ref.size.height, ref.mipCount, data);
    ref.hasArbitraryMips = converted.hasArbitraryMips;
    if (!converted.data.empty()) {
      data = converted.data;
    }
  }
  update_average_color(ref, data);

  uint32_t offset = 0;
  for (uint32_t mip = 0; mip < ref.mipCount; ++mip) {
    const wgpu::Extent3D mipSize{
        .width = std::max(ref.size.width >> mip, 1u),
        .height = std::max(ref.size.height >> mip, 1u),
        .depthOrArrayLayers = ref.size.depthOrArrayLayers,
    };
    const auto info = format_info(ref.format);
    const auto physicalSize = physical_size(mipSize, info);
    const uint32_t widthBlocks = physicalSize.width / info.blockWidth;
    const uint32_t heightBlocks = physicalSize.height / info.blockHeight;
    const uint32_t bytesPerRow = widthBlocks * info.blockSize;
    const uint32_t dataSize = bytesPerRow * heightBlocks * mipSize.depthOrArrayLayers;
    CHECK(offset + dataSize <= data.size(), "write_texture: expected at least {} bytes, got {}", offset + dataSize,
          data.size());
    const wgpu::TexelCopyTextureInfo dstView{
        .texture = ref.texture,
        .mipLevel = mip,
    };
    if constexpr (UseTextureBuffer) {
      queue_texture_upload_data(data.data() + offset, bytesPerRow, heightBlocks, std::move(dstView), physicalSize);
    } else {
      const wgpu::TexelCopyBufferLayout dataLayout{
          .bytesPerRow = bytesPerRow,
          .rowsPerImage = heightBlocks,
      };
      g_queue.WriteTexture(&dstView, data.data() + offset, dataSize, &dataLayout, &physicalSize);
    }
    offset += dataSize;
  }
  if (data.size() != UINT32_MAX && offset < data.size()) {
    Log.warn("write_texture: texture used {} bytes, but given {} bytes", offset, data.size());
  }
}

bool write_texture_chunk(TextureRef& ref, ArrayRef<uint8_t> data, ChunkedUploadCursor& cursor,
                         uint64_t& byteBudget) noexcept {
  ZoneScoped;
  if (!cursor.started) {
    update_average_color(ref, data);
    cursor.started = true;
  }
  const auto info = format_info(ref.format);
  uint64_t written = 0;
  while (cursor.mip < ref.mipCount) {
    const wgpu::Extent3D mipSize{
        .width = std::max(ref.size.width >> cursor.mip, 1u),
        .height = std::max(ref.size.height >> cursor.mip, 1u),
        .depthOrArrayLayers = 1,
    };
    const auto physicalSize = physical_size(mipSize, info);
    const uint32_t widthBlocks = physicalSize.width / info.blockWidth;
    const uint32_t heightBlocks = physicalSize.height / info.blockHeight;
    const uint32_t bytesPerRow = widthBlocks * info.blockSize;
    const uint64_t mipBytes = uint64_t(bytesPerRow) * heightBlocks;
    CHECK(cursor.offset + mipBytes <= data.size(), "write_texture_chunk: expected at least {} bytes, got {}",
          cursor.offset + mipBytes, data.size());
    if (written != 0 && written >= byteBudget) {
      byteBudget = 0;
      return false;
    }
    const uint64_t remainingBudget = written >= byteBudget ? 0 : byteBudget - written;
    uint32_t rows = std::max<uint32_t>(1u, static_cast<uint32_t>(remainingBudget / AURORA_ALIGN(bytesPerRow, 256)));
    rows = std::min(rows, heightBlocks - cursor.row);
    const wgpu::TexelCopyTextureInfo dstView{
        .texture = ref.texture,
        .mipLevel = cursor.mip,
        .origin = {0, cursor.row * info.blockHeight, 0},
    };
    const wgpu::Extent3D copySize{physicalSize.width, rows * info.blockHeight, 1};
    const uint8_t* src = data.data() + cursor.offset + uint64_t(cursor.row) * bytesPerRow;
    if constexpr (UseTextureBuffer) {
      queue_texture_upload_data(src, bytesPerRow, rows, dstView, copySize);
    } else {
      const wgpu::TexelCopyBufferLayout dataLayout{.bytesPerRow = bytesPerRow, .rowsPerImage = rows};
      g_queue.WriteTexture(&dstView, src, uint64_t(bytesPerRow) * rows, &dataLayout, &copySize);
    }
    written += uint64_t(bytesPerRow) * rows;
    cursor.row += rows;
    if (cursor.row >= heightBlocks) {
      cursor.offset += mipBytes;
      cursor.row = 0;
      ++cursor.mip;
    }
  }
  byteBudget = written >= byteBudget ? 0 : byteBudget - written;
  return true;
}

wgpu::SamplerDescriptor TextureBind::get_descriptor() const noexcept {
  auto [minFilter, mipFilter] = wgpu_filter_mode(texObj.min_filter());
  auto [magFilter, _] = wgpu_filter_mode(texObj.mag_filter());
  const bool mipsEnabled = mipFilter != wgpu::MipmapFilterMode::Undefined;
  float minLod = texObj.min_lod();
  float maxLod = texObj.max_lod();
  u16 maxAnisotropy = wgpu_aniso(texObj.max_aniso());
  bool replacementMips = false;
  if (ref && ref->isReplacement) {
    minLod = 0.f;
    maxLod = 1000.f;
    if (ref->mipCount > 1) {
      // A replacement is several times the authored size, so it is minified where the original was not.
      // The game's own filter (often no mipmapping, nearest mip, no anisotropy) then aliases fine detail
      // into moire grids and lines on grazing surfaces: always filter its chain trilinearly, with the
      // user's anisotropy unless the art asks for point magnification.
      replacementMips = true;
      minFilter = wgpu::FilterMode::Linear;
      mipFilter = wgpu::MipmapFilterMode::Linear;
      if (magFilter == wgpu::FilterMode::Linear)
        maxAnisotropy = std::max<u16>({maxAnisotropy, webgpu::g_graphicsConfig.textureAnisotropy, u16(1)});
    } else if (!mipsEnabled) {
      mipFilter = wgpu::MipmapFilterMode::Nearest;
    }
  } else if (mipFilter == wgpu::MipmapFilterMode::Undefined) {
    minLod = 0.f;
    maxLod = 0.f;
  }
  // The game asks for no anisotropy on most mipmapped world textures (GX_ANISO_1), which leaves them
  // trilinear only and soft at a distance: apply the user's setting to every smoothly filtered mip chain.
  if (mipsEnabled && magFilter == wgpu::FilterMode::Linear && minFilter == wgpu::FilterMode::Linear)
    maxAnisotropy = std::max<u16>({maxAnisotropy, webgpu::g_graphicsConfig.textureAnisotropy, u16(1)});
  if ((ref && ref->hasArbitraryMips) || (!mipsEnabled && !replacementMips)) {
    maxAnisotropy = 1;
  } else if (maxAnisotropy > 1) {
    magFilter = wgpu::FilterMode::Linear;
    minFilter = wgpu::FilterMode::Linear;
    mipFilter = wgpu::MipmapFilterMode::Linear;
  }
  return {
      .label = "Generated Filtering Sampler",
      .addressModeU = wgpu_address_mode(texObj.wrap_s()),
      .addressModeV = wgpu_address_mode(texObj.wrap_t()),
      .addressModeW = wgpu::AddressMode::Repeat,
      .magFilter = magFilter,
      .minFilter = minFilter,
      .mipmapFilter = mipFilter,
      .lodMinClamp = minLod,
      .lodMaxClamp = maxLod,
      .maxAnisotropy = maxAnisotropy,
  };
}
} // namespace aurora::gfx
