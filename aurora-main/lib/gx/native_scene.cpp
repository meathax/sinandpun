#include "native_scene.hpp"
#include "scene_pose.hpp"
#include "../webgpu/upscale.hpp"
#include "../webgpu/dlss.hpp"
#include "frame_interpolation.hpp"
#include "../gfx/recording.hpp"
#include "../gfx/presentation.hpp"
#include "../gfx/texture.hpp"
#include "../webgpu/scene_fx.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <fmt/format.h>
#include <string>
#include <absl/container/flat_hash_map.h>
#include <chrono>
#include <vector>

namespace aurora::gx {
thread_local float g_nativeSceneWeight = -1.f;
static uint64_t mvCalls = 0, mvKeyHits = 0, mvMatched = 0, mvFrames = 0;
static uint64_t mvVertsMatched = 0, mvVertsUnmatched = 0, mvVertsMoved = 0;
static float mvMaxNdc = 0.f;
static uint64_t mvChunkMiss[4] = {}, mvLooseHits = 0;
thread_local uint64_t g_velocityFrame = 0, g_presentedVelocityFrame = UINT64_MAX;
thread_local float g_velocityWeight = 1.f, g_presentedVelocityWeight = 1.f;
namespace {
using Pose = ScenePose;
struct Draw {
  HashType key{}, camera{};
  Hasher hasher;
  uint64_t topology = 14695981039346656037ull;
  Mat4x4<float> projection;
  std::shared_ptr<NativeSceneDraw> output;
  std::vector<Pose> pose;
  std::vector<std::array<float,4>> priorClip;
  std::vector<uint32_t> vertexPoses;
  std::vector<uint32_t> joins;
  size_t previousIndex = SIZE_MAX;
  std::array<float, 3> center{};
  bool matched = false, used = false, translucent = false;
};
std::vector<Draw> previous, current, recycled;
std::unordered_map<HashType, std::vector<size_t>> history;
// A merged draw has one immutable matrix palette and attribute-array state.
// Cache indexed vertices only within that draw, across its primitive chunks.
// Open addressing, generation-tagged: reset is O(1) instead of a walk over the whole (largest-draw sized)
// table once per draw. Same lookups and values as a map keyed by vertexKey.
class VertexCache {
public:
  void reset() {
    if (++m_generation == 0) {
      for (auto& slot : m_slots)
        slot.generation = 0;
      m_generation = 1;
    }
    m_used = 0;
  }
  const uint32_t* find(uint64_t key) const {
    for (size_t index = hash(key) & m_mask;; index = (index + 1) & m_mask) {
      const Slot& slot = m_slots[index];
      if (slot.generation != m_generation)
        return nullptr;
      if (slot.key == key)
        return &slot.value;
    }
  }
  // Caller checked find() first, so the key is absent.
  void insert(uint64_t key, uint32_t value) {
    if ((m_used + 1) * 2 > m_slots.size())
      grow();
    place(key, value);
    ++m_used;
  }

private:
  struct Slot {
    uint64_t key = 0;
    uint32_t generation = 0, value = 0;
  };
  static uint64_t hash(uint64_t h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ull;
    h ^= h >> 33;
    return h;
  }
  void place(uint64_t key, uint32_t value) {
    for (size_t index = hash(key) & m_mask;; index = (index + 1) & m_mask) {
      Slot& slot = m_slots[index];
      if (slot.generation != m_generation) {
        slot = {key, m_generation, value};
        return;
      }
    }
  }
  void grow() {
    std::vector<Slot> old = std::move(m_slots);
    const uint32_t oldGeneration = m_generation;
    m_slots.assign(old.size() * 2, Slot{});
    m_mask = m_slots.size() - 1;
    m_generation = 1;
    for (const Slot& slot : old)
      if (slot.generation == oldGeneration)
        place(slot.key, slot.value);
  }
  std::vector<Slot> m_slots = std::vector<Slot>(4096);
  size_t m_mask = 4095, m_used = 0;
  uint32_t m_generation = 1;
};
VertexCache vertexCache;
struct VelocityDraw {
  std::vector<std::array<float,4>> clip;
  std::vector<std::array<float,4>> prior;
  std::array<float,3> center;
  std::vector<HashType> topology;
  bool used = false;
};
using VelocityHistory = std::unordered_map<HashType, std::vector<VelocityDraw>>;
std::atomic<bool> captureVelocity{false};
VelocityHistory previousVelocity, currentVelocity;
// Second matching tier without the material: a draw whose texture bind group was rebuilt (cache churn,
// animated or replaced textures) keeps its geometry and still needs its previous pose.
using LooseVelocityIndex = std::unordered_map<HashType, std::vector<std::pair<HashType, uint32_t>>>;
LooseVelocityIndex previousLoose, currentLoose;
VelocityDraw* recordingVelocity = nullptr;
VelocityDraw* matchedVelocity = nullptr;
Mat4x4<float> velocityProjection;

bool safe = true;
uint32_t rejected = 0;
double captureMs = 0;
double geometryMs = 0;
const bool profileCapture = [] {
  const char* value = std::getenv("SIN_SCENE_CAPTURE_PROF");
  return value && *value == '1';
}();
struct CaptureTimer {
  bool on = false;
  std::chrono::steady_clock::time_point start{};
  double* accumulator = nullptr;
  explicit CaptureTimer(double* target) : on(profileCapture), start(on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}), accumulator(target) {}
  ~CaptureTimer() {
    if (on && accumulator != nullptr) {
      *accumulator += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }
  }
};
bool finite(float f) { return (std::bit_cast<uint32_t>(f) & 0x7f800000u) != 0x7f800000u; }

uint32_t scalar_bits(const uint8_t* p, unsigned bytes, bool le) {
  if (bytes == 4) {
    uint32_t value;
    std::memcpy(&value, p, 4);
    return le ? value : __builtin_bswap32(value);
  }
  if (bytes == 2) {
    uint16_t value;
    std::memcpy(&value, p, 2);
    return le ? value : __builtin_bswap16(value);
  }
  return *p;
}
bool attribute(const ShaderConfig& config, const uint8_t* vertex, GXAttr attr, float* dst, unsigned count) {
  const auto& a = config.attrs[attr];
  if (a.attrType == GX_NONE)
    return true;
  const uint8_t* p = vertex + a.offset;
  bool le = false;
  const unsigned bytes = a.compType == GX_F32 ? 4 : (a.compType == GX_S16 || a.compType == GX_U16 ? 2 : 1);
  if (a.attrType == GX_INDEX8 || a.attrType == GX_INDEX16) {
    const uint32_t index = scalar_bits(p, a.attrType == GX_INDEX8 ? 1 : 2, false);
    const auto& array = g_gxState.arrays[attr];
    const uint64_t offset = uint64_t(index) * a.stride;
    if (!array.data || offset + std::min<unsigned>(count, a.cnt) * bytes > array.size)
      return false;
    p = static_cast<const uint8_t*>(array.data) + offset;
    le = a.le;
  }
  for (unsigned c = 0; c < std::min<unsigned>(count, a.cnt); ++c) {
    const uint32_t bits = scalar_bits(p + bytes * c, bytes, le);
    float value;
    switch (a.compType) {
    case GX_F32:
      value = std::bit_cast<float>(bits);
      break;
    case GX_S8:
      value = static_cast<int8_t>(bits);
      break;
    case GX_S16:
      value = static_cast<int16_t>(bits);
      break;
    default:
      value = static_cast<float>(bits);
      break;
    }
    if (a.compType != GX_F32) {
      value = a.frac <= 126 ? value * std::bit_cast<float>((127u - a.frac) << 23) : std::ldexp(value, -int(a.frac));
    }
    if (!finite(value))
      return false;
    dst[c] = value;
  }
  return true;
}
std::array<float, 3> transform(const Mat3x4<float>& m, const float* p, float w) {
  std::array<float, 3> result{};
  const std::array<Vec4<float>, 3> rows{m.m0, m.m1, m.m2};
  for (unsigned r = 0; r < 3; ++r)
    result[r] = rows[r][0] * p[0] + rows[r][1] * p[1] + rows[r][2] * p[2] + rows[r][3] * w;
  return result;
}
struct Join {
  HashType camera;
  std::array<int64_t, 3> xyz;
  bool operator==(const Join&) const = default;
};
// World positions of the chunk record_ray_trace_geometry just decoded (FIFO thread only). Valid only for
// the same vertex pointer, count and shader config, and only when every vertex decoded.
struct DecodedChunk {
  const uint8_t* vertices = nullptr;
  uint16_t count = 0;
  const ShaderConfig* config = nullptr;
  bool valid = false;
};
DecodedChunk g_decoded;
const std::vector<webgpu::rtgi::Point>* g_decodedPositions = nullptr;
} // namespace
void reset_decoded_chunk() noexcept { g_decoded.valid = false; }
void record_ray_trace_geometry(const ShaderConfig& config, GXPrimitive primitive, const uint8_t* vertices, uint16_t count) {
  if (primitive != GX_TRIANGLES && primitive != GX_TRIANGLESTRIP && primitive != GX_TRIANGLEFAN &&
      primitive != GX_QUADS) return;
  const CaptureTimer timer{&geometryMs};
  auto* triangles = gfx::ray_trace_geometry();
  if (!triangles || triangles->size() >= webgpu::rtgi::LiveTriangleLimit) return;
  const auto& paint = g_gxState.colorChannelState[0].matColor;
  const float r = std::clamp(paint[0], 0.05f, 1.f);
  const float g = std::clamp(paint[1], 0.05f, 1.f);
  const float b = std::clamp(paint[2], 0.05f, 1.f);
  // Off-screen hits use the authored GX material tint. A visible hit can
  // recover its actual textured radiance from the matched EFB.
  thread_local std::vector<webgpu::rtgi::Point> positions;
  positions.resize(count);
  g_decoded.valid = false;
  g_decodedPositions = &positions;
  for (uint32_t i = 0; i < count; ++i) {
    const auto* vertex = vertices + size_t(i) * config.vtxStride;
    const auto& matrixAttribute = config.attrs[GX_VA_PNMTXIDX];
    const unsigned matrix = matrixAttribute.attrType == GX_NONE ? g_gxState.currentPnMtx
                                                               : (vertex[matrixAttribute.offset] & 63u) / 3u;
    float p[3]{};
    if (matrix >= MaxPnMtx || !attribute(config, vertex, GX_VA_POS, p, 3)) return;
    positions[i] = transform(g_gxState.pnMtx[matrix].pos, p, 1.f);
    for (float value : positions[i])
      if (!finite(value) || std::abs(value) > 1.e7f) return;
  }
  // The native-scene capture of this same chunk computes the identical transform; let it reuse these.
  g_decoded = {vertices, count, &config, true};
  // Objects (skinned actors and small props) are tagged with a negative red channel: Scene FX lets them
  // cast long sun shadows, while large scenery only occludes at contact range (its lighting is baked).
  float lo[3]{1e30f, 1e30f, 1e30f}, hi[3]{-1e30f, -1e30f, -1e30f};
  for (const auto& p : positions)
    for (unsigned k = 0; k < 3; ++k) { lo[k] = std::min(lo[k], p[k]); hi[k] = std::max(hi[k], p[k]); }
  const float diag = std::sqrt((hi[0]-lo[0])*(hi[0]-lo[0]) + (hi[1]-lo[1])*(hi[1]-lo[1]) + (hi[2]-lo[2])*(hi[2]-lo[2]));
  const bool skinned = config.attrs[GX_VA_PNMTXIDX].attrType != GX_NONE;
  const float red = skinned || diag < 6.f ? -r : r;
  const auto emit = [&](unsigned a, unsigned bIndex, unsigned c) {
    if (triangles->size() < webgpu::rtgi::LiveTriangleLimit && positions[a] != positions[bIndex] &&
        positions[a] != positions[c] && positions[bIndex] != positions[c])
      triangles->push_back({positions[a], red, positions[bIndex], g, positions[c], b});
  };
  switch (primitive) {
  case GX_TRIANGLES:
    for (unsigned i = 0; i + 2 < count; i += 3) emit(i, i+1, i+2);
    break;
  case GX_QUADS:
    for (unsigned i = 0; i + 3 < count; i += 4) {
      emit(i, i+1, i+2);
      emit(i, i+2, i+3);
    }
    break;
  case GX_TRIANGLESTRIP:
    for (unsigned i = 2; i < count; ++i) emit(i-2, i-1, i);
    break;
  case GX_TRIANGLEFAN:
    for (unsigned i = 2; i < count; ++i) emit(0, i-1, i);
    break;
  default: break;
  }
}

bool native_scene_enabled() noexcept {
  AuroraFrameRateMode mode;
  uint32_t fixed, cap;
  get_frame_rate(mode, fixed, cap);
  return mode == AURORA_FRAME_RATE_UNCAPPED;
}
bool native_scene_capturing() noexcept {
  return native_scene_enabled() && gfx::presentation::capture_allowed();
}
void begin_native_scene() noexcept {
  static const bool mvDebug = std::getenv("SIN_MV_DEBUG") != nullptr;
  if (mvDebug && ++mvFrames % 60 == 0) {
    std::fprintf(stderr, "[mv] draws=%llu key_hits=%llu matched=%llu prev_keys=%zu cur_keys=%zu verts matched=%llu unmatched=%llu moved=%llu maxndc=%.4f chunkmiss=%llu/%llu/%llu/%llu loose=%llu\n",
                 (unsigned long long)mvCalls, (unsigned long long)mvKeyHits, (unsigned long long)mvMatched,
                 previousVelocity.size(), currentVelocity.size(), (unsigned long long)mvVertsMatched, (unsigned long long)mvVertsUnmatched, (unsigned long long)mvVertsMoved, mvMaxNdc,
                 (unsigned long long)mvChunkMiss[0], (unsigned long long)mvChunkMiss[1], (unsigned long long)mvChunkMiss[2],
                 (unsigned long long)mvChunkMiss[3], (unsigned long long)mvLooseHits);
    mvLooseHits = 0;
    std::fill(std::begin(mvChunkMiss), std::end(mvChunkMiss), 0ull);
    mvCalls = mvKeyHits = mvMatched = mvVertsMatched = mvVertsUnmatched = mvVertsMoved = 0; mvMaxNdc = 0.f;
  }
  recordingVelocity = matchedVelocity = nullptr;
  previousVelocity.swap(currentVelocity);
  currentVelocity.clear();
  previousLoose.swap(currentLoose);
  currentLoose.clear();
  current.clear();
  history.clear();
  safe = true;
  rejected = 0;
  captureMs = 0;
  geometryMs = 0;
  for (size_t i = 0; i < previous.size(); ++i) {
    previous[i].used = false;
    history[previous[i].key].push_back(i);
  }
}
void discard_native_scene() noexcept {
  safe = false;
  current.clear();
}

bool capture_scene_vertices(Draw& draw, const ShaderConfig& config, const uint8_t* vertices, uint16_t count,
                            const Mat4x4<float>& projection) {
  const auto started = profileCapture ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  auto& key = draw.hasher;
  const auto& posAttr = config.attrs[GX_VA_POS];
  const auto& nrmAttr = config.attrs[GX_VA_NRM];
  const auto indexed = [](const auto& a) { return a.attrType == GX_INDEX8 || a.attrType == GX_INDEX16; };
  const bool cacheable = indexed(posAttr) && (indexed(nrmAttr) || nrmAttr.attrType == GX_NONE);
  const bool decodedChunk = g_decoded.valid && g_decoded.vertices == vertices && g_decoded.count == count &&
                            g_decoded.config == &config && g_decodedPositions && g_decodedPositions->size() >= count;

  // Active texcoord attributes (offset, byte size), resolved once per chunk instead of per vertex.
  struct TexBytes {
    uint32_t offset, bytes;
  };
  std::array<TexBytes, GX_VA_TEX7 - GX_VA_TEX0 + 1> texAttrs;
  unsigned texCount = 0;
  for (unsigned t = GX_VA_TEX0; t <= GX_VA_TEX7; ++t) {
    const auto& a = config.attrs[t];
    if (a.attrType == GX_NONE)
      continue;
    const unsigned bytes = a.attrType == GX_INDEX8    ? 1
                           : a.attrType == GX_INDEX16 ? 2
                                                      : a.cnt * (a.compType == GX_F32                           ? 4
                                                                 : a.compType == GX_S16 || a.compType == GX_U16 ? 2
                                                                                                                : 1);
    texAttrs[texCount++] = {static_cast<uint32_t>(a.offset), bytes};
  }
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t* vertex = vertices + size_t(i) * config.vtxStride;
    for (unsigned t = 0; t < texCount; ++t) {
      // Same value as memcpy of `bytes` bytes into a zeroed little-endian u64 (fixed-size loads inline).
      const uint8_t* src = vertex + texAttrs[t].offset;
      uint64_t topology = 0;
      switch (texAttrs[t].bytes) {
      case 1: topology = src[0]; break;
      case 2: { uint16_t v; std::memcpy(&v, src, 2); topology = v; break; }
      case 4: { uint32_t v; std::memcpy(&v, src, 4); topology = v; break; }
      case 8: std::memcpy(&topology, src, 8); break;
      default: std::memcpy(&topology, src, std::min<uint32_t>(texAttrs[t].bytes, 8)); break;
      }
      draw.topology = (draw.topology ^ topology) * 1099511628211ull;
    }
    uint32_t matrix = g_gxState.currentPnMtx;
    if (config.attrs[GX_VA_PNMTXIDX].attrType != GX_NONE)
      matrix = (vertex[config.attrs[GX_VA_PNMTXIDX].offset] & 63u) / 3u;
    if (matrix >= MaxPnMtx) {
      ++rejected;
      return false;
    }
    uint64_t vertexKey = 0;
    if (cacheable) {
      const uint32_t pi = scalar_bits(vertex + posAttr.offset, posAttr.attrType == GX_INDEX8 ? 1 : 2, false);
      const uint32_t ni = nrmAttr.attrType == GX_NONE
                              ? 0
                              : scalar_bits(vertex + nrmAttr.offset, nrmAttr.attrType == GX_INDEX8 ? 1 : 2, false);
      vertexKey = (uint64_t(matrix) << 32) | (uint64_t(pi) << 16) | ni;
      if (const uint32_t* found = vertexCache.find(vertexKey)) {
        for (unsigned r = 0; r < 3; ++r)
          draw.center[r] += draw.pose[*found].pos[r];
        draw.vertexPoses.push_back(*found);
        continue;
      }
    }
    float p[3]{}, n[3]{1.f, 0.f, 0.f};
    // Reuse the world position record_ray_trace_geometry decoded for this exact chunk (bit-identical:
    // same attribute decode and transform); translucent draws need the local position for their key.
    const bool reuse = decodedChunk && !draw.translucent;
    if ((!reuse && !attribute(config, vertex, GX_VA_POS, p, 3)) || !attribute(config, vertex, GX_VA_NRM, n, 3)) {
      ++rejected;
      return false;
    }
    // Emitters can replace particles without changing their count, UVs or
    // material. Require the same local geometry before borrowing a pose.
    if (draw.translucent)
      key.update(p, sizeof(p));
    Pose pose;
    if (reuse)
      pose.pos = (*g_decodedPositions)[i];
    else
      pose.pos = transform(g_gxState.pnMtx[matrix].pos, p, 1.f);
    pose.normal = transform(g_gxState.pnMtx[matrix].nrm, n, 0.f);
    for (unsigned r = 0; r < 3; ++r)
      if (!finite(pose.pos[r]) || std::abs(pose.pos[r]) > 1.e9f || !finite(pose.normal[r])) {
        ++rejected;
        return false;
      }
    const std::array<Vec4<float>, 4> rows{projection.m0, projection.m1, projection.m2, projection.m3};
    for (unsigned r = 0; r < 4; ++r) {
      pose.clip[r] = rows[r][0] * pose.pos[0] + rows[r][1] * pose.pos[1] + rows[r][2] * pose.pos[2] + rows[r][3];
      if (!finite(pose.clip[r])) {
        ++rejected;
        return false;
      }
    }
    for (unsigned r = 0; r < 3; ++r)
      draw.center[r] += pose.pos[r];
    const uint32_t poseIndex = static_cast<uint32_t>(draw.pose.size());
    if (cacheable)
      vertexCache.insert(vertexKey, poseIndex);
    draw.vertexPoses.push_back(poseIndex);
    draw.pose.push_back(pose);
  }
  if (profileCapture)
    captureMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
  return true;
}
void begin_velocity_frame() noexcept {
  captureVelocity.store(webgpu::upscale::settings().mode == AURORA_UPSCALER_DLSS && webgpu::dlss::ready(), std::memory_order_relaxed);
}

bool velocity_capture_enabled() noexcept {
  return captureVelocity.load(std::memory_order_relaxed);
}

// First and subsequent primitive chunks use the same GX batch. The CPU keeps
// their topology separately so a changed chunk never borrows unrelated vertices.
static HashType velocity_topology(const ShaderConfig& config, GXPrimitive prim,
                                  const uint8_t* vertices, uint16_t count) {
  Hasher hash;
  hash.update(prim);
  hash.update(count);
  for (auto attr : {GX_VA_POS, GX_VA_TEX0}) {
    const auto& a = config.attrs[attr];
    unsigned bytes = a.attrType == GX_INDEX8 ? 1 : a.attrType == GX_INDEX16 ? 2 : 0;
    if (attr == GX_VA_TEX0 && a.attrType == GX_DIRECT)
      bytes = a.cnt * (a.compType == GX_F32 ? 4 : a.compType == GX_S16 || a.compType == GX_U16 ? 2 : 1);
    if (!bytes) continue;
    // Gather the per-vertex slices and hash them in one update: the same byte stream (and
    // digest) as one streaming update per vertex, without that call's fixed cost per vertex.
    thread_local std::vector<uint8_t> slices;
    slices.resize(size_t(count) * bytes);
    uint8_t* out = slices.data();
    for (unsigned i = 0; i < count; ++i, out += bytes)
      std::memcpy(out, vertices + size_t(i) * config.vtxStride + a.offset, bytes);
    hash.update(slices.data(), slices.size());
  }
  return hash.digest();
}

struct ClipHistory { std::array<float,4> older, before, current; };

static uint32_t velocity_chunk(const ShaderConfig& config, const uint8_t* vertices, uint16_t count,
                               HashType topology, uint32_t base, bool first) {
  if (!recordingVelocity) return 0;
  auto& draw = *recordingVelocity;
  const auto offset = draw.clip.size(), chunk = draw.topology.size();
  topology = xxh3_hash(offset, topology);
  draw.topology.push_back(topology);
  const bool match = matchedVelocity && chunk < matchedVelocity->topology.size() &&
                     matchedVelocity->topology[chunk] == topology &&
                     offset + count <= matchedVelocity->clip.size();
  if (matchedVelocity && !match) {
    if (chunk >= matchedVelocity->topology.size()) ++mvChunkMiss[0];
    else if (matchedVelocity->topology[chunk] != topology) ++mvChunkMiss[chunk == 0 ? 1 : 2];
    else ++mvChunkMiss[3];
  }
  draw.clip.resize(offset + count);
  draw.prior.resize(offset + count);
  const auto& idx = config.attrs[GX_VA_PNMTXIDX];
  for (unsigned i = 0; i < count; ++i) {
    const auto* v = vertices + size_t(i)*config.vtxStride;
    unsigned matrix = idx.attrType == GX_NONE ? g_gxState.currentPnMtx : (v[idx.offset] & 63u) / 3u;
    float local[3]{};
    if (matrix >= MaxPnMtx || !attribute(config, v, GX_VA_POS, local, 3)) {
      draw.topology.back() = 0;
      recordingVelocity = nullptr;
      return 0;
    }
    const auto eye = transform(g_gxState.pnMtx[matrix].pos, local, 1.f);
    auto& clip = draw.clip[offset+i];
    const auto project = [&](const auto& r) { return r[0]*eye[0]+r[1]*eye[1]+r[2]*eye[2]+r[3]; };
    clip = {project(velocityProjection.m0), project(velocityProjection.m1),
            project(velocityProjection.m2), project(velocityProjection.m3)};
    draw.prior[offset+i] = match ? matchedVelocity->clip[offset+i] : clip;
    if (match) {
      ++mvVertsMatched;
      const auto& o = draw.prior[offset+i];
      if (o[3] > 0.f && clip[3] > 0.f) {
        const float d = std::abs(o[0]/o[3] - clip[0]/clip[3]) + std::abs(o[1]/o[3] - clip[1]/clip[3]);
        mvVertsMoved += d > 1e-5f;
        mvMaxNdc = std::max(mvMaxNdc, d);
      }
    } else ++mvVertsUnmatched;
  }
  if (!matchedVelocity || (!first && !base)) return 0;
  const auto end = first ? UINT32_MAX : (base & 0x7fffffffu)*4 + offset*sizeof(ClipHistory);
  const auto range = gfx::reserve_scene_storage(count*sizeof(ClipHistory), static_cast<uint32_t>(end));
  if (!range.size) return 0;
  auto* dst = gfx::scene_storage_data(range);
  for (unsigned i = 0; i < count; ++i) {
    const auto j = offset+i;
    const ClipHistory vertex{match ? matchedVelocity->prior[j] : draw.clip[j], draw.prior[j], draw.clip[j]};
    std::memcpy(dst + i*sizeof(vertex), &vertex, sizeof(vertex));
  }
  return first ? 0x80000000u | (range.offset / 4) : base;
}

void append_velocity_chunk(const ShaderConfig& config, GXPrimitive prim, const uint8_t* vertices,
                           uint16_t count, uint32_t& base) {
  if (recordingVelocity)
    base = velocity_chunk(config, vertices, count, velocity_topology(config, prim, vertices, count), base, false);
}

void end_velocity_batch() { recordingVelocity = matchedVelocity = nullptr; }

// Mean of the first vertices' CLR0 (rgba 0..1); false when the draw has no vertex colour.
static bool average_vertex_color(const ShaderConfig& config, const uint8_t* vertices, uint16_t count, float out[4]) {
  const auto& a = config.attrs[GX_VA_CLR0];
  if (a.attrType == GX_NONE) return false;
  const unsigned sizes[] = {2, 3, 4, 2, 3, 4}; // RGB565, RGB8, RGBX8, RGBA4, RGBA6, RGBA8
  if (a.compType > 5) return false;
  const unsigned bytes = sizes[a.compType];
  float sum[4]{};
  const unsigned n = std::min<unsigned>(count, 16);
  for (unsigned i = 0; i < n; ++i) {
    const uint8_t* p = vertices + size_t(i) * config.vtxStride + a.offset;
    if (a.attrType == GX_INDEX8 || a.attrType == GX_INDEX16) {
      const uint32_t index = a.attrType == GX_INDEX8 ? p[0] : uint32_t(p[0] << 8 | p[1]);
      const auto& array = g_gxState.arrays[GX_VA_CLR0];
      if (!array.data || uint64_t(index) * a.stride + bytes > array.size) return false;
      p = static_cast<const uint8_t*>(array.data) + size_t(index) * a.stride;
    }
    float c[4]{1.f, 1.f, 1.f, 1.f};
    switch (a.compType) {
    case 0: { const unsigned v = p[0] << 8 | p[1]; c[0] = (v >> 11) / 31.f; c[1] = ((v >> 5) & 63) / 63.f; c[2] = (v & 31) / 31.f; break; }
    case 1: case 2: c[0] = p[0] / 255.f; c[1] = p[1] / 255.f; c[2] = p[2] / 255.f; break;
    case 3: { const unsigned v = p[0] << 8 | p[1]; c[0] = (v >> 12) / 15.f; c[1] = ((v >> 8) & 15) / 15.f; c[2] = ((v >> 4) & 15) / 15.f; c[3] = (v & 15) / 15.f; break; }
    case 4: { const unsigned v = p[0] << 16 | p[1] << 8 | p[2]; c[0] = (v >> 18) / 63.f; c[1] = ((v >> 12) & 63) / 63.f; c[2] = ((v >> 6) & 63) / 63.f; c[3] = (v & 63) / 63.f; break; }
    default: c[0] = p[0] / 255.f; c[1] = p[1] / 255.f; c[2] = p[2] / 255.f; c[3] = p[3] / 255.f; break;
    }
    for (unsigned k = 0; k < 4; ++k) sum[k] += c[k];
  }
  for (unsigned k = 0; k < 4; ++k) out[k] = sum[k] / float(n);
  return true;
}

// Evaluates the TEV colour combiners once with averaged inputs (texture means, mean vertex or material
// colour, konst and register colours): the typical colour this draw puts on screen. Returns rgb and the
// mean texture coverage in [3].
static std::array<float, 4> estimate_tev_color(const ShaderConfig& config, const uint8_t* vertices, uint16_t count) {
  using V = std::array<float, 3>;
  float vertex[4]{1.f, 1.f, 1.f, 1.f};
  const auto& channel = config.colorChannels[0];
  V ras{1.f, 1.f, 1.f};
  float rasA = 1.f;
  if (channel.matSrc == GX_SRC_VTX && average_vertex_color(config, vertices, count, vertex)) {
    ras = {vertex[0], vertex[1], vertex[2]};
    rasA = vertex[3];
  } else {
    const auto& m = g_gxState.colorChannelState[0].matColor;
    ras = {m[0], m[1], m[2]};
    rasA = m[3];
  }
  std::array<V, 4> regs{};
  for (unsigned r = 0; r < 4; ++r) regs[r] = {g_gxState.colorRegs[r][0], g_gxState.colorRegs[r][1], g_gxState.colorRegs[r][2]};
  std::array<float, 4> regA{};
  for (unsigned r = 0; r < 4; ++r) regA[r] = g_gxState.colorRegs[r][3];
  float coverage = 1.f;
  const unsigned stages = std::min<unsigned>(config.tevStageCount, MaxTevStages);
  for (unsigned s = 0; s < stages; ++s) {
    const auto& st = config.tevStages[s];
    V tex{1.f, 1.f, 1.f};
    float texA = 1.f;
    if (st.texMapId != GX_TEXMAP_NULL && st.texMapId < GX_MAX_TEXMAP) {
      if (const auto& bind = g_gxState.textures[st.texMapId]; bind && bind.ref && bind.ref->hasAverageColor) {
        tex = {bind.ref->averageColor[0], bind.ref->averageColor[1], bind.ref->averageColor[2]};
        texA = bind.ref->averageColor[3];
      }
      coverage = std::min(coverage, texA);
    }
    const auto konst = [&]() -> V {
      const unsigned sel = st.kcSel;
      if (sel <= GX_TEV_KCSEL_1_8) { const float f = (8 - sel) / 8.f; return {f, f, f}; }
      if (sel >= GX_TEV_KCSEL_K0 && sel <= GX_TEV_KCSEL_K3) {
        const auto& k = g_gxState.kcolors[sel - GX_TEV_KCSEL_K0];
        return {k[0], k[1], k[2]};
      }
      if (sel >= GX_TEV_KCSEL_K0_R && sel <= GX_TEV_KCSEL_K3_A) {
        const unsigned rel = sel - GX_TEV_KCSEL_K0_R, comp = rel / 4, which = rel % 4;
        const float f = g_gxState.kcolors[which][comp];
        return {f, f, f};
      }
      return {0.f, 0.f, 0.f};
    };
    const auto arg = [&](GXTevColorArg a) -> V {
      switch (a) {
      case GX_CC_CPREV: return regs[0];
      case GX_CC_APREV: return {regA[0], regA[0], regA[0]};
      case GX_CC_C0: return regs[1];
      case GX_CC_A0: return {regA[1], regA[1], regA[1]};
      case GX_CC_C1: return regs[2];
      case GX_CC_A1: return {regA[2], regA[2], regA[2]};
      case GX_CC_C2: return regs[3];
      case GX_CC_A2: return {regA[3], regA[3], regA[3]};
      case GX_CC_TEXC: return tex;
      case GX_CC_TEXA: return {texA, texA, texA};
      case GX_CC_RASC: return ras;
      case GX_CC_RASA: return {rasA, rasA, rasA};
      case GX_CC_ONE: return {1.f, 1.f, 1.f};
      case GX_CC_HALF: return {0.5f, 0.5f, 0.5f};
      case GX_CC_KONST: return konst();
      default: return {0.f, 0.f, 0.f};
      }
    };
    const V a = arg(st.colorPass.a), b = arg(st.colorPass.b), c = arg(st.colorPass.c), d = arg(st.colorPass.d);
    const float bias = st.colorOp.bias == GX_TB_ADDHALF ? 0.5f : st.colorOp.bias == GX_TB_SUBHALF ? -0.5f : 0.f;
    const float scale = st.colorOp.scale == GX_CS_SCALE_2 ? 2.f : st.colorOp.scale == GX_CS_SCALE_4 ? 4.f
                      : st.colorOp.scale == GX_CS_DIVIDE_2 ? 0.5f : 1.f;
    V out{};
    for (unsigned k = 0; k < 3; ++k) {
      const float blend = (1.f - c[k]) * a[k] + c[k] * b[k];
      const float v = (st.colorOp.op == GX_TEV_SUB ? d[k] - blend : d[k] + blend) + bias;
      out[k] = st.colorOp.clamp ? std::clamp(v * scale, 0.f, 1.f) : v * scale;
    }
    const unsigned reg = std::min<unsigned>(st.colorOp.outReg, 3u);
    regs[reg] = out;
  }
  const auto& last = stages ? regs[std::min<unsigned>(config.tevStages[stages - 1].colorOp.outReg, 3u)] : ras;
  return {last[0], last[1], last[2], coverage};
}

bool is_shadow_decal(const ShaderConfig& config, const uint8_t* vertices, uint16_t count) noexcept {
  if (!vertices || !count || config.vtxStride == 0) return false;
  const auto c = estimate_tev_color(config, vertices, count);
  if (std::max({c[0], c[1], c[2]}) < 0.1f && c[3] > 0.02f) return true;
  // Projected silhouette shadow: one stage of (render-to-texture silhouette) x (grey vertex colour).
  if (config.tevStageCount != 1) return false;
  const auto& st = config.tevStages[0];
  if (st.colorPass.a != GX_CC_ZERO || st.colorPass.b != GX_CC_TEXC || st.colorPass.c != GX_CC_RASC ||
      st.colorPass.d != GX_CC_ZERO || st.texMapId >= GX_MAX_TEXMAP || st.colorOp.op != GX_TEV_ADD ||
      st.colorOp.bias != GX_TB_ZERO || st.colorOp.scale != GX_CS_SCALE_1)
    return false;
  const auto& bind = g_gxState.textures[st.texMapId];
  if (!bind || !bind.ref || bind.ref->gxFormat != gfx::InvalidTextureFormat) return false;
  float vertex[4]{};
  if (!average_vertex_color(config, vertices, count, vertex)) return false;
  // A shadow tint is a dark neutral grey. White/bright vertex colour over an EFB copy is a backdrop or
  // composite layer (the title/menu sky), which must keep drawing.
  const float hi = std::max({vertex[0], vertex[1], vertex[2]}), lo = std::min({vertex[0], vertex[1], vertex[2]});
  return hi - lo < 0.08f && hi < 0.6f;
}

void record_emissive_light(const ShaderConfig& config, GXPrimitive prim, const uint8_t* vertices, uint16_t count) noexcept {
  if (!vertices || count < 3 || config.vtxStride == 0) return;
  const auto estimate = estimate_tev_color(config, vertices, count);
  const std::array<float, 3> tint{estimate[0], estimate[1], estimate[2]};
  const float coverage = estimate[3];
  const float peak = std::max({tint[0], tint[1], tint[2]});
  if (peak < 0.04f) return;
  const float luma = 0.2126f * tint[0] + 0.7152f * tint[1] + 0.0722f * tint[2];
  // Quads (or triangles) are individual sprites; a long strip is one ribbon (laser, trail).
  const unsigned group = prim == GX_QUADS ? 4u : prim == GX_TRIANGLES ? 3u : count;
  const unsigned sprites = std::min(8u, std::max(1u, count / group));
  const unsigned stride = std::max(1u, (count / group) / sprites);
  const auto& idx = config.attrs[GX_VA_PNMTXIDX];
  for (unsigned s = 0; s < sprites; ++s) {
    const unsigned first = s * stride * group;
    const unsigned n = std::min<unsigned>(group, count - first);
    float lo[3]{1e30f, 1e30f, 1e30f}, hi[3]{-1e30f, -1e30f, -1e30f};
    bool ok = n >= 3;
    for (unsigned v = 0; v < n && ok; ++v) {
      const uint8_t* vertex = vertices + size_t(first + v) * config.vtxStride;
      const unsigned matrix = idx.attrType == GX_NONE ? g_gxState.currentPnMtx : (vertex[idx.offset] & 63u) / 3u;
      float local[3]{};
      if (matrix >= MaxPnMtx || !attribute(config, vertex, GX_VA_POS, local, 3)) { ok = false; break; }
      const auto eye = transform(g_gxState.pnMtx[matrix].pos, local, 1.f);
      for (unsigned k = 0; k < 3; ++k) {
        if (!std::isfinite(eye[k])) ok = false;
        lo[k] = std::min(lo[k], eye[k]);
        hi[k] = std::max(hi[k], eye[k]);
      }
    }
    if (!ok) continue;
    webgpu::scene_fx::PointLight light;
    float extent = 0.f;
    for (unsigned k = 0; k < 3; ++k) {
      light.position[k] = 0.5f * (lo[k] + hi[k]);
      extent = std::max(extent, hi[k] - lo[k]);
    }
    if (light.position[2] >= -0.1f || extent <= 0.f) continue; // behind the camera
    // Only compact glows are light sources (shots, muzzle flashes, sparks, explosion cores). Large
    // additive planes are light shafts, caustics or screen overlays and already are "light".
    if (extent > 10.f) continue;
    for (unsigned k = 0; k < 3; ++k) light.color[k] = tint[k] / peak;
    light.radius = std::clamp(extent * 5.f, 1.5f, 40.f);
    // Particle clouds (many sprites in one draw) share their energy.
    const float share = 1.f / std::sqrt(float(std::max(1u, count / group)));
    light.intensity = std::clamp(luma / peak * (0.5f + 0.5f * coverage) * share, 0.05f, 1.f);
    if (static const bool debug = std::getenv("SIN_FX_DEBUG") != nullptr; debug) {
      static uint64_t n = 0;
      if (++n % 4000 == 0)
        std::fprintf(stderr, "[fx-light] extent=%.2f z=%.1f radius=%.1f intensity=%.2f color=%.2f,%.2f,%.2f sprites=%u\n",
                     extent, light.position[2], light.radius, light.intensity, light.color[0], light.color[1],
                     light.color[2], count / group);
    }
    gfx::note_emissive_light(light);
  }
}

uint32_t record_previous_clip(const ShaderConfig& config, GXPrimitive prim, const uint8_t* vertices,
                              uint16_t count, const Mat4x4<float>& projection, HashType material) {
  if (!vertices || !count) return 0;
  const auto topology = velocity_topology(config, prim, vertices, count);
  Hasher key;
  key.update(config);
  key.update(g_gxState.projType);
  key.update(topology);
  const auto& vp = g_gxState.renderViewport;
  const std::array viewport{vp.left, vp.top, vp.width, vp.height};
  key.update(viewport.data(), sizeof(viewport));
  // Geometry-only key: vertex layout and index stream. Material and TEV/fog state can alternate per frame
  // for the same mesh (flash and effect variants), which the full key treats as a different draw.
  Hasher looseKey;
  looseKey.update(config.attrs);
  looseKey.update(config.vtxStride);
  looseKey.update(g_gxState.projType);
  looseKey.update(topology);
  looseKey.update(viewport.data(), sizeof(viewport));
  const auto loose = looseKey.digest();
  key.update(material);
  // No vertex-array address in the key: CPU-skinned meshes double-buffer their position arrays, so the
  // address alternates every frame and the draw would never match its previous pose (zero motion on
  // animated characters). Identical index streams with the same material are told apart by nearest center.
  const auto identity = key.digest();
  auto& bucket = currentVelocity[identity];
  currentLoose[loose].emplace_back(identity, static_cast<uint32_t>(bucket.size()));
  auto& now = bucket.emplace_back();
  const auto& idx = config.attrs[GX_VA_PNMTXIDX];
  const unsigned matrix = idx.attrType == GX_NONE ? g_gxState.currentPnMtx : (vertices[idx.offset] & 63u) / 3u;
  float local[3]{};
  if (matrix >= MaxPnMtx || !attribute(config, vertices, GX_VA_POS, local, 3)) return 0;
  now.center = transform(g_gxState.pnMtx[matrix].pos, local, 1.f);
  const auto hits = previousVelocity.find(identity);
  ++mvCalls;
  mvKeyHits += hits != previousVelocity.end();
  float nearest = 1500.f * 1500.f;
  if (hits != previousVelocity.end()) for (auto& old : hits->second) {
    if (old.used || old.clip.empty()) continue;
    float distance = 0.f;
    for (unsigned i = 0; i < 3; ++i) {
      const auto delta = now.center[i] - old.center[i];
      distance += delta * delta;
    }
    if (distance < nearest) { matchedVelocity = &old; nearest = distance; }
  }
  if (!matchedVelocity) {
    if (const auto candidates = previousLoose.find(loose); candidates != previousLoose.end()) {
      // Without the material the key is weaker, so only accept a nearby previous copy.
      nearest = 200.f * 200.f;
      for (const auto& [oldIdentity, index] : candidates->second) {
        const auto bucketIt = previousVelocity.find(oldIdentity);
        if (bucketIt == previousVelocity.end() || index >= bucketIt->second.size()) continue;
        auto& old = bucketIt->second[index];
        if (old.used || old.clip.empty()) continue;
        float distance = 0.f;
        for (unsigned i = 0; i < 3; ++i) {
          const auto delta = now.center[i] - old.center[i];
          distance += delta * delta;
        }
        if (distance < nearest) { matchedVelocity = &old; nearest = distance; }
      }
      mvLooseHits += matchedVelocity != nullptr;
    }
  }
  if (static const bool mvDebug = std::getenv("SIN_MV_DEBUG") != nullptr; mvDebug && !matchedVelocity && mvFrames % 300 == 299) {
    static uint64_t lastFrame = 0; static int printed = 0;
    if (lastFrame != mvFrames) { lastFrame = mvFrames; printed = 0; }
    if (printed++ < 12)
      std::fprintf(stderr, "[mv-miss] n=%u prim=%d pos=%d/%d tex0=%d pnidx=%d keyhit=%d loosehit=%d center=%.0f,%.0f,%.0f vp=%.0fx%.0f\n",
                   unsigned(count), int(prim), int(config.attrs[GX_VA_POS].attrType), int(config.attrs[GX_VA_POS].compType),
                   int(config.attrs[GX_VA_TEX0].attrType), int(config.attrs[GX_VA_PNMTXIDX].attrType),
                   int(hits != previousVelocity.end()), int(previousLoose.contains(loose)), now.center[0], now.center[1],
                   now.center[2], vp.width, vp.height);
  }
  if (matchedVelocity) {
    ++mvMatched;
    matchedVelocity->used = true;
    now.clip.reserve(matchedVelocity->clip.size());
    now.prior.reserve(matchedVelocity->clip.size());
  }
  recordingVelocity = &now;
  velocityProjection = projection;
  return velocity_chunk(config, vertices, count, topology, 0, true);
}

NativeSceneDraw* record_native_scene(const ShaderConfig& config, GXPrimitive prim, const uint8_t* vertices,
                                     uint16_t count, const Mat4x4<float>& projection, HashType material,
                                     bool translucent) noexcept {
  if (!safe || !count || !native_scene_capturing())
    return {};
  if (!vertices || config.vtxStride == 0) {
    ++rejected;
    discard_native_scene();
    return {};
  }
  Draw draw;
  draw.translucent = translucent;
  vertexCache.reset();
  if (!recycled.empty()) {
    draw.pose = std::move(recycled.back().pose);
    draw.vertexPoses = std::move(recycled.back().vertexPoses);
    draw.joins = std::move(recycled.back().joins);
    recycled.pop_back();
    draw.pose.clear();
    draw.vertexPoses.clear();
    draw.joins.clear();
  }
  draw.projection = projection;
  draw.output = std::make_shared<NativeSceneDraw>();
  auto& key = draw.hasher;
  key.update(config);
  key.update(prim);
  key.update(material);
  const auto& viewport = g_gxState.logicalViewport;
  const std::array camera{viewport.left, viewport.top, viewport.width, viewport.height, viewport.znear, viewport.zfar};
  draw.camera = xxh3_hash_s(camera.data(), sizeof(camera), xxh3_hash_s(&projection, sizeof(projection)));
  key.update(draw.camera);
  if (!capture_scene_vertices(draw, config, vertices, count, projection)) {
    discard_native_scene();
    return {};
  }
  auto* result = draw.output.get();
  current.push_back(std::move(draw));
  return result;
}
void append_native_scene(const ShaderConfig& config, const uint8_t* vertices, uint16_t count) noexcept {
  if (current.empty() || !native_scene_capturing())
    return;
  if (!capture_scene_vertices(current.back(), config, vertices, count, current.back().projection))
    discard_native_scene();
}

std::vector<std::shared_ptr<NativeSceneDraw>> retain_native_scene() {
  std::vector<std::shared_ptr<NativeSceneDraw>> owners;
  for (const auto& draw : previous)
    owners.push_back(draw.output);
  return owners;
}

// Identical draws (same mesh, material and camera; e.g. every enemy's harpoon rope) are told apart by
// nearest center. When one leaves or appears, the nearest old copy can belong to another object, and the
// interpolated frames then blend between two objects' poses: long stretched slabs for one frame. Accept a
// previous draw only if its vertices keep their layout around the center: the squared residual over the
// mean squared radius is 2(1 - cos t) for a rotation by t, so 0.27 allows about 30 degrees (or ~1.5x
// scale) per guest frame, far beyond real motion, while differently oriented copies fail.
bool same_shape(const Draw& old, const Draw& now) noexcept {
  // Per vertex as well: one vertex pulled from another object's place passes the average.
  static std::vector<std::pair<double, double>> perVertex;  // (residual, radius), seal thread only
  perVertex.resize(now.pose.size());
  double residual = 0, extent = 0;
  for (size_t v = 0; v < now.pose.size(); ++v) {
    double res = 0, rad = 0;
    for (unsigned r = 0; r < 3; ++r) {
      const double a = now.pose[v].pos[r] - now.center[r];
      const double b = old.pose[v].pos[r] - old.center[r];
      res += (a - b) * (a - b);
      rad += 0.5 * (a * a + b * b);
    }
    perVertex[v] = {res, rad};
    residual += res;
    extent += rad;
  }
  const double n = double(now.pose.size());
  if (residual > 0.27 * extent + 1e-6 * n) return false;
  const double meanRadius = n > 0 ? extent / n : 0;
  for (const auto& [res, rad] : perVertex)
    if (res > 0.27 * (rad + meanRadius) + 1e-6) return false;
  return true;
}

bool seal_native_scene() noexcept {
  const auto started = std::chrono::steady_clock::now();
  size_t shapeRejected = 0;
  if (current.empty()) {
    previous.clear();
    return false;
  }
  if (!native_scene_capturing() || !safe || !frame_interpolation_replay_safe()) {
    previous.clear();
    current.clear();
    return false;
  }
  for (auto& draw : current) {
    for (auto& value : draw.center)
      value /= draw.vertexPoses.size();
    draw.hasher.update(draw.vertexPoses.size());
    draw.hasher.update(draw.topology);
    draw.hasher.update(draw.vertexPoses.data(), draw.vertexPoses.size() * sizeof(uint32_t));
    draw.key = draw.hasher.digest();
    size_t best = SIZE_MAX;
    float distance = 1500.f * 1500.f;
    if (const auto it = history.find(draw.key); it != history.end()) {
      // Nearest first; the first previous copy with the same shape wins (usually the first checked).
      static std::vector<std::pair<float, size_t>> candidates;
      candidates.clear();
      for (size_t index : it->second) {
        const auto& old = previous[index];
        if (old.used || old.pose.size() != draw.pose.size())
          continue;
        float d = 0;
        for (unsigned r = 0; r < 3; ++r) {
          const float delta = old.center[r] - draw.center[r];
          d += delta * delta;
        }
        if (d < distance)
          candidates.emplace_back(d, index);
      }
      std::sort(candidates.begin(), candidates.end());
      for (const auto& [d, index] : candidates) {
        if (same_shape(previous[index], draw)) {
          best = index;
          distance = d;
          break;
        }
        ++shapeRejected;
      }
    }
    draw.previousIndex = best;
    if (best != SIZE_MAX) {
      previous[best].used = true;
      draw.matched = true;
    }
  }
  const auto tMatch = std::chrono::steady_clock::now();
  struct Owner {
    size_t draw, vertex;
  };
  // Position welding table: open addressing with 16-byte slots (64-bit key hash, owner index), tagged with a
  // per-seal generation so it is never cleared. The full key is checked against the owner's own pose, so a
  // hash collision can never weld two different positions. Same result as a map keyed by Join.
  struct JoinSlot {
    uint64_t hash;
    uint32_t generation, owner;
  };
  static std::vector<JoinSlot> joinSlots;
  static uint32_t joinGeneration = 0;
  static std::vector<Owner> owners;
  owners.clear();
  size_t totalPoses = 0, totalVertices = 0;
  for (const auto& d : current) {
    totalPoses += d.pose.size();
    totalVertices += d.vertexPoses.size();
  }
  owners.reserve(totalPoses);
  {
    size_t capacity = 1024;
    while (capacity < totalPoses * 2)
      capacity <<= 1;
    if (joinSlots.size() < capacity) {
      joinSlots.assign(capacity, JoinSlot{0, 0, 0});
      joinGeneration = 0;
    }
    if (++joinGeneration == 0) {
      for (auto& slot : joinSlots)
        slot.generation = 0;
      joinGeneration = 1;
    }
  }
  const size_t joinMask = joinSlots.size() - 1;
  auto joinKey = [](const Draw& draw, const Pose& pose) {
    Join j{draw.camera, {}};
    for (unsigned r = 0; r < 3; ++r)
      j.xyz[r] = scene_coordinate(pose.pos[r]);
    return j;
  };
  auto joinHash = [](const Join& j) {
    auto mix = [](uint64_t h) {
      h ^= h >> 33;
      h *= 0xff51afd7ed558ccdull;
      h ^= h >> 33;
      h *= 0xc4ceb9fe1a85ec53ull;
      h ^= h >> 33;
      return h;
    };
    uint64_t h = mix(static_cast<uint64_t>(j.camera) ^ 0x9e3779b97f4a7c15ull);
    for (unsigned r = 0; r < 3; ++r)
      h = mix(h ^ (static_cast<uint64_t>(j.xyz[r]) + 0x9e3779b97f4a7c15ull * (r + 1)));
    return h;
  };
  // Returns {owner index, inserted}.
  auto joinEmplace = [&](const Join& key, uint64_t h, uint32_t ownerIndex) -> std::pair<uint32_t, bool> {
    for (size_t index = h & joinMask;; index = (index + 1) & joinMask) {
      JoinSlot& slot = joinSlots[index];
      if (slot.generation != joinGeneration) {
        slot = {h, joinGeneration, ownerIndex};
        return {ownerIndex, true};
      }
      if (slot.hash == h) {
        const auto& owner = owners[slot.owner];
        if (joinKey(current[owner.draw], current[owner.draw].pose[owner.vertex]) == key)
          return {slot.owner, false};
      }
    }
  };
  // Prefer an established history over a newly visible material piece. Normal
  // discontinuities are intentional at hard edges, so only position is shared.
  for (size_t d = 0; d < current.size(); ++d) {
    current[d].joins.resize(current[d].pose.size());
    // The slot loads miss cache; hash a few poses ahead and prefetch their slots.
    constexpr size_t kPrefetch = 8;
    const size_t poseCount = current[d].pose.size();
    const bool weldable = !current[d].translucent;
    if (weldable)
      for (size_t p = 0; p < std::min(kPrefetch, poseCount); ++p)
        __builtin_prefetch(&joinSlots[joinHash(joinKey(current[d], current[d].pose[p])) & joinMask]);
    for (size_t v = 0; v < poseCount; ++v) {
      if (weldable && v + kPrefetch < poseCount)
        __builtin_prefetch(&joinSlots[joinHash(joinKey(current[d], current[d].pose[v + kPrefetch])) & joinMask]);
      // Coincident translucent vertices can belong to independent particles
      // and layers. Never inherit another layer's previous position.
      if (current[d].translucent) {
        current[d].joins[v] = static_cast<uint32_t>(owners.size());
        owners.push_back({d, v});
        continue;
      }
      const auto key = joinKey(current[d], current[d].pose[v]);
      const auto [joined, inserted] = joinEmplace(key, joinHash(key), static_cast<uint32_t>(owners.size()));
      if (inserted)
        owners.push_back({d, v});
      else if (current[d].matched && !current[owners[joined].draw].matched)
        owners[joined] = {d, v};
      current[d].joins[v] = joined;
    }
  }
  const auto tJoin = std::chrono::steady_clock::now();
  size_t matched = 0, welded = 0, translucent = 0, translucentMatched = 0;
  static size_t shapeRejectedTotal = 0;
  shapeRejectedTotal += shapeRejected;
  const size_t vertices = totalVertices;
  const auto beforePose = [](const Draw& draw, size_t v) -> const Pose& {
    return draw.matched ? previous[draw.previousIndex].pose[v] : draw.pose[v];
  };
  const bool velocity = velocity_capture_enabled();
  struct VelocityPair { ScenePosePair pair; std::array<float,4> older; };
  std::vector<VelocityPair> motionPairs;
  if (velocity) {
    motionPairs.reserve(totalPoses);
    for (auto& draw : current) {
      draw.priorClip.reserve(draw.pose.size());
      for (size_t v = 0; v < draw.pose.size(); ++v)
        draw.priorClip.push_back(beforePose(draw,v).clip);
    }
  }
  auto olderClip = [&](const Draw& draw, size_t v) {
    if (draw.matched && v < previous[draw.previousIndex].priorClip.size())
      return previous[draw.previousIndex].priorClip[v];
    return beforePose(draw, v).clip;
  };
  static std::vector<ScenePosePair> packed;
  packed.clear();
  packed.reserve(totalPoses);
  for (const auto& owner : owners) {
    const auto& draw = current[owner.draw];
    packed.push_back(scene_pair(beforePose(draw, owner.vertex), draw.pose[owner.vertex]));
    if (velocity) motionPairs.push_back({packed.back(), olderClip(draw,owner.vertex)});
  }
  for (auto& draw : current) {
    matched += draw.matched;
    translucent += draw.translucent;
    translucentMatched += draw.translucent && draw.matched;
    for (size_t v = 0; v < draw.pose.size(); ++v) {
      const auto owner = owners[draw.joins[v]];
      const auto& canonical = current[owner.draw];
      Pose before = beforePose(draw, v), now = draw.pose[v];
      const auto& canonicalBefore = beforePose(canonical, owner.vertex);
      const auto& canonicalNow = canonical.pose[owner.vertex];
      // Share the whole endpoint record only when its normals also agree.
      // Hard-edge normals retain independent records with shared positions.
      if (before.normal != canonicalBefore.normal || now.normal != canonicalNow.normal) {
        draw.joins[v] = static_cast<uint32_t>(packed.size());
        packed.push_back(joined_scene_pair(before, now, canonicalBefore, canonicalNow));
        if (velocity) motionPairs.push_back({packed.back(), olderClip(canonical,owner.vertex)});
      }
      welded += &draw != &canonical || v != owner.vertex;
    }
  }
  const auto tPack = std::chrono::steady_clock::now();
  const size_t stride = (velocity ? sizeof(VelocityPair) : sizeof(ScenePosePair)) / sizeof(uint32_t);
  const size_t words = vertices + packed.size() * stride;
  const auto storage = gfx::reserve_scene_storage(words * sizeof(uint32_t));
  if (!storage.size) {
    previous.clear();
    current.clear();
    return false;
  }
  const uint32_t recordBase = storage.offset / 4 + static_cast<uint32_t>(vertices);
  // Written straight into the frame's scene storage (no intermediate copy).
  auto* const upload = reinterpret_cast<uint32_t*>(gfx::scene_storage_data(storage));
  size_t cursor = 0;
  for (auto& draw : current) {
    draw.output->velocity = velocity;
    draw.output->base = storage.offset / 4 + static_cast<uint32_t>(cursor) + 1;
    for (uint32_t pose : draw.vertexPoses)
      upload[cursor++] = recordBase + draw.joins[pose] * stride;
  }
  if (velocity) std::memcpy(upload + vertices, motionPairs.data(), motionPairs.size() * sizeof(VelocityPair));
  else std::memcpy(upload + vertices, packed.data(), packed.size() * sizeof(ScenePosePair));
  if (profileCapture) {
    static double phase[4] = {};
    static uint64_t phaseFrames = 0;
    const auto tEnd = std::chrono::steady_clock::now();
    auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    phase[0] += ms(started, tMatch); phase[1] += ms(tMatch, tJoin); phase[2] += ms(tJoin, tPack); phase[3] += ms(tPack, tEnd);
    if (++phaseFrames % 60 == 0) {
      std::fprintf(stderr, "[native-scene-phase] avg_ms match=%.3f join=%.3f pack=%.3f upload=%.3f words=%zu\n",
                   phase[0] / 60, phase[1] / 60, phase[2] / 60, phase[3] / 60, words);
      for (auto& v : phase) v = 0;
    }
  }
  static uint64_t frames = 0;
  if (++frames % 60 == 0)
    std::fprintf(stderr,
                 "[native-scene] draws=%zu matched=%zu vertices=%zu shared=%zu records=%zu rejected=%u capture=%.3fms "
                 "seal=%.3fms translucent=%zu translucent_matched=%zu shape_rejected=%zu rtgi=%.3fms\n",
                 current.size(), matched, vertices, welded, packed.size(), rejected, captureMs,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count(),
                 translucent, translucentMatched, shapeRejectedTotal, geometryMs);
  recycled.clear();
  for (auto it = previous.rbegin(); it != previous.rend(); ++it)
    recycled.push_back(std::move(*it));
  previous = std::move(current);
  current.clear();
  return true;
}
} // namespace aurora::gx
