#include <aurora/gfx.h>
#include "command_processor.hpp"

#include "../gfx/recording.hpp"
#include "../internal.hpp"
#include "dolphin/gd/GDGeometry.h"
#include "dolphin/gx/GXAurora.h"
#include "frame_interpolation.hpp"
#include "native_scene.hpp"
#include "gx.hpp"
#include "pipeline.hpp"
#include "../gfx/frame_packet.hpp"
#include "readback.hpp"
#include "regs.hpp"
#include "shader_info.hpp"
#include "texture.hpp"

#include <tracy/Tracy.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace aurora::gx::fifo {
namespace {
constexpr Module Log{"aurora::gx::fifo"};

u32 prepare_idx_buffer(ByteBuffer& buf, GXPrimitive prim, u16 vtxStart, u16 vtxCount) noexcept {
	if (prim == GX_LINES || prim == GX_LINESTRIP || prim == GX_POINTS) {
		constexpr std::array<u16, 6> indices{0, 1, 3, 3, 2, 0};
		buf.append(indices);
		return indices.size();
	}

	struct Pattern {
		std::vector<u16> indices;
		u32 vertices = 0;
	};
	static std::array<Pattern, 4> patterns;
	size_t slot;
	u32 count;
	if (prim == GX_QUADS) {
		slot = 0;
		count = (u32(vtxCount) / 4) * 6 + (vtxCount % 4 == 3 ? 3 : 0);
	} else if (prim == GX_TRIANGLES) {
		slot = 1;
		count = vtxCount - vtxCount % 3;
	} else if (prim == GX_TRIANGLEFAN) {
		slot = 2;
		count = vtxCount;
		if (vtxCount > 3) {
			count = (u32(vtxCount) - 2) * 3;
		}
	} else if (prim == GX_TRIANGLESTRIP) {
		slot = 3;
		count = vtxCount;
		if (vtxCount > 3) {
			count = (u32(vtxCount) - 2) * 3;
		}
	} else {
		FATAL("unsupported primitive type {}", static_cast<u32>(prim));
	}

	if (count == 0) {
		return 0;
	}

	auto& pattern = patterns[slot];
	if (pattern.vertices < vtxCount) {
		pattern.indices.reserve(count);
		for (u32 v = pattern.vertices; v < vtxCount; ++v) {
			if (prim == GX_QUADS) {
				pattern.indices.insert(pattern.indices.end(), {u16(v), u16(v + 1), u16(v + 2),
					u16(v + 2), u16(v + 3), u16(v)});
				v += 3;
				pattern.vertices = v + 1;
			} else if (prim == GX_TRIANGLES || v < 3) {
				pattern.indices.push_back(static_cast<u16>(v));
			} else if (prim == GX_TRIANGLEFAN) {
				pattern.indices.insert(pattern.indices.end(), {0, u16(v - 1), u16(v)});
			} else if ((v & 1) == 0) {
				pattern.indices.insert(pattern.indices.end(), {u16(v - 2), u16(v - 1), u16(v)});
			} else {
				pattern.indices.insert(pattern.indices.end(), {u16(v - 1), u16(v - 2), u16(v)});
			}
		}
		pattern.vertices = std::max(pattern.vertices, u32(vtxCount));
	}

	const size_t offset = buf.size();
	buf.append(pattern.indices.data(), count * sizeof(u16));
	if (vtxStart != 0) {
		auto* indices = reinterpret_cast<u16*>(buf.data() + offset);
		for (u32 i = 0; i < count; ++i) {
			indices[i] = static_cast<u16>(indices[i] + vtxStart);
		}
	}
	return count;
}

// GX FIFO opcodes - use CP_ prefix to avoid clashing with GXCommandList.h macros
constexpr u8 CP_CMD_NOP = GX_NOP;
constexpr u8 CP_CMD_LOAD_CP_REG = GX_LOAD_CP_REG;
constexpr u8 CP_CMD_LOAD_XF_REG = GX_LOAD_XF_REG;
constexpr u8 CP_CMD_LOAD_INDX_A = GX_LOAD_INDX_A;
constexpr u8 CP_CMD_LOAD_INDX_B = GX_LOAD_INDX_B;
constexpr u8 CP_CMD_LOAD_INDX_C = GX_LOAD_INDX_C;
constexpr u8 CP_CMD_LOAD_INDX_D = GX_LOAD_INDX_D;
constexpr u8 CP_CMD_CALL_DL = GX_CMD_CALL_DL;
constexpr u8 CP_CMD_INVAL_VTX = GX_CMD_INVL_VC;
constexpr u8 CP_CMD_LOAD_BP_REG = GX_LOAD_BP_REG & GX_OPCODE_MASK;

// Primitive type mask
constexpr u8 CP_OPCODE_MASK = GX_OPCODE_MASK;
constexpr u8 CP_VAT_MASK = GX_VAT_MASK;

struct FogRangeLutKey {
  std::array<u16, 10> rangeK;
  f32 rangeCenter;
  f32 renderWidth;
  u32 targetWidth;

  bool operator==(const FogRangeLutKey&) const = default;
};

struct FogRangeLutEntry {
  FogRangeLutKey key;
  std::vector<f32> factors;
};

constexpr size_t MaxFogRangeLuts = 32;
std::vector<FogRangeLutEntry> sFogRangeLuts;

struct DrawCache {
  uint64_t targetLayoutKey = 0;
  PipelineConfig config{};
  ShaderInfo shaderInfo{};
  gfx::PipelineRef pipelineRef{};
  gfx::PipelineRef presentationPipeline{};
  GXBindGroups bindGroups{};
  uint64_t bindGeneration = 0;
  GXVtxFmt fmt = GX_MAX_VTXFMT;
  u8 lineMode = 0;
  bool hasPipeline = false;
  gfx::Range uniformRange{};
  gfx::Range fogRange{};
  FogRangeLutKey fogRangeKey{};
  bool hasFogRange = false;
  GXVtxFmt lastDrawFmt = GX_MAX_VTXFMT;
  // Frame interpolation state of the cached uniform block.
  uint32_t interpUniformBase = UINT32_MAX;
  u32 interpCurrentMatrix = 0;
  bool interpRecorded = false;
  OrthoAdjust lastOrthoAdjust = OrthoAdjust::CenterFit;
  float lastOrthoCenterX = 0.f;
};
DrawCache sDrawCache;

bool ortho_samples_efb_copy(const ShaderInfo& info) noexcept {
  for (size_t i = 0; i < info.sampledTextures.size(); ++i) {
    if (info.sampledTextures.test(i) && g_gxState.copyTextures.contains(g_gxState.loadedTextures[i].data)) {
      return true;
    }
  }
  for (size_t i = 0; i < info.sampledIndTextures.size(); ++i) {
    if (info.sampledIndTextures.test(i) && g_gxState.copyTextures.contains(g_gxState.loadedTextures[i].data)) {
      return true;
    }
  }
  return false;
}

uint32_t read_pos_scalar_bits(const uint8_t* p, unsigned bytes, bool le) noexcept {
  if (bytes == 4) {
    return le ? (uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24))
              : ((uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]));
  }
  if (bytes == 2) {
    return le ? (uint32_t(p[0]) | (uint32_t(p[1]) << 8)) : ((uint32_t(p[0]) << 8) | uint32_t(p[1]));
  }
  return *p;
}

struct OrthoNdcBounds {
  bool valid = false;
  bool axisAligned = true;
  float minX = 1e9f;
  float maxX = -1e9f;
  float minY = 1e9f;
  float maxY = -1e9f;
};

OrthoNdcBounds compute_ortho_ndc_bounds(const ShaderConfig& config, const uint8_t* sourceVertices,
                                        u16 vtxCount) noexcept {
  OrthoNdcBounds out{};
  if (sourceVertices == nullptr || vtxCount < 3 || vtxCount > 256 || config.vtxStride == 0) {
    return out;
  }
  const auto& posAttr = config.attrs[GX_VA_POS];
  if (posAttr.attrType == GX_NONE || posAttr.cnt < 2) {
    return out;
  }
  const unsigned bytes = posAttr.compType == GX_F32 ? 4 : (posAttr.compType == GX_S16 || posAttr.compType == GX_U16 ? 2 : 1);
  for (u16 i = 0; i < vtxCount; ++i) {
    const uint8_t* vertex = sourceVertices + size_t(i) * config.vtxStride;
    uint32_t matrix = g_gxState.currentPnMtx;
    if (config.attrs[GX_VA_PNMTXIDX].attrType != GX_NONE) {
      matrix = (vertex[config.attrs[GX_VA_PNMTXIDX].offset] & 63u) / 3u;
    }
    if (matrix >= MaxPnMtx) {
      return {};
    }
    const auto& mv = g_gxState.pnMtx[matrix].pos;
    if (std::abs(mv.m0[1]) > 1e-4f || std::abs(mv.m1[0]) > 1e-4f) {
      out.axisAligned = false;
    }
    const uint8_t* p = vertex + posAttr.offset;
    bool le = false;
    if (posAttr.attrType == GX_INDEX8 || posAttr.attrType == GX_INDEX16) {
      const uint32_t index = read_pos_scalar_bits(p, posAttr.attrType == GX_INDEX8 ? 1 : 2, false);
      const auto& array = g_gxState.arrays[GX_VA_POS];
      const uint64_t offset = uint64_t(index) * posAttr.stride;
      if (!array.data || offset + uint64_t(posAttr.cnt) * bytes > array.size) {
        return {};
      }
      p = static_cast<const uint8_t*>(array.data) + offset;
      le = posAttr.le;
    }
    float pos[3]{0.f, 0.f, 0.f};
    const unsigned comps = std::min<unsigned>(3, posAttr.cnt);
    for (unsigned c = 0; c < comps; ++c) {
      const uint32_t bits = read_pos_scalar_bits(p + bytes * c, bytes, le);
      float value = 0.f;
      switch (posAttr.compType) {
      case GX_F32:
        std::memcpy(&value, &bits, sizeof(value));
        break;
      case GX_S8:
        value = static_cast<float>(static_cast<int8_t>(bits));
        break;
      case GX_S16:
        value = static_cast<float>(static_cast<int16_t>(bits));
        break;
      default:
        value = static_cast<float>(bits);
        break;
      }
      if (posAttr.compType != GX_F32) {
        value = std::ldexp(value, -int(posAttr.frac));
      }
      if (!std::isfinite(value)) {
        return {};
      }
      pos[c] = value;
    }
    const float vx = mv.m0[0] * pos[0] + mv.m0[1] * pos[1] + mv.m0[2] * pos[2] + mv.m0[3];
    const float vy = mv.m1[0] * pos[0] + mv.m1[1] * pos[1] + mv.m1[2] * pos[2] + mv.m1[3];
    const float ndcX = g_gxState.proj.m0[0] * vx + g_gxState.proj.m0[3];
    const float ndcY = g_gxState.proj.m1[1] * vy + g_gxState.proj.m1[3];
    if (!std::isfinite(ndcX) || !std::isfinite(ndcY)) {
      return {};
    }
    out.minX = std::min(out.minX, ndcX);
    out.maxX = std::max(out.maxX, ndcX);
    out.minY = std::min(out.minY, ndcY);
    out.maxY = std::max(out.maxY, ndcY);
  }
  out.valid = true;
  return out;
}

struct OrthoClassification {
  OrthoAdjust adjust = OrthoAdjust::CenterFit;
  float centerX = 0.f;
};

OrthoClassification classify_ortho_draw(const ShaderConfig& config, const ShaderInfo& info,
                                        const uint8_t* sourceVertices, u16 vtxCount) noexcept {
  if (ortho_samples_efb_copy(info)) {
    return {OrthoAdjust::FullScreen, 0.f};
  }
  const bool textured = info.sampledTextures.any() || info.sampledIndTextures.any();
  const OrthoNdcBounds b = compute_ortho_ndc_bounds(config, sourceVertices, vtxCount);
  if (!b.valid) {
    return {OrthoAdjust::CenterFit, 0.f};
  }
  const bool fullWidth = b.minX <= -0.95f && b.maxX >= 0.95f;
  if (!textured) {
    // Untextured full-width quads (fades, flashes, cutscene letterbox bars, dim overlays)
    // span the entire ultrawide surface (unless clipped by menu 16:9 pillarbox at present).
    if (vtxCount <= 6 && fullWidth) {
      return {OrthoAdjust::FullScreen, 0.f};
    }
  } else if (fullWidth && !gfx::is_offscreen()) {
    // Full-width textured 2D panels/backgrounds (main menu, pause menu, file select, rankings,
    // title/result cards) trigger 16:9 pillarboxing with black borders left and right.
    g_gxState.frameHas16x9MenuOverlay = true;
    return {OrthoAdjust::CenterFit, 0.f};
  }

  // While a 16:9 menu is active, keep all 2D draws inside the centered 16:9 frame.
  if (g_gxState.frameHas16x9MenuOverlay || g_gxState.prevFrameHad16x9MenuOverlay) {
    return {OrthoAdjust::CenterFit, 0.f};
  }

  // Gameplay HUD edge-anchoring: move corner HUD groups outward to match 16:9 edge margins
  // while keeping crosshairs, lock-on markers, and playfield sprites at their true ultrawide
  // screen positions (PreserveCenter) without stretching.
  const float height = b.maxY - b.minY;
  const float centerX = 0.5f * (b.minX + b.maxX);
  if (b.axisAligned && height > 0.f && height <= 0.24f) {
    // Top-left HUD: (Y) - Help, TIME label, TIME progress bar
    if (b.minY >= 0.56f && centerX <= -0.10f) {
      return {OrthoAdjust::ShiftLeft, 0.f};
    }
    // Top-right HUD: SCORE, score digits, timer digits, MULTIPLIER, xN.N
    if ((b.minY >= 0.56f && b.minX >= 0.05f) || (b.minY >= 0.30f && b.maxY <= 0.65f && b.minX >= 0.45f)) {
      return {OrthoAdjust::ShiftRight, 0.f};
    }
    // Bottom-left HUD: player name (ISA/KACHI), HP numbers, health bar
    if (b.maxY <= -0.60f && centerX < 0.0f && b.maxX < 0.15f) {
      return {OrthoAdjust::ShiftLeft, 0.f};
    }
    // Bottom-right HUD: Destroyed label and counter
    if (b.maxY <= -0.60f && b.minX >= 0.15f) {
      return {OrthoAdjust::ShiftRight, 0.f};
    }
  }
  // Gameplay playfield 2D draws (crosshair / GunSight, charge ring, 3D lock-on markers,
  // enemy indicators, floating scores): keep their center at true [-1, +1] ultrawide NDC
  // while scaling width by 1/scale so circles stay circular and align 1:1 with 3D aim.
  return {OrthoAdjust::PreserveCenter, centerX};
}

struct PnMtxUsage {
  uint16_t mask = 0;
  HashType topologySignature = 0;
};

// Position matrix slots a draw reads, and a hash of its per-vertex matrix-index stream.
PnMtxUsage pn_mtx_usage(const uint8_t* vertices, uint16_t vtxCount, uint32_t vtxStride) noexcept {
  if (g_gxState.vtxDesc[GX_VA_PNMTXIDX] != GX_DIRECT) {
    return {.mask = static_cast<uint16_t>(1u << std::min<uint32_t>(g_gxState.currentPnMtx, MaxPnMtx - 1))};
  }
  // Gathered and hashed in one call: the same bytes a streaming hasher saw (vtxCount, then one
  // row byte per vertex), so the same XXH3 value, without a streaming update per vertex.
  thread_local std::vector<uint8_t> stream;
  stream.resize(sizeof(vtxCount) + vtxCount);
  std::memcpy(stream.data(), &vtxCount, sizeof(vtxCount));
  uint8_t* rows = stream.data() + sizeof(vtxCount);
  uint16_t mask = 0;
  for (uint16_t vertex = 0; vertex < vtxCount; ++vertex) {
    // Matrix-index attributes come first in a vertex and are one byte each.
    const uint8_t row = vertices[static_cast<size_t>(vertex) * vtxStride] & 0x3fu;
    rows[vertex] = row;
    if (const uint32_t index = row / 3u; index < MaxPnMtx) {
      mask |= static_cast<uint16_t>(1u << index);
    }
  }
  return {.mask = mask, .topologySignature = xxh3_hash_s(stream.data(), stream.size())};
}

// Mesh identity: vertex data without the matrix-index bytes, which only select palette slots,
// plus the arrays indexed attributes read from.
HashType draw_geometry_signature(const uint8_t* vertices, uint16_t vtxCount, uint32_t vtxStride) noexcept {
  Hasher hasher;
  hasher.update(vtxCount);
  hasher.update(vtxStride);
  uint32_t matrixPrefix = 0;
  for (int i = GX_VA_PNMTXIDX; i < GX_VA_POS; ++i) {
    matrixPrefix += g_gxState.vtxDesc[i] != GX_NONE ? 1 : 0;
  }
  matrixPrefix = std::min(matrixPrefix, vtxStride);
  if (matrixPrefix == 0) {
    hasher.update(vertices, static_cast<size_t>(vtxCount) * vtxStride);
  } else {
    // Strip the matrix bytes into one buffer and hash it with a single update (same byte stream,
    // same digest) instead of one streaming update per vertex.
    thread_local std::vector<uint8_t> stripped;
    const size_t slice = vtxStride - matrixPrefix;
    stripped.resize(static_cast<size_t>(vtxCount) * slice);
    uint8_t* out = stripped.data();
    for (uint16_t vertex = 0; vertex < vtxCount; ++vertex, out += slice) {
      std::memcpy(out, vertices + static_cast<size_t>(vertex) * vtxStride + matrixPrefix, slice);
    }
    hasher.update(stripped.data(), stripped.size());
  }
  for (int i = GX_VA_POS; i <= GX_VA_TEX7; ++i) {
    if (g_gxState.vtxDesc[i] != GX_INDEX8 && g_gxState.vtxDesc[i] != GX_INDEX16) {
      continue;
    }
    const auto& array = g_gxState.arrays[i];
    hasher.update(static_cast<uint32_t>(i));
    hasher.update(reinterpret_cast<uintptr_t>(array.data));
    hasher.update(array.stride);
  }
  return static_cast<HashType>(hasher.digest());
}

FogRangeLutKey fog_range_lut_key() noexcept {
  const auto& state = g_gxState.fog;
  const f32 logicalWidth = std::max(g_gxState.logicalViewport.width, 1.f);
  const f32 renderWidth = std::max(g_gxState.renderViewport.width, 1.f);
  return {
      .rangeK = state.rangeK,
      .rangeCenter = ((static_cast<f32>(state.rangeCenter) - g_gxState.logicalViewport.left) / logicalWidth) * 2.f -
                     1.f + (g_gxState.renderViewport.left / renderWidth) * 2.f,
      .renderWidth = renderWidth,
      .targetWidth = gfx::get_render_target_size().x,
  };
}

std::vector<f32> build_fog_range_lut(const FogRangeLutKey& key) {
  std::array<f32, 10> rangeK;
  for (u32 i = 0; i < rangeK.size(); ++i) {
    const u32 source = (i & ~1u) | (1u - (i & 1u));
    rangeK[i] = static_cast<f32>(key.rangeK[source]) / 64.f;
  }

  std::vector<f32> lut(key.targetWidth);
  for (u32 x = 0; x < key.targetWidth; ++x) {
    const f32 screenX = ((static_cast<f32>(x) + 0.5f) / key.renderWidth) * 2.f - 1.f;
    const f32 offset = screenX - key.rangeCenter;
    const f32 rangeIndex = std::clamp(9.f - std::abs(offset) * 9.f, 0.f, 9.f);
    const u32 lower = static_cast<u32>(rangeIndex);
    const u32 upper = std::min(lower + 1, 9u);
    const f32 fraction = rangeIndex - static_cast<f32>(lower);
    const f32 k = std::max(rangeK[lower] * (1.f - fraction) + rangeK[upper] * fraction, 0.000001f);
    lut[x] = std::sqrt(offset * offset + k * k) / k;
  }
  return lut;
}

const std::vector<f32>& resolve_fog_range_lut(const FogRangeLutKey& key) {
  for (const auto& entry : sFogRangeLuts) {
    if (entry.key == key) {
      return entry.factors;
    }
  }
  if (sFogRangeLuts.size() == MaxFogRangeLuts) {
    sFogRangeLuts.erase(sFogRangeLuts.begin());
  }
  sFogRangeLuts.emplace_back(FogRangeLutEntry{key, build_fog_range_lut(key)});
  return sFogRangeLuts.back().factors;
}

gfx::Range push_fog_range_lut(const FogRangeLutKey& key) {
  const auto& lut = resolve_fog_range_lut(key);
  return gfx::push_storage(reinterpret_cast<const u8*>(lut.data()), lut.size() * sizeof(f32));
}

u8 line_mode_for_prim(GXPrimitive prim) noexcept {
  switch (prim) {
  case GX_LINES:
    return 1;
  case GX_LINESTRIP:
    return 2;
  case GX_POINTS:
    return 3;
  default:
    return 0;
  }
}
} // namespace

static void handle_draw(u8 cmd, ByteReader& reader) noexcept;
static void handle_aurora(ByteReader& reader) noexcept;

ProcessResult process(const u8* data, u32 size) noexcept {
  ZoneScoped;
  ByteReader reader{{data, size}};

  while (!reader.empty()) {
    const u8 cmd = reader.read<u8>();
    u8 opcode = cmd & CP_OPCODE_MASK;

    switch (opcode) {
    case CP_CMD_NOP:
      continue;

    case CP_CMD_LOAD_BP_REG: {
      const u32 value = reader.read<u32>();
      handle_bp(value);
      if (reg_get(value, 8, 24) == 0x48) {
        return {static_cast<u32>(reader.offset()), false, true, static_cast<u16>(value)};
      }
      if (reg_get(value, 8, 24) == GX_BP_REG_DRAWDONE) {
        return {static_cast<u32>(reader.offset()), true};
      }
      break;
    }

    case CP_CMD_LOAD_CP_REG: {
      const u8 addr = reader.read<u8>();
      handle_cp(addr, reader.read<u32>());
      break;
    }

    case CP_CMD_LOAD_XF_REG: {
      const u32 header = reader.read<u32>();
      const u32 count = ((header >> 16) & 0xFFFF) + 1;
      const u16 addr = header & 0xFFFF;
      handle_xf(addr, reader.take(count * sizeof(u32)));
      break;
    }

    case CP_CMD_LOAD_INDX_A:
    case CP_CMD_LOAD_INDX_B:
    case CP_CMD_LOAD_INDX_C:
    case CP_CMD_LOAD_INDX_D: {
      ZoneScopedN("LOAD_INDX");
      const u32 arrayType = GX_POS_MTX_ARRAY + (opcode - CP_CMD_LOAD_INDX_A) / 0x08;
      const u16 srcArrayIdx = reader.read<u16>();
      const u16 addrLen = reader.read<u16>();

      const u16 len = (addrLen >> 12) + 1;
      const u16 dstAddr = addrLen & 0x0FFF;
      auto const& array = g_gxState.arrays[arrayType];
      const u32 srcOffset = static_cast<u32>(srcArrayIdx) * array.stride;
      const u32 srcSize = static_cast<u32>(len) * sizeof(u32);
      if (array.data == nullptr || srcOffset > array.size || srcSize > array.size - srcOffset) {
        static int sLogged = 0;
        if (sLogged < 16) {
          ++sLogged;
          Log.warn("Skipping indexed XF load outside array {}: offset={}, size={}, array size={}", arrayType,
                   srcOffset, srcSize, array.data != nullptr ? array.size : 0);
        }
        break;
      }
      auto const* srcData = static_cast<const u8*>(array.data) + srcOffset;
      if (!copy_xf_data(dstAddr, srcData, len, array.le ? std::endian::little : std::endian::big)) {
#ifndef NDEBUG
        Log.debug("Unimplemented indexed XF load (opcode 0x{:02X}, dstAddr=%04x)", opcode, dstAddr);
#endif
      }
      break;
    }

    case CP_CMD_CALL_DL: {
      // Call display list: 8 bytes (address + size)
      Log.warn("Ignoring nested GX_CMD_CALL_DL");
      reader.skip(8);
      break;
    }

    case CP_CMD_INVAL_VTX: {
      for (auto& array : g_gxState.arrays) {
        array.cachedRange = {};
      }
      g_gxState.dirty |= DirtyImmediates;
      break;
    }

    case GX_AURORA: {
      handle_aurora(reader);
      break;
    }

    // Draw commands: 0x80-0xBF
    case GX_DRAW_QUADS:
    case GX_DRAW_TRIANGLES:
    case GX_DRAW_TRIANGLE_STRIP:
    case GX_DRAW_TRIANGLE_FAN:
    case GX_DRAW_LINES:
    case GX_DRAW_LINE_STRIP:
    case GX_DRAW_POINTS: {
      handle_draw(cmd, reader);
      break;
    }

    default:
      // Check if it's a draw command (0x80-0xBF range)
      if (cmd >= 0x80) {
        handle_draw(cmd, reader);
      } else {
        // Hex dump surrounding bytes for debugging
        {
          const size_t pos = reader.offset();
          size_t dumpStart = (pos > 17) ? pos - 17 : 0;
          size_t dumpEnd = (pos + 16 < size) ? pos + 16 : size;
          std::string hex;
          for (size_t i = dumpStart; i < dumpEnd; i++) {
            if (i == pos - 1)
              hex += fmt::format("[{:02x}]", data[i]);
            else
              hex += fmt::format(" {:02x}", data[i]);
          }
          static int sLogged = 0;
          if (sLogged < 16) {
            ++sLogged;
            Log.warn("command_processor: unknown opcode 0x{:02X} at pos {}, skipping the rest of the buffer",
                     cmd, reader.offset() - 1);
            Log.warn("  hex dump (pos {}-{}):{}", dumpStart, dumpEnd - 1, hex);
          }
        }
        reader.skip(reader.remaining());
      }
      break;
    }
  }
  return {size, false};
}

static void handle_draw_overrun(size_t totalVtxBytes, ByteReader& reader) noexcept {
  static int sLogged = 0;
  if (sLogged >= 64) {
    reader.skip(reader.remaining());
    return;
  }
  ++sLogged;
  // Hex dump around the draw command for debugging
  const size_t pos = reader.offset();
  const size_t size = reader.size();
  const u8* data = reader.data();
  size_t cmdPos = pos - 2 - 1; // opcode byte position (before vtxCount and pos++)
  size_t dumpStart = (cmdPos > 16) ? cmdPos - 16 : 0;
  size_t dumpEnd = (cmdPos + 32 < size) ? cmdPos + 32 : size;
  std::string hex;
  for (size_t i = dumpStart; i < dumpEnd; i++) {
    if (i == cmdPos)
      hex += fmt::format("[{:02x}]", data[i]);
    else
      hex += fmt::format(" {:02x}", data[i]);
  }
  Log.warn("draw vertex data overrun: need {} bytes at pos {}, have {}; skipping the rest of the buffer",
           totalVtxBytes, pos, reader.remaining());
  Log.warn("  hex dump around draw cmd (pos {}-{}):{}", dumpStart, dumpEnd - 1, hex);
  reader.skip(reader.remaining());
}

// Vertices a primitive actually uses: incomplete trailing primitives are never drawn, so they
// cannot join a later merged draw either.
static u16 usable_vertex_count(GXPrimitive prim, u16 vtxCount) noexcept {
  switch (prim) {
  case GX_QUADS:
    return vtxCount % 4 == 3 ? vtxCount : vtxCount - vtxCount % 4;
  case GX_TRIANGLES:
    return vtxCount - vtxCount % 3;
  case GX_TRIANGLESTRIP:
  case GX_TRIANGLEFAN:
    return vtxCount >= 3 ? vtxCount : 0;
  case GX_LINES:
    return vtxCount - vtxCount % 2;
  case GX_LINESTRIP:
    return vtxCount >= 2 ? vtxCount : 0;
  default:
    return vtxCount;
  }
}

static u32 calc_vtx_size(GXVtxFmt fmt) noexcept {
  u32 vtxSize = 0;
  const auto& vtxFmt = g_gxState.vtxFmts[fmt];
  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {
    const auto& attrFmt = vtxFmt.attrs[i];
    switch (g_gxState.vtxDesc[i]) {
    case GX_NONE:
      break;
    case GX_DIRECT: {
      const auto attr = static_cast<GXAttr>(i);
      vtxSize += comp_type_size(attr, attrFmt.type) * comp_cnt_count(attr, attrFmt.cnt);
      break;
    }
    case GX_INDEX8:
      vtxSize += i == GX_VA_NRM && attrFmt.cnt == GX_NRM_NBT3 ? 3 : 1;
      break;
    case GX_INDEX16:
      vtxSize += i == GX_VA_NRM && attrFmt.cnt == GX_NRM_NBT3 ? 6 : 2;
      break;
    }
  }
  g_gxState.lastVtxFmt = fmt;
  g_gxState.lastVtxSize = vtxSize;
  return vtxSize;
}

static void push_gx_draw(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, gfx::Range vertRange, gfx::Range idxRange,
                         u32 numIndices, const uint8_t* sourceVertices) noexcept {
  auto& state = g_gxState;
  auto& cache = sDrawCache;
  const bool hudCandidate = gfx::note_projection_draw(state.projType == GX_ORTHOGRAPHIC);

  DrawImmediateData immediates{.vtxStart = vertRange.offset, .currentPnMtx = state.currentPnMtx};
  for (int i = GX_VA_POS; i <= GX_VA_TEX7; ++i) {
    if (state.vtxDesc[i] != GX_INDEX8 && state.vtxDesc[i] != GX_INDEX16) {
      continue;
    }
    auto& array = state.arrays[i];
    if (array.cachedRange.size == 0) {
      array.cachedRange = gfx::push_storage(static_cast<const uint8_t*>(array.data), array.size);
    }
    immediates.arrayStart[i - GX_VA_POS] = array.cachedRange.offset;
  }

  const u8 lineMode = line_mode_for_prim(prim);
  const auto targetLayoutKey = gfx::get_render_target_layout().key;
  const bool pipelineValid = cache.hasPipeline && (state.dirty & DirtyPipeline) == 0 && cache.fmt == fmt &&
                             cache.lineMode == lineMode && cache.targetLayoutKey == targetLayoutKey;
  if (!pipelineValid) {
    const bool hadPipeline = cache.hasPipeline;
    const auto prevSampledTextures = cache.shaderInfo.sampledTextures;
    const auto prevSampledIndTextures = cache.shaderInfo.sampledIndTextures;
    populate_pipeline_config(cache.config, prim, fmt);
    cache.shaderInfo = build_shader_info(cache.config.shaderConfig);
    cache.pipelineRef = gfx::pipeline_ref(cache.config);
    cache.presentationPipeline = {};
    cache.targetLayoutKey = targetLayoutKey;
    cache.fmt = fmt;
    cache.lineMode = lineMode;
    cache.hasPipeline = true;
    state.dirty = (state.dirty & ~DirtyPipeline) | DirtyUniform;
    if (!hadPipeline || prevSampledTextures != cache.shaderInfo.sampledTextures ||
        prevSampledIndTextures != cache.shaderInfo.sampledIndTextures) {
      cache.bindGeneration = 0;
    }
  }

  // Orthographic, depth-free textured draws are the HUD, text and reticles. Their small textures are
  // magnified several times at high output resolutions; hud_sample rebuilds their edges per output pixel.
  const bool wantSharpHud = aurora_sharp_hud_enabled() && state.projType == GX_ORTHOGRAPHIC &&
                            (!cache.config.depthCompare || cache.config.depthFunc == GX_ALWAYS) &&
                            cache.shaderInfo.sampledTextures.any() && !cache.shaderInfo.usesZTexture;
  if (bool(cache.config.shaderConfig.sharpHud) != wantSharpHud) {
    cache.config.shaderConfig.sharpHud = wantSharpHud;
    cache.pipelineRef = gfx::pipeline_ref(cache.config);
    cache.presentationPipeline = {};
  }

  const auto usesDestinationAlpha = [](GXBlendFactor factor) {
    return factor == GX_BL_DSTALPHA || factor == GX_BL_INVDSTALPHA;
  };
  const bool independentHud = hudCandidate && (!cache.config.depthCompare || cache.config.depthFunc == GX_ALWAYS) &&
      (cache.config.blendMode != GX_BM_BLEND ||
       (!usesDestinationAlpha(cache.config.blendFacSrc) && !usesDestinationAlpha(cache.config.blendFacDst)));
  if (independentHud && !cache.presentationPipeline) {
    gfx::RenderTargetLayout layout{};
    layout.colorAttachmentCount = 1;
    layout.colorAttachments[0] = gfx::get_render_target_layout().colorAttachments[0];
    gfx::detail::finalize_render_target_layout(layout);
    auto config = cache.config;
    config.depthCompare = false;
    config.depthUpdate = false;
    cache.presentationPipeline = gfx::find_pipeline(config, layout);
  }

  const bool bindGroupsValid =
      (state.dirty & DirtyTextures) == 0 && cache.bindGeneration == texture::current_bind_generation();
  const bool orthoDraw = state.projType == GX_ORTHOGRAPHIC;
  if (!bindGroupsValid) {
    const auto prevBindGroup = cache.bindGroups.textureBindGroup;
    resolve_sampled_textures(cache.shaderInfo);
    cache.bindGroups = build_bind_groups(cache.shaderInfo);
    cache.bindGeneration = texture::current_bind_generation();
    state.dirty &= ~DirtyTextures;
    // For texture_size_bias uniform
    if (cache.bindGroups.textureBindGroup != prevBindGroup) {
      state.dirty |= DirtyUniform;
    }
  }
  if (orthoDraw) {
    note_ortho_draw_textures(cache.shaderInfo);
  }


  const bool nativeScene = native_scene_enabled() && state.projType == GX_PERSPECTIVE;
  const bool translucent = cache.config.blendMode == GX_BM_BLEND && !cache.config.depthUpdate;
  // Direct translucent vertices have no persistent particle IDs in either replay path.
  const bool directParticles = translucent && cache.config.shaderConfig.attrs[GX_VA_POS].attrType == GX_DIRECT;
  const bool interpolate = !nativeScene && !directParticles && frame_interpolation_active() && state.projType == GX_PERSPECTIVE;
  if (directParticles && !nativeScene && frame_interpolation_active() && state.projType == GX_PERSPECTIVE)
    audit_note_direct_particle_draw();
  const bool indexedMatrices = state.vtxDesc[GX_VA_PNMTXIDX] != GX_NONE;
  const OrthoClassification orthoClass =
      (orthoDraw && state.projectionAspectScale > 1.0001f)
          ? classify_ortho_draw(cache.config.shaderConfig, cache.shaderInfo, sourceVertices, vtxCount)
          : OrthoClassification{};
  const bool orthoChanged = orthoDraw &&
      (orthoClass.adjust != cache.lastOrthoAdjust ||
       (orthoClass.adjust == OrthoAdjust::PreserveCenter &&
        std::abs(orthoClass.centerX - cache.lastOrthoCenterX) > 1e-4f));
  bool uniformValid = (state.dirty & DirtyUniform) == 0 && cache.uniformRange.size != 0 && !orthoChanged;
  if (uniformValid && interpolate != cache.interpRecorded)
    uniformValid = false;
  // A block holds one interpolated live matrix, so each live matrix gets its own block.
  if (interpolate && uniformValid && cache.interpRecorded && !indexedMatrices &&
      cache.interpCurrentMatrix != state.currentPnMtx) {
    uniformValid = false;
  }
  PnMtxUsage usage{};
  const uint8_t* vertices = nullptr;
  uint32_t vtxStride = 0;
  if (interpolate && vtxCount != 0) {
    vertices = gfx::vertex_data(vertRange);
    vtxStride = vertRange.size / vtxCount;
    usage = pn_mtx_usage(vertices, vtxCount, vtxStride);
  }
  if (!uniformValid) {
    cache.uniformRange = build_uniform(cache.shaderInfo, orthoClass.adjust, orthoClass.centerX);
    cache.lastOrthoAdjust = orthoClass.adjust;
    cache.lastOrthoCenterX = orthoClass.centerX;
    state.dirty &= ~DirtyUniform;
    cache.interpUniformBase = UINT32_MAX;
    cache.interpRecorded = false;
    if (interpolate && vertices != nullptr) {
      const size_t projectionOffset = 16 + (cache.shaderInfo.lineMode != 0 ? 16 : 0);
      const size_t positionOffset = projectionOffset + sizeof(Mat4x4<float>);
      const size_t normalOffset = positionOffset + sizeof(Mat3x4<float>) * (MaxPnMtx + MaxTexMtx);
      const uint8_t* uniformData = gfx::uniform_data(cache.uniformRange);
      Mat4x4<float> projection;
      std::memcpy(&projection, uniformData + projectionOffset, sizeof(projection));

      const HashType drawShape = static_cast<HashType>(vtxCount) | (static_cast<HashType>(prim) << 16) |
                                 (static_cast<HashType>(fmt) << 24);
      const HashType pipelineSignature = xxh3_hash(cache.pipelineRef, drawShape);
      const HashType textureSignature = xxh3_hash(cache.bindGroups.textureBindGroup);
      const HashType material =
          xxh3_hash(usage.topologySignature, xxh3_hash(cache.bindGroups.textureBindGroup, pipelineSignature));
      const auto ranges = record_interpolation_draw(
          FrameInterpolationDrawIdentity{
              .combined = xxh3_hash(draw_geometry_signature(vertices, vtxCount, vtxStride), material),
              .pipeline = pipelineSignature,
              .texture = textureSignature,
              .matrixTopology = usage.topologySignature,
          },
          projection, usage.mask,
          InterpolatedUniformLayout{
              .sourceUniformData = uniformData,
              .uniformSize = cache.uniformRange.size,
              .projectionOffset = projectionOffset,
              .positionOffset = positionOffset,
              .normalOffset = normalOffset,
              .currentMatrix = std::min<size_t>(state.currentPnMtx, MaxPnMtx - 1),
              .indexedMatrices = indexedMatrices,
          });
      if (ranges[0].size != 0) {
        cache.interpUniformBase = ranges[0].offset;
      }
      cache.interpRecorded = true;
      cache.interpCurrentMatrix = state.currentPnMtx;
    }
  } else if (interpolate && cache.interpRecorded && vertices != nullptr) {
    extend_interpolation_draw(usage.mask);
  }
  if (cache.config.shaderConfig.fogRangeEnabled) {
    const auto key = fog_range_lut_key();
    if (!cache.hasFogRange || cache.fogRangeKey != key) {
      cache.fogRange = push_fog_range_lut(key);
      cache.fogRangeKey = key;
      cache.hasFogRange = true;
    }
  }
  immediates.fogRangeBase = cache.fogRange.offset / sizeof(u32);

  state.dirty &= ~DirtyImmediates;

  uint32_t instanceCount = 1;
  if (prim == GX_LINES) {
    instanceCount = vtxCount / 2;
  } else if (prim == GX_LINESTRIP) {
    instanceCount = vtxCount - 1;
  } else if (prim == GX_POINTS) {
    instanceCount = vtxCount;
  }
  reset_decoded_chunk();
  if ((aurora_ray_traced_gi_enabled() || webgpu::scene_fx::needs_geometry()) && state.projType == GX_PERSPECTIVE && state.depthCompare &&
      state.depthUpdate && state.colorUpdate && state.blendMode == GX_BM_NONE) {
    record_ray_trace_geometry(cache.config.shaderConfig, prim, sourceVertices, vtxCount);
  }
  end_velocity_batch();
  // Additive perspective glows (shots, lasers, explosions) become dynamic lights for Scene FX.
  if (state.projType == GX_PERSPECTIVE && state.blendMode == GX_BM_BLEND && state.blendFacDst == GX_BL_ONE &&
      state.colorUpdate && !gfx::is_offscreen() && webgpu::scene_fx::lights_enabled())
    record_emissive_light(cache.config.shaderConfig, prim, sourceVertices, vtxCount);
  // Ray-traced shadows replace the game's projected blob shadows (dark alpha decals on the ground).
  const bool shadowDecal = webgpu::scene_fx::shadows_enabled() && state.projType == GX_PERSPECTIVE &&
      state.blendMode == GX_BM_BLEND && state.blendFacSrc == GX_BL_SRCALPHA && state.blendFacDst == GX_BL_INVSRCALPHA &&
      state.depthCompare && !state.depthUpdate && state.colorUpdate && !gfx::is_offscreen() &&
      is_shadow_decal(cache.config.shaderConfig, sourceVertices, vtxCount);
  NativeSceneDraw* scene = nullptr;
  const bool wantVelocity = velocity_capture_enabled() && state.colorUpdate && !gfx::is_offscreen() &&
                            (!directParticles || state.projType == GX_ORTHOGRAPHIC);
  if ((nativeScene && !directParticles) || wantVelocity) {
    const size_t projOffset = 16 + (cache.shaderInfo.lineMode != 0 ? 16 : 0);
    Mat4x4<float> projection;
    std::memcpy(&projection, gfx::uniform_data(cache.uniformRange) + projOffset, sizeof(projection));
    const HashType material = xxh3_hash_s(&cache.bindGroups.textureBindGroup, sizeof(cache.bindGroups.textureBindGroup), cache.pipelineRef);
    if (wantVelocity)
      immediates._pad = record_previous_clip(cache.config.shaderConfig, prim, sourceVertices, vtxCount, projection, material);
    if (nativeScene) scene = record_native_scene(cache.config.shaderConfig, prim, sourceVertices, vtxCount, projection, material,
                                translucent);
  }
  cache.lastDrawFmt = fmt;
  gfx::push_draw_command(DrawData{
      .pipeline = cache.pipelineRef,
      .presentationPipeline = independentHud ? cache.presentationPipeline : gfx::PipelineRef{},
      .bindGroups = cache.bindGroups,
      .vertRange = vertRange,
      .idxRange = idxRange,
      .uniformRange = cache.uniformRange,
      .interpUniformBase = cache.interpUniformBase,
      .scene = scene,
      .immediateData = immediates,
      .vtxCount = vtxCount,
      .indexCount = numIndices,
      .instanceCount = shadowDecal ? 0u : instanceCount,
      .dstAlpha = state.dstAlpha,
  });
}

static void handle_draw_unmerged(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, gfx::Range vertRange, const uint8_t* sourceVertices) noexcept {
  ZoneScoped;
  u32 numIndices = 0;
  gfx::Range idxRange;

  if (prim != GX_TRIANGLES) {
    ZoneScopedN("build idx buffer");
    static ByteBuffer idxBuf;
    numIndices = prepare_idx_buffer(idxBuf, prim, 0, vtxCount);
    idxRange = gfx::push_indices(idxBuf.data(), idxBuf.size(), 4);
    idxBuf.clear();
  }

  push_gx_draw(prim, fmt, vtxCount, vertRange, idxRange, numIndices, sourceVertices);
}

static void draw_prim(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, ByteReader& reader) noexcept {
  ZoneScoped;
  u32 vtxSize;
  if (g_gxState.lastVtxFmt == fmt)
    LIKELY { vtxSize = g_gxState.lastVtxSize; }
  else
    UNLIKELY { vtxSize = calc_vtx_size(fmt); }

  u32 totalVtxBytes = vtxCount * vtxSize;
  if (totalVtxBytes > reader.remaining())
    UNLIKELY {
      handle_draw_overrun(totalVtxBytes, reader);
      return;
    }

  const u16 usableCount = usable_vertex_count(prim, vtxCount);
  const bool culledAll =
      g_gxState.cullMode == GX_CULL_ALL && prim != GX_LINES && prim != GX_LINESTRIP && prim != GX_POINTS;
  if (usableCount == 0 || culledAll) {
    reader.skip(totalVtxBytes);
    return;
  }
  if (usableCount != vtxCount) {
    const u32 usableBytes = usableCount * vtxSize;
    const auto usableData = reader.take(usableBytes);
    reader.skip(totalVtxBytes - usableBytes);
    ByteReader usableReader{usableData.data(), usableData.size()};
    draw_prim(prim, fmt, usableCount, usableReader);
    return;
  }

  const bool cleanState = g_gxState.dirty == 0 && fmt == sDrawCache.lastDrawFmt && sDrawCache.lineMode == 0 &&
                          prim != GX_LINES && prim != GX_LINESTRIP && prim != GX_POINTS;
  auto* lastDraw = cleanState ? gfx::get_last_draw_command<DrawData>() : nullptr;
  const bool canMerge = lastDraw != nullptr && lastDraw->instanceCount == 1 &&
                        u32(lastDraw->vtxCount) + vtxCount <= 0xffff;

  // Push raw vertex data to buffer. Merged draws must remain contiguous with the previous range.
  const auto vertexData = reader.take(totalVtxBytes);
  gfx::Range vertRange = gfx::push_verts(vertexData.data(), vertexData.size(), canMerge ? 0 : 4);

  // Try to merge with previous draw call
  if (canMerge) {
    u32 numIndices = 0;
    gfx::Range idxRange;
    static ByteBuffer idxBuf;
    const bool hadIndexRange = lastDraw->idxRange.size != 0;
    if (lastDraw->indexCount == 0 && prim != GX_TRIANGLES) {
      // Generate triangle index buffer for previous draw
      lastDraw->indexCount = prepare_idx_buffer(idxBuf, GX_TRIANGLES, 0, lastDraw->vtxCount);
    }
    if (lastDraw->indexCount != 0) {
      numIndices += prepare_idx_buffer(idxBuf, prim, lastDraw->vtxCount, vtxCount);
      idxRange = gfx::push_indices(idxBuf.data(), idxBuf.size(), hadIndexRange ? 0 : 4);
      idxBuf.clear();
    }
    CHECK(lastDraw->vertRange.offset + lastDraw->vertRange.size == vertRange.offset,
          "Non-consecutive vertex ranges ({} < {})", lastDraw->vertRange.offset + lastDraw->vertRange.size,
          vertRange.offset);
    if (hadIndexRange) {
      CHECK(lastDraw->idxRange.offset + lastDraw->idxRange.size == idxRange.offset,
            "Non-consecutive index ranges ({} < {})", lastDraw->idxRange.offset + lastDraw->idxRange.size,
            idxRange.offset);
    }
    lastDraw->vertRange.size += vertRange.size;
    if (lastDraw->idxRange.size == 0) {
      lastDraw->idxRange = idxRange;
    } else {
      lastDraw->idxRange.size += idxRange.size;
    }
    reset_decoded_chunk();
    if ((aurora_ray_traced_gi_enabled() || webgpu::scene_fx::needs_geometry()) && g_gxState.projType == GX_PERSPECTIVE && g_gxState.depthCompare &&
        g_gxState.depthUpdate && g_gxState.colorUpdate && g_gxState.blendMode == GX_BM_NONE) {
      record_ray_trace_geometry(sDrawCache.config.shaderConfig, prim, vertexData.data(), vtxCount);
    }
    append_velocity_chunk(sDrawCache.config.shaderConfig, prim, vertexData.data(), vtxCount, lastDraw->immediateData._pad);
    if (lastDraw->scene) {
      append_native_scene(sDrawCache.config.shaderConfig, vertexData.data(), vtxCount);
    }
    lastDraw->vtxCount += vtxCount;
    lastDraw->indexCount += numIndices;
    if (sDrawCache.interpRecorded && frame_interpolation_active() && vtxCount != 0) {
      extend_interpolation_draw(pn_mtx_usage(vertexData.data(), vtxCount, vtxSize).mask);
    }
    gfx::detail::increment_merged_draw_count();
    return;
  }

  handle_draw_unmerged(prim, fmt, vtxCount, vertRange, vertexData.data());
}

static void handle_draw(u8 cmd, ByteReader& reader) noexcept {
  const auto fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
  auto prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);
  // 0x88 is the hardware alias of the quad opcode.
  if (prim == static_cast<GXPrimitive>(0x88)) {
    prim = GX_QUADS;
  }
  draw_prim(prim, fmt, reader.read<u16>(), reader);
}

void handle_aurora(ByteReader& reader) noexcept {
  ZoneScoped;
  const u16 subCmd = reader.read<u16>();

  if (subCmd == GX_AURORA_LOAD_VIEWPORT_RENDER) {
    const f32 left = reader.read<f32>();
    const f32 top = reader.read<f32>();
    const f32 width = reader.read<f32>();
    const f32 height = reader.read<f32>();
    const f32 nearZ = reader.read<f32>();
    const f32 farZ = reader.read<f32>();
    set_render_viewport({
        .left = left,
        .top = top,
        .width = width,
        .height = height,
        .znear = nearZ,
        .zfar = farZ,
    });
  } else if (subCmd == GX_AURORA_LOAD_SCISSOR_RENDER) {
    const s32 left = reader.read<s32>();
    const s32 top = reader.read<s32>();
    const s32 width = reader.read<s32>();
    const s32 height = reader.read<s32>();
    set_render_scissor({left, top, width, height});
  } else if (subCmd == GX_AURORA_LOAD_PROJECTION_FULL) {
    auto& proj = g_gxState.proj;
    for (int r = 0; r < 4; ++r) {
      for (int c = 0; c < 4; ++c) {
        proj[r][c] = reader.read<f32>();
      }
    }
    // Invalidate projection XF regs
    for (u32 reg = 0x20; reg <= 0x26; ++reg) {
      g_gxState.xfRegValid.reset(reg);
    }
    g_gxState.dirty |= DirtyUniform;
  } else if (subCmd >= GX_AURORA_LOAD_ARRAYBASE && subCmd <= (GX_AURORA_LOAD_ARRAYBASE | 0x0f)) {
    const u32 attrIdx = subCmd - GX_AURORA_LOAD_ARRAYBASE + GX_VA_POS;
    const u64 arrayAddr = reader.read<u64>();
    const u32 arraySize = reader.read<u32>();
    const bool le = reader.read<u8>() == 1;

    auto& array = g_gxState.arrays[attrIdx];
    const auto newData = reinterpret_cast<void*>(arrayAddr);
    if (array.data != newData || array.size != arraySize || array.le != le) {
      if (array.le != le) {
        // Endianness is baked into the shader
        g_gxState.dirty |= DirtyPipeline;
      }
      array.data = newData;
      array.size = arraySize;
      array.le = le;
      array.cachedRange = {};
      g_gxState.dirty |= DirtyImmediates;
    }
  } else if (subCmd == GX_AURORA_LOAD_TEX_POINTER) {
	const auto id = reader.read<u8>();
	CHECK(id < MaxTextures, "invalid texture map id {}", id);
	auto& slot = g_gxState.loadedTextures[id];
	slot.data = reinterpret_cast<const void*>(reader.read<u64>());
	slot.mWidth = 0;
	slot.mHeight = 0;
	slot.mFormat = gfx::InvalidTextureFormat;
	slot.texObjId = 0;
	slot.texDataVersion = 0;
	slot.flags = 0;
	if (((slot.mode1 >> 8) & 0xff) != 0) {
		slot.flags |= 1;
	}
	g_gxState.dirty |= DirtyTextures;
  } else if (subCmd == GX_AURORA_LOAD_TLUT_POINTER) {
	const auto id = reader.read<u8>();
	CHECK(id < MaxTluts, "invalid tlut slot {}", id);
	auto& slot = g_gxState.loadedTluts[id];
	slot.data = reinterpret_cast<const void*>(reader.read<u64>());
	slot.format = static_cast<GXTlutFmt>(reader.read<u32>());
	slot.numEntries = reader.read<u16>();
	slot.tlutObjId = 0;
	slot.tlutDataVersion = 0;
	slot.flags = 0;
	g_gxState.dirty |= DirtyTextures;
  } else if (subCmd == GX_AURORA_LOAD_TEXOBJ) {
    const auto texMapId = reader.read<u8>();
    CHECK(texMapId < MaxTextures, "invalid texture map id {}", texMapId);
    auto& slot = g_gxState.loadedTextures[texMapId];
    const auto newData = reinterpret_cast<const void*>(reader.read<u64>());
    const u32 newWidth = reader.read<u32>();
    const u32 newHeight = reader.read<u32>();
    const auto newFormat = static_cast<GXTexFmt>(reader.read<u32>());
    const auto newTlut = static_cast<GXTlut>(reader.read<u32>());
    u8 newFlags = slot.flags & ~0x80u; // Reset no-cache flag
    if (reader.read<u8>() != 0) {
      newFlags |= 1u;
    } else {
      newFlags &= ~1u;
    }
    const u32 newTexObjId = reader.read<u32>();
    const u32 newTexDataVersion = reader.read<u32>();
    if (slot.data != newData || slot.mWidth != newWidth || slot.mHeight != newHeight ||
        slot.mFormat != static_cast<u32>(newFormat) || slot.tlut != newTlut || slot.flags != newFlags ||
        slot.texObjId != newTexObjId || slot.texDataVersion != newTexDataVersion) {
      slot.data = newData;
      slot.mWidth = newWidth;
      slot.mHeight = newHeight;
      slot.mFormat = newFormat;
      slot.tlut = newTlut;
      slot.flags = newFlags;
      slot.texObjId = newTexObjId;
      slot.texDataVersion = newTexDataVersion;
      g_gxState.dirty |= DirtyTextures;
    }
  } else if (subCmd == GX_AURORA_LOAD_TLUT) {
    const auto idx = reader.read<u8>();
    CHECK(idx < MaxTluts, "invalid tlut slot {}", idx);
    auto& slot = g_gxState.loadedTluts[idx];
    const auto newData = reinterpret_cast<const void*>(reader.read<u64>());
    const auto newFormat = static_cast<GXTlutFmt>(reader.read<u32>());
    const u16 newNumEntries = reader.read<u16>();
    const u32 newTlutObjId = reader.read<u32>();
    const u32 newTlutDataVersion = reader.read<u32>();
    const u8 newFlags = slot.flags & ~0x80u; // Reset no-cache flag
    if (slot.data != newData || slot.format != newFormat || slot.numEntries != newNumEntries ||
        slot.tlutObjId != newTlutObjId || slot.tlutDataVersion != newTlutDataVersion || slot.flags != newFlags) {
      if (slot.tlutObjId != newTlutObjId || slot.tlutDataVersion != newTlutDataVersion) {
        texture::invalidate_bindings();
      }
      slot.data = newData;
      slot.format = newFormat;
      slot.numEntries = newNumEntries;
      slot.tlutObjId = newTlutObjId;
      slot.tlutDataVersion = newTlutDataVersion;
      slot.flags = newFlags;
      g_gxState.dirty |= DirtyTextures;
    }
  } else if (subCmd == GX2_SET_POLYGON_OFFSET) {
    const f32 frontOffset = reader.read<f32>();
    const f32 frontScale = reader.read<f32>();
    const f32 backOffset = reader.read<f32>();
    const f32 backScale = reader.read<f32>();
    const f32 clamp = reader.read<f32>();
    if (g_gxState.frontOffset != frontOffset || g_gxState.frontScale != frontScale ||
        g_gxState.backOffset != backOffset || g_gxState.backScale != backScale || g_gxState.clamp != clamp) {
      g_gxState.frontOffset = frontOffset;
      g_gxState.frontScale = frontScale;
      g_gxState.backOffset = backOffset;
      g_gxState.backScale = backScale;
      g_gxState.clamp = clamp;
      g_gxState.dirty |= DirtyPipeline;
    }
  } else if (subCmd == GX_AURORA_SET_DRAWS_BLOCKING) {
    const bool blocking = reader.read<u8>() != 0;
    if (g_gxState.drawsBlocking != blocking) {
      g_gxState.drawsBlocking = blocking;
      g_gxState.dirty |= DirtyPipeline;
    }
  } else if (subCmd == GX_AURORA_INVALIDATE_TEX_ALL) {
    texture::invalidate_sources();
  } else if (subCmd == GX_AURORA_LOAD_COPY_SRC) {
    const s32 left = reader.read<s32>();
    const s32 top = reader.read<s32>();
    const s32 width = reader.read<s32>();
    const s32 height = reader.read<s32>();
    g_gxState.texCopySrc = {left, top, width, height};
  } else if (subCmd == GX_AURORA_LOAD_COPY_DST) {
    g_gxState.texCopyDstWidth = reader.read<u32>();
    g_gxState.texCopyDstHeight = reader.read<u32>();
    g_gxState.texCopyFmt = static_cast<GXTexFmt>(reader.read<u32>());
    reader.skip(1); // mipmap is not implemented, but remains part of the command payload
    g_gxState.texCopyDstWide = true;
  } else if (subCmd == GX_AURORA_LOAD_COPY_DEST) {
    g_gxState.texCopyDest = reinterpret_cast<const void*>(reader.read<u64>());
  } else if (subCmd == GX_AURORA_READBACK_CAPTURE_PEEKS) {
    readback::handle_capture_peeks(reader);
  } else if (subCmd == GX_AURORA_READBACK_CAPTURE_COPIES) {
    readback::handle_capture_copies(reader);
  } else if (subCmd == GX_AURORA_BEGIN_OFFSCREEN) {
    const u32 width = reader.read<u32>();
    const u32 height = reader.read<u32>();
    gfx::begin_offscreen(width, height);
  } else if (subCmd == GX_AURORA_END_OFFSCREEN) {
    gfx::end_offscreen();
  } else if (subCmd == GX_AURORA_DESTROY_TEXOBJ) {
    evict_texture_object(reader.read<u32>());
  } else if (subCmd == GX_AURORA_DESTROY_TLUT) {
    evict_tlut_object(reader.read<u32>());
  } else if (subCmd == GX_AURORA_DESTROY_COPY_TEX) {
    evict_copy_texture(reinterpret_cast<const void*>(reader.read<u64>()));
  } else if (subCmd == GX_AURORA_DRAW_SIZED) {
    const u8 cmd = reader.read<u8>();
    const u32 byteLen = reader.read<u32>();
    const GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
    const GXPrimitive prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);
    if (byteLen != 0) {
      u32 vtxSize;
      if (g_gxState.lastVtxFmt == fmt) {
        vtxSize = g_gxState.lastVtxSize;
      } else {
        vtxSize = calc_vtx_size(fmt);
      }
      AURORA_ASSERT(vtxSize != 0 && byteLen % vtxSize == 0,
                    "GX_AURORA_DRAW_SIZED: {} bytes is not a whole number of size-{} vertices", byteLen, vtxSize);
      u32 vtxCount = byteLen / vtxSize;
      AURORA_ASSERT(vtxCount <= 0xFFFF, "GX_AURORA_DRAW_SIZED: too many vertices ({})", vtxCount);
      draw_prim(prim, fmt, static_cast<u16>(vtxCount), reader);
    }
  } else if (subCmd == GX_AURORA_DRAW_INDEXED) {
    ZoneScopedN("DRAW_INDEXED");
    const u8 cmd = reader.read<u8>();
    const u16 vtxCount = reader.read<u16>();
    const u32 indexCount = reader.read<u32>();
    const GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
    const GXPrimitive prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);
    AURORA_ASSERT(prim == GX_TRIANGLES, "GX_AURORA_DRAW_INDEXED: primitive must be GX_TRIANGLES, got {}",
                  static_cast<u32>(prim));
    const size_t idxBytes = static_cast<size_t>(indexCount) * sizeof(u16);
    // Index data is always host-endian; push it to the GPU buffer as-is
    const auto indexData = reader.take(idxBytes);
    const gfx::Range idxRange = gfx::push_indices(indexData.data(), indexData.size(), 4);
    u32 vtxSize;
    if (g_gxState.lastVtxFmt == fmt) {
      vtxSize = g_gxState.lastVtxSize;
    } else {
      vtxSize = calc_vtx_size(fmt);
    }
    const u32 totalVtxBytes = vtxCount * vtxSize;
    const auto vertexData = reader.take(totalVtxBytes);
    const gfx::Range vertRange = gfx::push_verts(vertexData.data(), vertexData.size(), 4);
    if (indexCount != 0) {
      push_gx_draw(prim, fmt, vtxCount, vertRange, idxRange, indexCount, vertexData.data());
    }
  } else if (subCmd == GX_AURORA_DEBUG_GROUP_PUSH) {
    auto label = reader.read_string();
    gfx::push_debug_group(std::move(label));
  } else if (subCmd == GX_AURORA_DEBUG_GROUP_POP) {
    pop_debug_group();
  } else if (subCmd == GX_AURORA_DEBUG_MARKER_INSERT) {
    auto label = reader.read_string();
    gfx::insert_debug_marker(std::move(label));
  }

  else {
    Log.error("Unknown Aurora subcommand: {:04X}", subCmd);
  }
}

void clear_draw_cache() noexcept {
  // Enhancements and the loaded stage can change between guest frames without a GX register write.
  sDrawCache.hasPipeline = false;
  sDrawCache.bindGeneration = 0;
  sDrawCache.uniformRange = {};
  sDrawCache.fogRange = {};
  sDrawCache.hasFogRange = false;
}

} // namespace aurora::gx::fifo
