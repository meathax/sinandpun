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
#if defined(__SSE2__) || defined(_M_X64)
#include <xmmintrin.h>
#include <emmintrin.h>
#endif
#if defined(__FMA__)
#include <immintrin.h>
#endif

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
absl::flat_hash_map<HashType, std::vector<size_t>> history;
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
// Generation-tagged open-addressed hash table mapping a 64-bit key to the head index of an
// intrusive linked list in VelocityFrame::draws. Reset is O(1) (++generation) with zero frees.
class HashHeadTable {
public:
  void reset() noexcept {
    if (++m_generation == 0) {
      for (auto& slot : m_slots)
        slot.generation = 0;
      m_generation = 1;
    }
    m_used = 0;
  }

  uint32_t find(HashType key) const noexcept {
    for (size_t idx = mix(key) & m_mask;; idx = (idx + 1) & m_mask) {
      const Slot& s = m_slots[idx];
      if (s.generation != m_generation) return UINT32_MAX;
      if (s.key == key) return s.head;
    }
  }

  // Inserts `drawIdx` at the head of `key`'s chain and returns the previous head (or UINT32_MAX).
  uint32_t prepend(HashType key, uint32_t drawIdx) {
    if ((m_used + 1) * 2 > m_slots.size()) grow();
    for (size_t idx = mix(key) & m_mask;; idx = (idx + 1) & m_mask) {
      Slot& s = m_slots[idx];
      if (s.generation != m_generation) {
        s = {key, m_generation, drawIdx};
        ++m_used;
        return UINT32_MAX;
      }
      if (s.key == key) {
        const uint32_t prev = s.head;
        s.head = drawIdx;
        return prev;
      }
    }
  }

  size_t size() const noexcept { return m_used; }

private:
  struct Slot {
    HashType key = 0;
    uint32_t generation = 0;
    uint32_t head = UINT32_MAX;
  };
  static uint64_t mix(uint64_t h) noexcept {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ull;
    h ^= h >> 33;
    return h;
  }
  void grow() {
    std::vector<Slot> old = std::move(m_slots);
    const uint32_t oldGen = m_generation;
    m_slots.assign(old.size() * 2, Slot{});
    m_mask = m_slots.size() - 1;
    m_generation = 1;
    for (const Slot& s : old) {
      if (s.generation != oldGen) continue;
      for (size_t idx = mix(s.key) & m_mask;; idx = (idx + 1) & m_mask) {
        if (m_slots[idx].generation != m_generation) {
          m_slots[idx] = {s.key, m_generation, s.head};
          break;
        }
      }
    }
  }
  std::vector<Slot> m_slots = std::vector<Slot>(4096);
  size_t m_mask = 4095, m_used = 0;
  uint32_t m_generation = 1;
};

struct VelocityDrawMeta {
  uint32_t clipStart = 0;
  uint32_t clipCount = 0;
  uint32_t topoStart = 0;
  uint32_t topoCount = 0;
  uint32_t nextExact = UINT32_MAX;
  uint32_t nextLoose = UINT32_MAX;
  std::array<float, 3> center{};
  bool used = false;
};

// Trivially-copyable append-only vector with uninitialized resize (skips multi-MB memset
// zero-fills on vectors whose elements are immediately overwritten every frame).
template <typename T>
class RawPodVec {
  static_assert(std::is_trivially_copyable_v<T>);
public:
  ~RawPodVec() { std::free(m_data); }
  RawPodVec() noexcept = default;
  RawPodVec(const RawPodVec&) = delete;
  RawPodVec& operator=(const RawPodVec&) = delete;

  T* data() noexcept { return m_data; }
  const T* data() const noexcept { return m_data; }
  size_t size() const noexcept { return m_size; }
  void clear() noexcept { m_size = 0; }
  T& operator[](size_t i) noexcept { return m_data[i]; }
  const T& operator[](size_t i) const noexcept { return m_data[i]; }

  void resize_uninitialized(size_t n) {
    if (n > m_cap) [[unlikely]] {
      size_t next = m_cap ? m_cap * 2 : 1024;
      while (next < n) next *= 2;
      auto* p = static_cast<T*>(std::realloc(m_data, next * sizeof(T)));
      if (!p) std::abort();
      m_data = p;
      m_cap = next;
    }
    m_size = n;
  }

private:
  T* m_data = nullptr;
  size_t m_size = 0;
  size_t m_cap = 0;
};

// Flat per-frame arena for DLSS motion-vector history. Reuses all backing memory across frames
// (zero per-frame heap allocations or hash-node deallocations after warm-up).
struct VelocityFrame {
  std::vector<VelocityDrawMeta> draws;
  RawPodVec<std::array<float, 4>> clips;
  RawPodVec<std::array<float, 4>> priors;
  std::vector<HashType> topologies;
  HashHeadTable exactHead;
  HashHeadTable looseHead;

  void reset() noexcept {
    draws.clear();
    clips.clear();
    priors.clear();
    topologies.clear();
    exactHead.reset();
    looseHead.reset();
  }
};

std::atomic<bool> captureVelocity{false};
VelocityFrame velFrames[2];
unsigned velCurIdx = 0;
inline VelocityFrame& curr_vel() noexcept { return velFrames[velCurIdx]; }
inline VelocityFrame& prev_vel() noexcept { return velFrames[velCurIdx ^ 1u]; }
uint32_t recordingVelocityIdx = UINT32_MAX;
uint32_t matchedVelocityIdx = UINT32_MAX;
Mat4x4<float> velocityProjection;

constexpr uint8_t kRowToPnMtx[64] = {
    0,  0,  0,  1,  1,  1,  2,  2,  2,  3,  3,  3,  4,  4,  4,  5,
    5,  5,  6,  6,  6,  7,  7,  7,  8,  8,  8,  9,  9,  9,  10, 10,
    10, 11, 11, 11, 12, 12, 12, 13, 13, 13, 14, 14, 14, 15, 15, 15,
    16, 16, 16, 17, 17, 17, 18, 18, 18, 19, 19, 19, 20, 20, 20, 21,
};

// Hoisted GX_VA_POS decoder: resolves attribute format, scaling, stride and array bounds once
// per draw chunk instead of branching inside every vertex iteration.
struct PosDecoder {
  const uint8_t* arrayData = nullptr;
  uint32_t arraySize = 0;
  uint32_t arrayStride = 0;
  uint32_t vtxStride = 0;
  uint32_t posOffset = 0;
  uint32_t pnMtxOffset = 0;
  float scale = 1.f;
  uint8_t attrType = GX_NONE;
  uint8_t compType = GX_F32;
  uint8_t cnt = 0;
  uint8_t bytes = 4;
  bool le = false;
  bool hasPnMtxIdx = false;

  static PosDecoder make(const ShaderConfig& config) noexcept {
    PosDecoder d;
    const auto& a = config.attrs[GX_VA_POS];
    const auto& m = config.attrs[GX_VA_PNMTXIDX];
    d.vtxStride = config.vtxStride;
    d.posOffset = a.offset;
    d.attrType = a.attrType;
    d.compType = a.compType;
    d.cnt = static_cast<uint8_t>(std::min<unsigned>(3u, a.cnt));
    d.bytes = a.compType == GX_F32 ? 4u : (a.compType == GX_S16 || a.compType == GX_U16 ? 2u : 1u);
    d.hasPnMtxIdx = m.attrType != GX_NONE;
    d.pnMtxOffset = m.offset;
    if (d.attrType == GX_INDEX8 || d.attrType == GX_INDEX16) {
      const auto& arr = g_gxState.arrays[GX_VA_POS];
      d.arrayData = static_cast<const uint8_t*>(arr.data);
      d.arraySize = arr.size;
      d.arrayStride = a.stride;
      d.le = a.le;
    }
    if (d.compType != GX_F32) {
      d.scale = a.frac <= 126 ? std::bit_cast<float>((127u - a.frac) << 23) : std::ldexp(1.f, -int(a.frac));
    }
    return d;
  }

  inline bool decode(const uint8_t* vertex, float dst[3]) const noexcept {
    dst[0] = dst[1] = dst[2] = 0.f;
    if (attrType == GX_NONE) return true;
    const uint8_t* p = vertex + posOffset;
    if (attrType == GX_INDEX16) {
      uint16_t raw;
      std::memcpy(&raw, p, 2);
      const uint64_t off = uint64_t(__builtin_bswap16(raw)) * arrayStride;
      if (!arrayData || off + uint64_t(cnt) * bytes > arraySize) return false;
      p = arrayData + off;
    } else if (attrType == GX_INDEX8) {
      const uint64_t off = uint64_t(*p) * arrayStride;
      if (!arrayData || off + uint64_t(cnt) * bytes > arraySize) return false;
      p = arrayData + off;
    }
    if (compType == GX_F32) {
      if (le) {
        for (unsigned c = 0; c < cnt; ++c) {
          float v;
          std::memcpy(&v, p + c * 4, 4);
          if ((std::bit_cast<uint32_t>(v) & 0x7f800000u) == 0x7f800000u) return false;
          dst[c] = v;
        }
      } else {
        for (unsigned c = 0; c < cnt; ++c) {
          uint32_t bits;
          std::memcpy(&bits, p + c * 4, 4);
          bits = __builtin_bswap32(bits);
          if ((bits & 0x7f800000u) == 0x7f800000u) return false;
          dst[c] = std::bit_cast<float>(bits);
        }
      }
      return true;
    }
    if (compType == GX_S16) {
      if (le) {
        for (unsigned c = 0; c < cnt; ++c) {
          int16_t v;
          std::memcpy(&v, p + c * 2, 2);
          dst[c] = static_cast<float>(v) * scale;
        }
      } else {
        for (unsigned c = 0; c < cnt; ++c) {
          uint16_t raw;
          std::memcpy(&raw, p + c * 2, 2);
          dst[c] = static_cast<float>(static_cast<int16_t>(__builtin_bswap16(raw))) * scale;
        }
      }
      return true;
    }
    if (compType == GX_U16) {
      if (le) {
        for (unsigned c = 0; c < cnt; ++c) {
          uint16_t v;
          std::memcpy(&v, p + c * 2, 2);
          dst[c] = static_cast<float>(v) * scale;
        }
      } else {
        for (unsigned c = 0; c < cnt; ++c) {
          uint16_t raw;
          std::memcpy(&raw, p + c * 2, 2);
          dst[c] = static_cast<float>(__builtin_bswap16(raw)) * scale;
        }
      }
      return true;
    }
    if (compType == GX_S8) {
      for (unsigned c = 0; c < cnt; ++c)
        dst[c] = static_cast<float>(static_cast<int8_t>(p[c])) * scale;
      return true;
    }
    for (unsigned c = 0; c < cnt; ++c)
      dst[c] = static_cast<float>(p[c]) * scale;
    return true;
  }

  template <uint8_t AttrType, uint8_t CompType, bool Le, uint8_t Cnt = 3>
  __attribute__((always_inline)) inline bool decode_fast(const uint8_t* vertex, float dst[3]) const noexcept {
    const uint8_t* p = vertex + posOffset;
    if constexpr (AttrType == GX_INDEX16) {
      uint16_t raw;
      std::memcpy(&raw, p, 2);
      const uint64_t off = uint64_t(__builtin_bswap16(raw)) * arrayStride;
      constexpr uint64_t kNeed = uint64_t(Cnt) * (CompType == GX_F32 ? 4u : 2u);
      if (!arrayData || off + kNeed > arraySize) [[unlikely]] return false;
      p = arrayData + off;
    } else if constexpr (AttrType == GX_INDEX8) {
      const uint64_t off = uint64_t(*p) * arrayStride;
      constexpr uint64_t kNeed = uint64_t(Cnt) * (CompType == GX_F32 ? 4u : 2u);
      if (!arrayData || off + kNeed > arraySize) [[unlikely]] return false;
      p = arrayData + off;
    }
    if constexpr (CompType == GX_F32) {
      uint32_t b0, b1, b2 = 0;
      std::memcpy(&b0, p + 0, 4);
      std::memcpy(&b1, p + 4, 4);
      if constexpr (Cnt == 3) std::memcpy(&b2, p + 8, 4);
      if constexpr (!Le) {
        b0 = __builtin_bswap32(b0);
        b1 = __builtin_bswap32(b1);
        if constexpr (Cnt == 3) b2 = __builtin_bswap32(b2);
      }
      if (((b0 & 0x7f800000u) == 0x7f800000u) | ((b1 & 0x7f800000u) == 0x7f800000u) |
          ((b2 & 0x7f800000u) == 0x7f800000u)) [[unlikely]] {
        return false;
      }
      dst[0] = std::bit_cast<float>(b0);
      dst[1] = std::bit_cast<float>(b1);
      dst[2] = Cnt == 3 ? std::bit_cast<float>(b2) : 0.f;
      return true;
    } else {
      uint16_t r0, r1, r2 = 0;
      std::memcpy(&r0, p + 0, 2);
      std::memcpy(&r1, p + 2, 2);
      if constexpr (Cnt == 3) std::memcpy(&r2, p + 4, 2);
      if constexpr (!Le) {
        r0 = __builtin_bswap16(r0);
        r1 = __builtin_bswap16(r1);
        if constexpr (Cnt == 3) r2 = __builtin_bswap16(r2);
      }
      dst[0] = static_cast<float>(static_cast<int16_t>(r0)) * scale;
      dst[1] = static_cast<float>(static_cast<int16_t>(r1)) * scale;
      dst[2] = Cnt == 3 ? static_cast<float>(static_cast<int16_t>(r2)) * scale : 0.f;
      return true;
    }
  }

  template <typename Fn>
  bool dispatch(Fn&& fn) const noexcept {
    if (cnt == 3) {
      if (attrType == GX_INDEX16) {
        if (compType == GX_F32) {
          if (!le) return fn([this](const uint8_t* v, float p[3]) __attribute__((always_inline)) noexcept { return decode_fast<GX_INDEX16, GX_F32, false, 3>(v, p); });
          return fn([this](const uint8_t* v, float p[3]) __attribute__((always_inline)) noexcept { return decode_fast<GX_INDEX16, GX_F32, true, 3>(v, p); });
        }
        if (compType == GX_S16) {
          if (!le) return fn([this](const uint8_t* v, float p[3]) __attribute__((always_inline)) noexcept { return decode_fast<GX_INDEX16, GX_S16, false, 3>(v, p); });
          return fn([this](const uint8_t* v, float p[3]) __attribute__((always_inline)) noexcept { return decode_fast<GX_INDEX16, GX_S16, true, 3>(v, p); });
        }
      } else if (attrType == GX_INDEX8) {
        if (compType == GX_F32 && !le) {
          return fn([this](const uint8_t* v, float p[3]) __attribute__((always_inline)) noexcept { return decode_fast<GX_INDEX8, GX_F32, false, 3>(v, p); });
        }
        if (compType == GX_S16 && !le) {
          return fn([this](const uint8_t* v, float p[3]) __attribute__((always_inline)) noexcept { return decode_fast<GX_INDEX8, GX_S16, false, 3>(v, p); });
        }
      } else if (attrType == GX_DIRECT) {
        if (compType == GX_F32 && !le) {
          return fn([this](const uint8_t* v, float p[3]) __attribute__((always_inline)) noexcept { return decode_fast<GX_DIRECT, GX_F32, false, 3>(v, p); });
        }
        if (compType == GX_S16 && !le) {
          return fn([this](const uint8_t* v, float p[3]) __attribute__((always_inline)) noexcept { return decode_fast<GX_DIRECT, GX_S16, false, 3>(v, p); });
        }
      }
    } else if (cnt == 2 && !le) {
      if (attrType == GX_DIRECT && compType == GX_F32) {
        return fn([this](const uint8_t* v, float p[3]) __attribute__((always_inline)) noexcept { return decode_fast<GX_DIRECT, GX_F32, false, 2>(v, p); });
      }
      if (attrType == GX_DIRECT && compType == GX_S16) {
        return fn([this](const uint8_t* v, float p[3]) __attribute__((always_inline)) noexcept { return decode_fast<GX_DIRECT, GX_S16, false, 2>(v, p); });
      }
    }
    return fn([this](const uint8_t* v, float p[3]) noexcept { return decode(v, p); });
  }
};

// Column-major 3x4 affine transform for SSE/FMA eye-space projection:
// eye = col0 * x + col1 * y + col2 * z + col3 (lane 3 = 0).
struct alignas(16) Mat3x4Cols {
  float c[4][4];

  static Mat3x4Cols from_mat(const Mat3x4<float>& m) noexcept {
    Mat3x4Cols out;
    out.c[0][0] = m.m0[0]; out.c[0][1] = m.m1[0]; out.c[0][2] = m.m2[0]; out.c[0][3] = 0.f;
    out.c[1][0] = m.m0[1]; out.c[1][1] = m.m1[1]; out.c[1][2] = m.m2[1]; out.c[1][3] = 0.f;
    out.c[2][0] = m.m0[2]; out.c[2][1] = m.m1[2]; out.c[2][2] = m.m2[2]; out.c[2][3] = 0.f;
    out.c[3][0] = m.m0[3]; out.c[3][1] = m.m1[3]; out.c[3][2] = m.m2[3]; out.c[3][3] = 0.f;
    return out;
  }

#if defined(__SSE2__) || defined(_M_X64)
  __attribute__((always_inline)) inline __m128 transform_vec(const float p[3]) const noexcept {
    __m128 res = _mm_load_ps(c[3]);
#if defined(__FMA__)
    res = _mm_fmadd_ps(_mm_load_ps(c[0]), _mm_set1_ps(p[0]), res);
    res = _mm_fmadd_ps(_mm_load_ps(c[1]), _mm_set1_ps(p[1]), res);
    res = _mm_fmadd_ps(_mm_load_ps(c[2]), _mm_set1_ps(p[2]), res);
#else
    res = _mm_add_ps(res, _mm_mul_ps(_mm_load_ps(c[0]), _mm_set1_ps(p[0])));
    res = _mm_add_ps(res, _mm_mul_ps(_mm_load_ps(c[1]), _mm_set1_ps(p[1])));
    res = _mm_add_ps(res, _mm_mul_ps(_mm_load_ps(c[2]), _mm_set1_ps(p[2])));
#endif
    return res;
  }
#endif
};

// Column-major 4x4 matrix built from Proj * Mat3x4 for single-pass SIMD clip projection:
// clip = col0 * x + col1 * y + col2 * z + col3.
struct alignas(16) MvpCols {
  float c[4][4];

  static MvpCols compose(const Mat4x4<float>& proj, const Mat3x4<float>& mv) noexcept {
    MvpCols out{};
    const float p[4][4] = {
        {proj.m0[0], proj.m0[1], proj.m0[2], proj.m0[3]},
        {proj.m1[0], proj.m1[1], proj.m1[2], proj.m1[3]},
        {proj.m2[0], proj.m2[1], proj.m2[2], proj.m2[3]},
        {proj.m3[0], proj.m3[1], proj.m3[2], proj.m3[3]},
    };
    const float m[3][4] = {
        {mv.m0[0], mv.m0[1], mv.m0[2], mv.m0[3]},
        {mv.m1[0], mv.m1[1], mv.m1[2], mv.m1[3]},
        {mv.m2[0], mv.m2[1], mv.m2[2], mv.m2[3]},
    };
    for (unsigned col = 0; col < 3; ++col) {
      for (unsigned row = 0; row < 4; ++row) {
        out.c[col][row] = p[row][0] * m[0][col] + p[row][1] * m[1][col] + p[row][2] * m[2][col];
      }
    }
    for (unsigned row = 0; row < 4; ++row) {
      out.c[3][row] = p[row][0] * m[0][3] + p[row][1] * m[1][3] + p[row][2] * m[2][3] + p[row][3];
    }
    return out;
  }

  static MvpCols from_proj(const Mat4x4<float>& proj) noexcept {
    MvpCols out{};
    const float p[4][4] = {
        {proj.m0[0], proj.m0[1], proj.m0[2], proj.m0[3]},
        {proj.m1[0], proj.m1[1], proj.m1[2], proj.m1[3]},
        {proj.m2[0], proj.m2[1], proj.m2[2], proj.m2[3]},
        {proj.m3[0], proj.m3[1], proj.m3[2], proj.m3[3]},
    };
    for (unsigned col = 0; col < 4; ++col) {
      for (unsigned row = 0; row < 4; ++row) {
        out.c[col][row] = p[row][col];
      }
    }
    return out;
  }

#if defined(__SSE2__) || defined(_M_X64)
  __attribute__((always_inline)) inline __m128 project_vec(const float p[3]) const noexcept {
    __m128 res = _mm_load_ps(c[3]);
#if defined(__FMA__)
    res = _mm_fmadd_ps(_mm_load_ps(c[0]), _mm_set1_ps(p[0]), res);
    res = _mm_fmadd_ps(_mm_load_ps(c[1]), _mm_set1_ps(p[1]), res);
    res = _mm_fmadd_ps(_mm_load_ps(c[2]), _mm_set1_ps(p[2]), res);
#else
    res = _mm_add_ps(res, _mm_mul_ps(_mm_load_ps(c[0]), _mm_set1_ps(p[0])));
    res = _mm_add_ps(res, _mm_mul_ps(_mm_load_ps(c[1]), _mm_set1_ps(p[1])));
    res = _mm_add_ps(res, _mm_mul_ps(_mm_load_ps(c[2]), _mm_set1_ps(p[2])));
#endif
    return res;
  }
#endif

  __attribute__((always_inline)) inline std::array<float, 4> project(const float p[3]) const noexcept {
#if defined(__SSE2__) || defined(_M_X64)
    std::array<float, 4> out;
    _mm_storeu_ps(out.data(), project_vec(p));
    return out;
#else
    return {
        c[0][0] * p[0] + c[1][0] * p[1] + c[2][0] * p[2] + c[3][0],
        c[0][1] * p[0] + c[1][1] * p[1] + c[2][1] * p[2] + c[3][1],
        c[0][2] * p[0] + c[1][2] * p[1] + c[2][2] * p[2] + c[3][2],
        c[0][3] * p[0] + c[1][3] * p[1] + c[2][3] * p[2] + c[3][3],
    };
#endif
  }
};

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
const RawPodVec<webgpu::rtgi::Point>* g_decodedPositions = nullptr;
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
  thread_local RawPodVec<webgpu::rtgi::Point> positions;
  positions.resize_uninitialized(count);
  g_decoded.valid = false;
  g_decodedPositions = &positions;
  const PosDecoder decoder = PosDecoder::make(config);
  const bool skinned = decoder.hasPnMtxIdx;
  if (!skinned && g_gxState.currentPnMtx >= MaxPnMtx) return;
  float lo0 = 1e30f, lo1 = 1e30f, lo2 = 1e30f;
  float hi0 = -1e30f, hi1 = -1e30f, hi2 = -1e30f;
  webgpu::rtgi::Point* const posOut = positions.data();
  const uint32_t stride = decoder.vtxStride;
  bool ok = false;
  if (!skinned) {
#if defined(__SSE2__) || defined(_M_X64)
    const Mat3x4Cols cols = Mat3x4Cols::from_mat(g_gxState.pnMtx[g_gxState.currentPnMtx].pos);
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff));
    const __m128 maxCoord = _mm_set1_ps(1.e7f);
    __m128 loVec = _mm_set1_ps(1e30f);
    __m128 hiVec = _mm_set1_ps(-1e30f);
    ok = decoder.dispatch([&](auto decodeFn) noexcept -> bool {
      const uint8_t* v = vertices;
      for (uint32_t i = 0; i < count; ++i, v += stride) {
        float p[3];
        if (!decodeFn(v, p)) [[unlikely]] return false;
        const __m128 eye = cols.transform_vec(p);
        // cmple on |eye| <= 1e7 rejects NaN, Inf, and out-of-range coordinates in one test (lane 3 is 0).
        if ((_mm_movemask_ps(_mm_cmple_ps(_mm_and_ps(eye, absMask), maxCoord)) & 0x7) != 0x7) [[unlikely]]
          return false;
        loVec = _mm_min_ps(loVec, eye);
        hiVec = _mm_max_ps(hiVec, eye);
        alignas(16) float e[4];
        _mm_store_ps(e, eye);
        posOut[i] = {e[0], e[1], e[2]};
      }
      return true;
    });
    alignas(16) float loArr[4], hiArr[4];
    _mm_store_ps(loArr, loVec);
    _mm_store_ps(hiArr, hiVec);
    lo0 = loArr[0]; lo1 = loArr[1]; lo2 = loArr[2];
    hi0 = hiArr[0]; hi1 = hiArr[1]; hi2 = hiArr[2];
#else
    const Mat3x4<float>& mtx = g_gxState.pnMtx[g_gxState.currentPnMtx].pos;
    ok = decoder.dispatch([&](auto decodeFn) noexcept -> bool {
      const uint8_t* v = vertices;
      for (uint32_t i = 0; i < count; ++i, v += stride) {
        float p[3];
        if (!decodeFn(v, p)) return false;
        const float x = mtx.m0[0] * p[0] + mtx.m0[1] * p[1] + mtx.m0[2] * p[2] + mtx.m0[3];
        const float y = mtx.m1[0] * p[0] + mtx.m1[1] * p[1] + mtx.m1[2] * p[2] + mtx.m1[3];
        const float z = mtx.m2[0] * p[0] + mtx.m2[1] * p[1] + mtx.m2[2] * p[2] + mtx.m2[3];
        if (!finite(x) || !finite(y) || !finite(z) || std::abs(x) > 1.e7f || std::abs(y) > 1.e7f || std::abs(z) > 1.e7f)
          return false;
        posOut[i] = {x, y, z};
        if (x < lo0) lo0 = x; if (x > hi0) hi0 = x;
        if (y < lo1) lo1 = y; if (y > hi1) hi1 = y;
        if (z < lo2) lo2 = z; if (z > hi2) hi2 = z;
      }
      return true;
    });
#endif
  } else {
#if defined(__SSE2__) || defined(_M_X64)
    Mat3x4Cols mtxCache[MaxPnMtx];
    uint16_t mtxReady = 0;
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff));
    const __m128 maxCoord = _mm_set1_ps(1.e7f);
    __m128 loVec = _mm_set1_ps(1e30f);
    __m128 hiVec = _mm_set1_ps(-1e30f);
    const uint32_t pnMtxOffset = decoder.pnMtxOffset;
    ok = decoder.dispatch([&](auto decodeFn) noexcept -> bool {
      const uint8_t* v = vertices;
      for (uint32_t i = 0; i < count; ++i, v += stride) {
        const unsigned matrix = kRowToPnMtx[v[pnMtxOffset] & 63u];
        float p[3];
        if (matrix >= MaxPnMtx || !decodeFn(v, p)) [[unlikely]] return false;
        const uint16_t bit = static_cast<uint16_t>(1u << matrix);
        if ((mtxReady & bit) == 0) {
          mtxCache[matrix] = Mat3x4Cols::from_mat(g_gxState.pnMtx[matrix].pos);
          mtxReady |= bit;
        }
        const __m128 eye = mtxCache[matrix].transform_vec(p);
        if ((_mm_movemask_ps(_mm_cmple_ps(_mm_and_ps(eye, absMask), maxCoord)) & 0x7) != 0x7) [[unlikely]]
          return false;
        loVec = _mm_min_ps(loVec, eye);
        hiVec = _mm_max_ps(hiVec, eye);
        alignas(16) float e[4];
        _mm_store_ps(e, eye);
        posOut[i] = {e[0], e[1], e[2]};
      }
      return true;
    });
    alignas(16) float loArr[4], hiArr[4];
    _mm_store_ps(loArr, loVec);
    _mm_store_ps(hiArr, hiVec);
    lo0 = loArr[0]; lo1 = loArr[1]; lo2 = loArr[2];
    hi0 = hiArr[0]; hi1 = hiArr[1]; hi2 = hiArr[2];
#else
    const uint32_t pnMtxOffset = decoder.pnMtxOffset;
    ok = decoder.dispatch([&](auto decodeFn) noexcept -> bool {
      const uint8_t* v = vertices;
      for (uint32_t i = 0; i < count; ++i, v += stride) {
        const unsigned matrix = kRowToPnMtx[v[pnMtxOffset] & 63u];
        if (matrix >= MaxPnMtx) return false;
        const Mat3x4<float>& mtx = g_gxState.pnMtx[matrix].pos;
        float p[3];
        if (!decodeFn(v, p)) return false;
        const float x = mtx.m0[0] * p[0] + mtx.m0[1] * p[1] + mtx.m0[2] * p[2] + mtx.m0[3];
        const float y = mtx.m1[0] * p[0] + mtx.m1[1] * p[1] + mtx.m1[2] * p[2] + mtx.m1[3];
        const float z = mtx.m2[0] * p[0] + mtx.m2[1] * p[1] + mtx.m2[2] * p[2] + mtx.m2[3];
        if (!finite(x) || !finite(y) || !finite(z) || std::abs(x) > 1.e7f || std::abs(y) > 1.e7f || std::abs(z) > 1.e7f)
          return false;
        posOut[i] = {x, y, z};
        if (x < lo0) lo0 = x; if (x > hi0) hi0 = x;
        if (y < lo1) lo1 = y; if (y > hi1) hi1 = y;
        if (z < lo2) lo2 = z; if (z > hi2) hi2 = z;
      }
      return true;
    });
#endif
  }
  if (!ok) return;
  // Both velocity_chunk and native-scene capture of this same chunk compute the identical transform; reuse these.
  g_decoded = {vertices, count, &config, true};
  // Objects (skinned actors and small props) are tagged with a negative red channel: Scene FX lets them
  // cast long sun shadows, while large scenery only occludes at contact range (its lighting is baked).
  const float dx = hi0 - lo0, dy = hi1 - lo1, dz = hi2 - lo2;
  const float red = skinned || (dx * dx + dy * dy + dz * dz) < 36.f ? -r : r;
  size_t remaining = webgpu::rtgi::LiveTriangleLimit - triangles->size();
  const auto emit = [&](unsigned a, unsigned bIndex, unsigned c) __attribute__((always_inline)) -> bool {
    if (posOut[a] != posOut[bIndex] && posOut[a] != posOut[c] && posOut[bIndex] != posOut[c]) {
      triangles->push_back({posOut[a], red, posOut[bIndex], g, posOut[c], b});
      if (--remaining == 0) [[unlikely]] return false;
    }
    return true;
  };
  switch (primitive) {
  case GX_TRIANGLES:
    for (unsigned i = 0; i + 2 < count; i += 3) if (!emit(i, i+1, i+2)) break;
    break;
  case GX_QUADS:
    for (unsigned i = 0; i + 3 < count; i += 4) {
      if (!emit(i, i+1, i+2)) break;
      if (!emit(i, i+2, i+3)) break;
    }
    break;
  case GX_TRIANGLESTRIP:
    for (unsigned i = 2; i < count; ++i) if (!emit(i-2, i-1, i)) break;
    break;
  case GX_TRIANGLEFAN:
    for (unsigned i = 2; i < count; ++i) if (!emit(0, i-1, i)) break;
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
                 prev_vel().exactHead.size(), curr_vel().exactHead.size(), (unsigned long long)mvVertsMatched, (unsigned long long)mvVertsUnmatched, (unsigned long long)mvVertsMoved, mvMaxNdc,
                 (unsigned long long)mvChunkMiss[0], (unsigned long long)mvChunkMiss[1], (unsigned long long)mvChunkMiss[2],
                 (unsigned long long)mvChunkMiss[3], (unsigned long long)mvLooseHits);
    mvLooseHits = 0;
    std::fill(std::begin(mvChunkMiss), std::end(mvChunkMiss), 0ull);
    mvCalls = mvKeyHits = mvMatched = mvVertsMatched = mvVertsUnmatched = mvVertsMoved = 0; mvMaxNdc = 0.f;
  }
  recordingVelocityIdx = matchedVelocityIdx = UINT32_MAX;
  velCurIdx ^= 1u;
  curr_vel().reset();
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
  const auto& posA = config.attrs[GX_VA_POS];
  const auto& texA = config.attrs[GX_VA_TEX0];
  const unsigned posBytes = posA.attrType == GX_INDEX8 ? 1u : posA.attrType == GX_INDEX16 ? 2u : 0u;
  unsigned texBytes = texA.attrType == GX_INDEX8 ? 1u : texA.attrType == GX_INDEX16 ? 2u : 0u;
  if (texA.attrType == GX_DIRECT)
    texBytes = texA.cnt * (texA.compType == GX_F32 ? 4u : texA.compType == GX_S16 || texA.compType == GX_U16 ? 2u : 1u);

  const uint32_t stride = config.vtxStride;
  const size_t totalBytes = sizeof(prim) + sizeof(count) + size_t(count) * (posBytes + texBytes);
  thread_local std::vector<uint8_t> slices;
  slices.resize(totalBytes);
  uint8_t* base = slices.data();
  std::memcpy(base, &prim, sizeof(prim));
  std::memcpy(base + sizeof(prim), &count, sizeof(count));
  uint8_t* posOut = base + sizeof(prim) + sizeof(count);
  uint8_t* texOut = posOut + size_t(count) * posBytes;

  // Gather both attribute streams in one strided walk over `vertices` with fixed-size copies.
  const auto copySmall = [](uint8_t* dst, const uint8_t* src, unsigned n) noexcept {
    switch (n) {
    case 1: *dst = *src; break;
    case 2: std::memcpy(dst, src, 2); break;
    case 4: std::memcpy(dst, src, 4); break;
    case 8: std::memcpy(dst, src, 8); break;
    default: std::memcpy(dst, src, n); break;
    }
  };
  if (posBytes == 2 && texBytes == 2) {
    const uint32_t posOff = posA.offset, texOff = texA.offset;
    const uint8_t* v = vertices;
    for (unsigned i = 0; i < count; ++i, v += stride, posOut += 2, texOut += 2) {
      std::memcpy(posOut, v + posOff, 2);
      std::memcpy(texOut, v + texOff, 2);
    }
  } else if (posBytes == 2 && texBytes == 4) {
    const uint32_t posOff = posA.offset, texOff = texA.offset;
    const uint8_t* v = vertices;
    for (unsigned i = 0; i < count; ++i, v += stride, posOut += 2, texOut += 4) {
      std::memcpy(posOut, v + posOff, 2);
      std::memcpy(texOut, v + texOff, 4);
    }
  } else if (posBytes == 2 && texBytes == 8) {
    const uint32_t posOff = posA.offset, texOff = texA.offset;
    const uint8_t* v = vertices;
    for (unsigned i = 0; i < count; ++i, v += stride, posOut += 2, texOut += 8) {
      std::memcpy(posOut, v + posOff, 2);
      std::memcpy(texOut, v + texOff, 8);
    }
  } else if (posBytes == 2 && texBytes == 0) {
    const uint32_t posOff = posA.offset;
    const uint8_t* v = vertices + posOff;
    for (unsigned i = 0; i < count; ++i, v += stride, posOut += 2) {
      std::memcpy(posOut, v, 2);
    }
  } else if (posBytes && texBytes) {
    const uint32_t posOff = posA.offset, texOff = texA.offset;
    const uint8_t* v = vertices;
    for (unsigned i = 0; i < count; ++i, v += stride, posOut += posBytes, texOut += texBytes) {
      copySmall(posOut, v + posOff, posBytes);
      copySmall(texOut, v + texOff, texBytes);
    }
  } else if (posBytes) {
    const uint32_t posOff = posA.offset;
    const uint8_t* v = vertices + posOff;
    for (unsigned i = 0; i < count; ++i, v += stride, posOut += posBytes)
      copySmall(posOut, v, posBytes);
  } else if (texBytes) {
    const uint32_t texOff = texA.offset;
    const uint8_t* v = vertices + texOff;
    for (unsigned i = 0; i < count; ++i, v += stride, texOut += texBytes)
      copySmall(texOut, v, texBytes);
  }
  return xxh3_hash_s(base, totalBytes);
}

struct ClipHistory { std::array<float,4> older, before, current; };

static uint32_t velocity_chunk(const ShaderConfig& config, const uint8_t* vertices, uint16_t count,
                               HashType topology, uint32_t base, bool first) {
  if (recordingVelocityIdx == UINT32_MAX) return 0;
  auto& cur = curr_vel();
  auto& prev = prev_vel();
  auto& draw = cur.draws[recordingVelocityIdx];
  const uint32_t offset = draw.clipCount;
  const uint32_t chunk = draw.topoCount;
  topology = xxh3_hash(size_t(offset), topology);
  cur.topologies.push_back(topology);
  ++draw.topoCount;

  const VelocityDrawMeta* matched = matchedVelocityIdx != UINT32_MAX ? &prev.draws[matchedVelocityIdx] : nullptr;
  const bool match = matched && chunk < matched->topoCount &&
                     prev.topologies[matched->topoStart + chunk] == topology &&
                     offset + count <= matched->clipCount;
  static const bool mvDebug = std::getenv("SIN_MV_DEBUG") != nullptr;
  if (mvDebug && matched && !match) {
    if (chunk >= matched->topoCount) ++mvChunkMiss[0];
    else if (prev.topologies[matched->topoStart + chunk] != topology) ++mvChunkMiss[chunk == 0 ? 1 : 2];
    else ++mvChunkMiss[3];
  }

  const size_t clipBase = cur.clips.size();
  cur.clips.resize_uninitialized(clipBase + count);
  cur.priors.resize_uninitialized(clipBase + count);
  draw.clipCount += count;

  std::array<float, 4>* const curClips = cur.clips.data() + clipBase;
  std::array<float, 4>* const curPriors = cur.priors.data() + clipBase;
  const std::array<float, 4>* const prevClips = match ? prev.clips.data() + matched->clipStart + offset : nullptr;
  const std::array<float, 4>* const prevPriors = match ? prev.priors.data() + matched->clipStart + offset : nullptr;

  gfx::Range range{};
  ClipHistory* dst = nullptr;
  if (matched && (first || base != 0)) {
    const auto end = first ? UINT32_MAX : (base & 0x7fffffffu) * 4u + offset * static_cast<uint32_t>(sizeof(ClipHistory));
    range = gfx::reserve_scene_storage(size_t(count) * sizeof(ClipHistory), end);
    if (range.size) dst = reinterpret_cast<ClipHistory*>(gfx::scene_storage_data(range));
  }

  const auto emitClips = [&](auto&& computeVec) noexcept -> bool {
#if defined(__SSE2__) || defined(_M_X64)
    if (dst) {
      if (match) {
        for (unsigned i = 0; i < count; ++i) {
          __m128 clip;
          if (!computeVec(i, clip)) [[unlikely]] return false;
          const __m128 prev = _mm_loadu_ps(prevClips[i].data());
          const __m128 older = _mm_loadu_ps(prevPriors[i].data());
          _mm_storeu_ps(curClips[i].data(), clip);
          _mm_storeu_ps(curPriors[i].data(), prev);
          float* const d = dst[i].older.data();
          _mm_storeu_ps(d + 0, older);
          _mm_storeu_ps(d + 4, prev);
          _mm_storeu_ps(d + 8, clip);
        }
      } else {
        for (unsigned i = 0; i < count; ++i) {
          __m128 clip;
          if (!computeVec(i, clip)) [[unlikely]] return false;
          _mm_storeu_ps(curClips[i].data(), clip);
          _mm_storeu_ps(curPriors[i].data(), clip);
          float* const d = dst[i].older.data();
          _mm_storeu_ps(d + 0, clip);
          _mm_storeu_ps(d + 4, clip);
          _mm_storeu_ps(d + 8, clip);
        }
      }
    } else if (match) {
      for (unsigned i = 0; i < count; ++i) {
        __m128 clip;
        if (!computeVec(i, clip)) [[unlikely]] return false;
        _mm_storeu_ps(curClips[i].data(), clip);
        _mm_storeu_ps(curPriors[i].data(), _mm_loadu_ps(prevClips[i].data()));
      }
    } else {
      for (unsigned i = 0; i < count; ++i) {
        __m128 clip;
        if (!computeVec(i, clip)) [[unlikely]] return false;
        _mm_storeu_ps(curClips[i].data(), clip);
        _mm_storeu_ps(curPriors[i].data(), clip);
      }
    }
    return true;
#else
    for (unsigned i = 0; i < count; ++i) {
      std::array<float, 4> clip;
      if (!computeVec(i, clip)) return false;
      curClips[i] = clip;
      const auto prior = match ? prevClips[i] : clip;
      curPriors[i] = prior;
      if (dst) dst[i] = {match ? prevPriors[i] : clip, prior, clip};
    }
    return true;
#endif
  };

  const bool decodedChunk = g_decoded.valid && g_decoded.vertices == vertices && g_decoded.count == count &&
                            g_decoded.config == &config && g_decodedPositions && g_decodedPositions->size() >= count;
  bool ok = true;
  if (decodedChunk) {
    // Reuse eye-space positions already decoded and transformed by record_ray_trace_geometry.
    const MvpCols projCols = MvpCols::from_proj(velocityProjection);
    const webgpu::rtgi::Point* const eyes = g_decodedPositions->data();
    ok = emitClips([&](unsigned i, auto& clipOut) __attribute__((always_inline)) noexcept -> bool {
#if defined(__SSE2__) || defined(_M_X64)
      clipOut = projCols.project_vec(eyes[i].data());
#else
      clipOut = projCols.project(eyes[i].data());
#endif
      return true;
    });
  } else {
    const PosDecoder decoder = PosDecoder::make(config);
    const uint32_t stride = decoder.vtxStride;
    if (!decoder.hasPnMtxIdx) {
      if (g_gxState.currentPnMtx >= MaxPnMtx) {
        cur.topologies.back() = 0;
        recordingVelocityIdx = UINT32_MAX;
        return 0;
      }
      const MvpCols mvp = MvpCols::compose(velocityProjection, g_gxState.pnMtx[g_gxState.currentPnMtx].pos);
      ok = decoder.dispatch([&](auto decodeFn) noexcept -> bool {
        return emitClips([&](unsigned i, auto& clipOut) __attribute__((always_inline)) noexcept -> bool {
          float local[3];
          if (!decodeFn(vertices + size_t(i) * stride, local)) [[unlikely]] return false;
#if defined(__SSE2__) || defined(_M_X64)
          clipOut = mvp.project_vec(local);
#else
          clipOut = mvp.project(local);
#endif
          return true;
        });
      });
    } else {
      // Skinned draw: lazily compose each used Proj * PnMtx[m] at most once per chunk.
      MvpCols mvpCache[MaxPnMtx];
      uint16_t mvpReady = 0;
      const uint32_t pnMtxOffset = decoder.pnMtxOffset;
      ok = decoder.dispatch([&](auto decodeFn) noexcept -> bool {
        return emitClips([&](unsigned i, auto& clipOut) __attribute__((always_inline)) noexcept -> bool {
          const auto* v = vertices + size_t(i) * stride;
          const unsigned matrix = kRowToPnMtx[v[pnMtxOffset] & 63u];
          float local[3];
          if (matrix >= MaxPnMtx || !decodeFn(v, local)) [[unlikely]] return false;
          const uint16_t bit = static_cast<uint16_t>(1u << matrix);
          if ((mvpReady & bit) == 0) {
            mvpCache[matrix] = MvpCols::compose(velocityProjection, g_gxState.pnMtx[matrix].pos);
            mvpReady |= bit;
          }
#if defined(__SSE2__) || defined(_M_X64)
          clipOut = mvpCache[matrix].project_vec(local);
#else
          clipOut = mvpCache[matrix].project(local);
#endif
          return true;
        });
      });
    }
  }
  if (!ok) {
    cur.topologies.back() = 0;
    recordingVelocityIdx = UINT32_MAX;
    return 0;
  }

  if (mvDebug) {
    if (match) {
      mvVertsMatched += count;
      for (unsigned i = 0; i < count; ++i) {
        const auto& clip = curClips[i];
        const auto& o = curPriors[i];
        if (o[3] > 0.f && clip[3] > 0.f) {
          const float d = std::abs(o[0] / o[3] - clip[0] / clip[3]) + std::abs(o[1] / o[3] - clip[1] / clip[3]);
          mvVertsMoved += d > 1e-5f;
          mvMaxNdc = std::max(mvMaxNdc, d);
        }
      }
    } else {
      mvVertsUnmatched += count;
    }
  }

  if (!dst) return 0;
  return first ? 0x80000000u | (range.offset / 4) : base;
}

void append_velocity_chunk(const ShaderConfig& config, GXPrimitive prim, const uint8_t* vertices,
                           uint16_t count, uint32_t& base) {
  if (recordingVelocityIdx != UINT32_MAX)
    base = velocity_chunk(config, vertices, count, velocity_topology(config, prim, vertices, count), base, false);
}

void end_velocity_batch() { recordingVelocityIdx = matchedVelocityIdx = UINT32_MAX; }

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
                              uint16_t count, const Mat4x4<float>& projection, HashType material, HashType attrsHash) {
  if (!vertices || !count) return 0;
  const auto topology = velocity_topology(config, prim, vertices, count);
  const auto& vp = g_gxState.renderViewport;
  struct ViewportKey {
    float left, top, width, height;
    uint32_t projType;
    uint32_t pad;
  };
  const ViewportKey vpKey{vp.left, vp.top, vp.width, vp.height, static_cast<uint32_t>(g_gxState.projType), 0u};
  // Geometry-only key: vertex layout + topology + viewport. `attrsHash` is cached per pipeline change
  // in command_processor so we never re-hash the ~1 KB ShaderConfig struct per draw call.
  if (attrsHash == 0) {
    Hasher h;
    h.update(config.attrs);
    h.update(config.vtxStride);
    attrsHash = h.digest();
  }
  const uint64_t looseBuf[4] = {attrsHash, topology,
                                xxh3_hash_s(&vpKey, sizeof(vpKey)), 0u};
  const HashType loose = xxh3_hash_s(looseBuf, 3 * sizeof(uint64_t));
  // `material` already incorporates `cache.pipelineRef` (full ShaderConfig + state) and textureBindGroup.
  const HashType identity = xxh3_hash(material, loose);

  auto& cur = curr_vel();
  auto& prev = prev_vel();
  const uint32_t drawIdx = static_cast<uint32_t>(cur.draws.size());
  VelocityDrawMeta meta{
      .clipStart = static_cast<uint32_t>(cur.clips.size()),
      .clipCount = 0,
      .topoStart = static_cast<uint32_t>(cur.topologies.size()),
      .topoCount = 0,
      .nextExact = cur.exactHead.prepend(identity, drawIdx),
      .nextLoose = cur.looseHead.prepend(loose, drawIdx),
      .used = false,
  };
  const bool decodedChunk = g_decoded.valid && g_decoded.vertices == vertices && g_decoded.count == count &&
                            g_decoded.config == &config && g_decodedPositions && g_decodedPositions->size() >= count;
  if (decodedChunk) {
    meta.center = (*g_decodedPositions)[0];
  } else {
    const auto& idx = config.attrs[GX_VA_PNMTXIDX];
    const unsigned matrix = idx.attrType == GX_NONE ? g_gxState.currentPnMtx : kRowToPnMtx[vertices[idx.offset] & 63u];
    float local[3]{};
    if (matrix >= MaxPnMtx || !attribute(config, vertices, GX_VA_POS, local, 3)) {
      cur.draws.push_back(meta);
      return 0;
    }
    meta.center = transform(g_gxState.pnMtx[matrix].pos, local, 1.f);
  }
  cur.draws.push_back(meta);

  uint32_t bestIdx = UINT32_MAX;
  const uint32_t exactStart = prev.exactHead.find(identity);
  static const bool mvDebug = std::getenv("SIN_MV_DEBUG") != nullptr;
  if (mvDebug) {
    ++mvCalls;
    mvKeyHits += exactStart != UINT32_MAX;
  }
  float nearest = 1500.f * 1500.f;
  for (uint32_t i = exactStart; i != UINT32_MAX; i = prev.draws[i].nextExact) {
    const auto& old = prev.draws[i];
    if (old.used || old.clipCount == 0) continue;
    const float dx = meta.center[0] - old.center[0];
    const float dy = meta.center[1] - old.center[1];
    const float dz = meta.center[2] - old.center[2];
    const float distance = dx * dx + dy * dy + dz * dz;
    if (distance < nearest) {
      bestIdx = i;
      nearest = distance;
    }
  }
  if (bestIdx == UINT32_MAX) {
    const uint32_t looseStart = prev.looseHead.find(loose);
    if (looseStart != UINT32_MAX) {
      // Without the material the key is weaker, so only accept a nearby previous copy.
      nearest = 200.f * 200.f;
      for (uint32_t i = looseStart; i != UINT32_MAX; i = prev.draws[i].nextLoose) {
        const auto& old = prev.draws[i];
        if (old.used || old.clipCount == 0) continue;
        const float dx = meta.center[0] - old.center[0];
        const float dy = meta.center[1] - old.center[1];
        const float dz = meta.center[2] - old.center[2];
        const float distance = dx * dx + dy * dy + dz * dz;
        if (distance < nearest) {
          bestIdx = i;
          nearest = distance;
        }
      }
      if (mvDebug) mvLooseHits += bestIdx != UINT32_MAX;
    }
  }
  if (mvDebug && bestIdx == UINT32_MAX && mvFrames % 300 == 299) {
    static uint64_t lastFrame = 0;
    static int printed = 0;
    if (lastFrame != mvFrames) {
      lastFrame = mvFrames;
      printed = 0;
    }
    if (printed++ < 12)
      std::fprintf(stderr, "[mv-miss] n=%u prim=%d pos=%d/%d tex0=%d pnidx=%d keyhit=%d loosehit=%d center=%.0f,%.0f,%.0f vp=%.0fx%.0f\n",
                   unsigned(count), int(prim), int(config.attrs[GX_VA_POS].attrType), int(config.attrs[GX_VA_POS].compType),
                   int(config.attrs[GX_VA_TEX0].attrType), int(config.attrs[GX_VA_PNMTXIDX].attrType),
                   int(exactStart != UINT32_MAX), int(prev.looseHead.find(loose) != UINT32_MAX), meta.center[0],
                   meta.center[1], meta.center[2], vp.width, vp.height);
  }
  if (bestIdx != UINT32_MAX) {
    if (mvDebug) ++mvMatched;
    prev.draws[bestIdx].used = true;
  }
  recordingVelocityIdx = drawIdx;
  matchedVelocityIdx = bestIdx;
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
    draw.priorClip = std::move(recycled.back().priorClip);
    draw.vertexPoses = std::move(recycled.back().vertexPoses);
    draw.joins = std::move(recycled.back().joins);
    recycled.pop_back();
    draw.pose.clear();
    draw.priorClip.clear();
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
  static std::vector<VelocityPair> motionPairs;
  motionPairs.clear();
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
