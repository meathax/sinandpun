#include "frame_interpolation.hpp"
#include "native_scene.hpp"

#include "../internal.hpp"
#include "../thread.hpp"
#include "aurora/gfx.h"
#include "../gfx/presentation.hpp"
#include "../gfx/recording.hpp"
#include "../webgpu/gpu.hpp"
#include "../window.hpp"

// Guest matrices really do carry NaN/Inf, and the isfinite guards here keep them
// out of the MatchEdge sort. Needs -fno-finite-math-only (see runtime/CMakeLists.txt).
#if defined(__FINITE_MATH_ONLY__) && __FINITE_MATH_ONLY__
#error "frame_interpolation.cpp must be compiled with -fno-finite-math-only; its NaN filtering is load-bearing for memory safety (see comment above)."
#endif

#include <absl/container/flat_hash_map.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace aurora::gx {
namespace detail {
std::atomic_uint32_t g_frameInterpolationFps{0};
} // namespace detail

thread_local int g_interpolationEncodeSlot = -1;

namespace {
static Module Log("aurora::gx::interp");

// Diagnostics for aurora_get_frame_interpolation_diagnostics. Individually atomic:
// one writer, and a torn read is harmless for an overlay.
std::atomic_uint32_t s_diagCandidates{0};
std::atomic_uint32_t s_diagMatchable{0};
std::atomic_uint32_t s_diagMatches{0};
std::atomic_bool s_diagEligible{false};
std::atomic_bool s_diagReplaySafe{true};
std::atomic_uint64_t s_diagFramesSealed{0};
std::atomic_uint64_t s_diagFramesLowMatch{0};
std::atomic_uint64_t s_diagFramesReplayUnsafe{0};
std::atomic_uint64_t s_diagSlotReductions{0};
std::atomic_uint64_t s_diagLateSealDrops{0};
// Persistent worker pool for the per-sample interpolation tasks. libc++ has no
// parallel execution policies, so without it the seal loop runs serially. Leaked.
class InterpolationWorkerPool {
public:
  static InterpolationWorkerPool& instance() {
    static InterpolationWorkerPool* pool = new InterpolationWorkerPool();
    return *pool;
  }

  // Runs fn(index) for every index in [0, count). Returns once every index has
  // been processed. Not reentrant; only the producer/seal thread dispatches.
  template <typename Fn>
  void run(size_t count, const Fn& fn) {
    if (count == 0) {
      return;
    }
    if (m_workers.empty()) {
      for (size_t i = 0; i < count; ++i) {
        fn(i);
      }
      return;
    }
    {
      // Job state and the generation bump publish under one lock, so a late worker
      // can never observe a half-written job.
      std::lock_guard lock(m_mutex);
      m_invoke = [&fn](size_t index) { fn(index); };
      m_count.store(count, std::memory_order_relaxed);
      m_next.store(0, std::memory_order_relaxed);
      m_remaining.store(count, std::memory_order_relaxed);
      ++m_generation;
    }
    m_wake.notify_all();
    consume();
    // Wait for stragglers to leave consume() entirely, not just finish their chunks,
    // so the next dispatch can safely reset the shared counters.
    while (m_remaining.load(std::memory_order_acquire) != 0 ||
           m_active.load(std::memory_order_acquire) != 0) {
      std::this_thread::yield();
    }
    m_invoke = nullptr;
  }

private:
  static constexpr size_t kChunk = 16;

  InterpolationWorkerPool() {
    const unsigned hardware = std::thread::hardware_concurrency();
    // The caller helps too. Cap the helpers: tasks are short memcpy+math, so dispatch
    // overhead and memory bandwidth dominate past a few threads.
    const unsigned helpers = hardware > 2 ? std::min(hardware - 1, 6u) : 0;
    m_workers.reserve(helpers);
    for (unsigned i = 0; i < helpers; ++i) {
      m_workers.emplace_back([this] { worker_loop(); });
    }
  }

  void consume() {
    const size_t count = m_count.load(std::memory_order_relaxed);
    while (true) {
      const size_t begin = m_next.fetch_add(kChunk, std::memory_order_relaxed);
      if (begin >= count) {
        return;
      }
      const size_t end = std::min(begin + kChunk, count);
      for (size_t index = begin; index < end; ++index) {
        m_invoke(index);
      }
      m_remaining.fetch_sub(end - begin, std::memory_order_release);
    }
  }

  void worker_loop() {
    thread::set_current({
        .name = "Aurora interp worker",
        .priority = thread::Priority::Normal,
        .affinity = thread::Affinity::SharedCache,
    });
    uint64_t seenGeneration = 0;
    while (true) {
      {
        std::unique_lock lock(m_mutex);
        m_wake.wait(lock, [&] { return m_generation != seenGeneration; });
        seenGeneration = m_generation;
        // Counted under the mutex: when the dispatcher sees m_active == 0 every worker is
        // parked or has not read the current generation, so a counter reset is safe.
        m_active.fetch_add(1, std::memory_order_relaxed);
      }
      consume();
      m_active.fetch_sub(1, std::memory_order_release);
    }
  }

  std::vector<std::thread> m_workers;
  std::mutex m_mutex;
  std::condition_variable m_wake;
  uint64_t m_generation = 0;
  std::function<void(size_t)> m_invoke;
  std::atomic_size_t m_count{0};
  std::atomic_size_t m_next{0};
  std::atomic_size_t m_remaining{0};
  std::atomic_size_t m_active{0};
};
struct FrameTransformSnapshot {
  Mat4x4<float> projection{};
  HashType viewportIdentity = 0;
  Mat3x4<float> position{};
  Mat3x4<float> normal{};
  uint16_t usedMatrixMask = 1;
  struct IndexedMatrices {
    std::array<Mat3x4<float>, MaxPnMtx> position{};
    std::array<Mat3x4<float>, MaxPnMtx> normal{};
    // Content hash of each used slot's position/normal pair. A mesh split across draws
    // repeats bone matrices byte for byte, so the seal can pair slots across draws.
    std::array<HashType, MaxPnMtx> slotHash{};
    // Precomputed sum of used joint translations and count for O(1) centroid rejection.
    double posSum[3]{};
    uint32_t slotCount = 0;
  };
  std::unique_ptr<IndexedMatrices> indexedMatrices;
};

struct FrameTransformEntry {
  FrameInterpolationDrawIdentity identity;
  FrameTransformSnapshot transform;
  // Constant-velocity prediction of a non-indexed transform, so repeated meshes match
  // on where they will be. Not for indexed draws: PNMTXIDX slot identity pairs those.
  Mat3x4<float> predictedPosition{};
  bool hasPrediction = false;
};

struct Quaternion {
  float x = 0.0f;
  float y = 0.0f;
  float z = 0.0f;
  float w = 1.0f;
};

struct PendingUniformInterpolation {
  size_t currentTransformIndex = 0;
  size_t sourceUniformOffset = 0;
  uint8_t* uniformData = nullptr;
  size_t uniformSize = 0;
  size_t projectionOffset = 0;
  size_t positionOffset = 0;
  size_t normalOffset = 0;
  size_t currentMatrix = 0;
  float weight = 1.0f;
  bool indexedMatrices = false;
};

// Cached-RAM mirror of each staged draw's source uniform block. Avoids reading back
// from D3D12 write-combined staging memory across the interpolation worker pool.
std::vector<uint8_t> s_sourceUniformMirror;

std::vector<FrameTransformEntry> s_previousFrameTransforms;
std::vector<FrameTransformEntry> s_currentFrameTransforms;
absl::flat_hash_map<HashType, std::vector<size_t>> s_previousTransformIndices;
absl::flat_hash_map<HashType, std::vector<size_t>> s_currentTransformIndices;
absl::flat_hash_map<HashType, std::vector<size_t>> s_previousStableTransformIndices;
absl::flat_hash_map<HashType, std::vector<size_t>> s_currentStableTransformIndices;

// Free list for the indexed-matrix snapshots; per-draw heap allocation was the
// hottest cost in this path. Unused slots keep stale data, consumers mask first.
std::vector<std::unique_ptr<FrameTransformSnapshot::IndexedMatrices>> s_indexedMatricesPool;
constexpr size_t kMaximumPooledIndexedMatrices = 4096;

std::unique_ptr<FrameTransformSnapshot::IndexedMatrices> acquire_indexed_matrices() {
  if (s_indexedMatricesPool.empty()) {
    return std::make_unique<FrameTransformSnapshot::IndexedMatrices>();
  }
  auto block = std::move(s_indexedMatricesPool.back());
  s_indexedMatricesPool.pop_back();
  return block;
}

void recycle_transform_entries(std::vector<FrameTransformEntry>& entries) noexcept {
  for (auto& entry : entries) {
    if (entry.transform.indexedMatrices &&
        s_indexedMatricesPool.size() < kMaximumPooledIndexedMatrices) {
      s_indexedMatricesPool.push_back(std::move(entry.transform.indexedMatrices));
    }
  }
  entries.clear();
}

// Whether the frame in s_previousFrameTransforms recorded any palette draw;
// record_interpolation_draw uses it to decide whether staging can pay off.
bool s_previousFrameHasIndexedMatrices = false;
std::atomic<uint32_t> s_auditDirectParticles{0};
std::array<uint64_t, 3> s_auditUnresolvedDetail{}; // unmatched, matched+mask changed, matched+same mask

// Hands the frame that just sealed to the next frame's matching and returns
// the retiring one's matrix blocks to the pool.
void retire_frame_transforms() noexcept {
  s_previousFrameHasIndexedMatrices =
      std::any_of(s_currentFrameTransforms.begin(), s_currentFrameTransforms.end(),
                  [](const FrameTransformEntry& entry) noexcept {
                    return static_cast<bool>(entry.transform.indexedMatrices);
                  });
  s_previousFrameTransforms.swap(s_currentFrameTransforms);
  recycle_transform_entries(s_currentFrameTransforms);
}

// clear() destroys every node, so empty the vectors in place and let a stable scene
// reuse them. Fall back to a real clear once the map outgrows the live set.
void clear_index_map_keep_nodes(absl::flat_hash_map<HashType, std::vector<size_t>>& map,
                                size_t liveEntries) {
  if (map.size() > liveEntries + 256) {
    map.clear();
    return;
  }
  for (auto& entry : map) {
    entry.second.clear();
  }
}
uint32_t s_perspectiveCandidates = 0;
// Candidates that also existed last frame. Freshly spawned effects have no partner
// by definition, so counting them measured spawn churn instead of matcher health.
uint32_t s_perspectiveMatchable = 0;
uint32_t s_perspectiveMatches = 0;
std::vector<PendingUniformInterpolation> s_pendingUniformInterpolations;
std::atomic_bool s_hasInterpolatedFrame{false};
std::atomic_bool s_frameInterpolationReplaySafe{true};
uint32_t s_previousInterpolationFps = 0;

// Adaptive slot count: the target moves at most one step per pacing window, while
// s_activeInterpolationSamples is latched per frame and must not move mid-frame.
std::atomic_uint32_t s_interpolationSampleTarget{0};
std::atomic_uint32_t s_activeInterpolationSamples{0};

// Set when the producer already overran its retrace budget; the next seal then skips
// inserted slots for that one frame, which helps the late frame catch back up.
std::atomic_bool s_dropInterpolationAtSeal{false};

// Windowed backstop for sustained overload. A guest frame that misses its retrace slows the game
// itself, so inserted slots must give way quickly: kPacingReduceMisses late frames inside one window
// drop a slot at once (the old rule waited for 75% of a window, which let a scene that missed ~15%
// of its retraces, e.g. DLSS with 120 FPS interpolation, run the game at ~85% speed indefinitely).
// Slots come back only after clean windows, and a restore that fails again doubles the number of
// clean windows the next attempt needs, so a scene that cannot sustain N slots settles below it
// instead of slowing the game once a second. Single writer: the guest thread (VI present).
std::atomic_uint32_t s_pacingWindowFrames{0};
std::atomic_uint32_t s_pacingWindowMisses{0};
uint32_t s_pacingCleanWindows = 0;
uint32_t s_pacingRestoreWindows = 1;
bool s_pacingTrialRestore = false; // the current target was just restored and is on probation
constexpr uint32_t kPacingWindowFrames = 60; // ~1 second of guest frames
constexpr uint32_t kPacingReduceMisses = 2;
constexpr uint32_t kPacingMaxRestoreWindows = 32;
constexpr uint32_t kPacingTrustedWindows = 10; // clean windows after which a restored level is trusted

// Frame-rate configuration (see aurora_set_frame_rate). Written from any thread, read by the
// producer when it plans a frame.
std::atomic_uint32_t s_rateMode{AURORA_FRAME_RATE_OFF};
std::atomic_uint32_t s_rateFixedFps{0};
std::atomic_uint32_t s_rateCapFps{1000};
// EMA of the render worker's per-present cost; the uncapped mode derives its rate from it.
std::atomic_uint64_t s_presentCostNanos{0};
std::atomic_bool s_gridReset{true};
std::atomic_uint32_t s_diagFrameRateMode{AURORA_FRAME_RATE_OFF};
std::atomic<float> s_diagPlannedFps{0.f};
std::atomic_uint32_t s_diagPlannedPresents{0};
// Producer thread only: position, in guest-frame fractions from the start of the next guest frame,
// of the next point on the present grid, and the plan of the frame being recorded.
double s_gridPos = 1.0;
gfx::InterpolationPlan s_plan;

constexpr uint32_t kHardCapFps = 1000;
constexpr uint32_t kUncappedStartSamples = 3;
constexpr double kUncappedCostHeadroom = 0.8;
constexpr double kGridSnap = 1.0e-4;

uint32_t slots_for_fps(uint32_t fps) noexcept {
  // Present points per guest frame at `fps`, minus the native frame when the grid lands on it.
  const uint32_t points = (fps + 59) / 60;
  return std::min(points > 0 ? points - 1 : 0u, MaxInterpolatedFrames);
}

uint32_t maximum_interpolation_samples() noexcept {
  const auto mode = static_cast<AuroraFrameRateMode>(s_rateMode.load(std::memory_order_acquire));
  const uint32_t cap = s_rateCapFps.load(std::memory_order_acquire);
  switch (mode) {
  case AURORA_FRAME_RATE_FIXED:
    return slots_for_fps(std::min(s_rateFixedFps.load(std::memory_order_acquire), cap));
  case AURORA_FRAME_RATE_DISPLAY: {
    const uint64_t period = window::refresh_period_nanos();
    const uint32_t hz = period ? static_cast<uint32_t>(std::lround(1.e9 / period)) : 60u;
    return slots_for_fps(std::min(cap, hz));
  }
  case AURORA_FRAME_RATE_UNCAPPED:
    return slots_for_fps(cap);
  default:
    return 0;
  }
}

uint32_t initial_interpolation_samples() noexcept {
  const uint32_t maximum = maximum_interpolation_samples();
  // Uncapped has no natural ceiling, so it ramps up through the pacing controller instead of
  // staging the full slot count on the first frame.
  return s_rateMode.load(std::memory_order_acquire) == AURORA_FRAME_RATE_UNCAPPED
             ? std::min(maximum, kUncappedStartSamples)
             : maximum;
}

// Target present rate for the next guest frame after the display, VSync, slot-budget and cap limits.
double effective_target_fps(uint32_t sampleBudget) noexcept {
  const auto mode = static_cast<AuroraFrameRateMode>(s_rateMode.load(std::memory_order_acquire));
  if (mode == AURORA_FRAME_RATE_OFF) {
    return 60.0;
  }
  const uint64_t period = window::refresh_period_nanos();
  const double displayHz = period != 0 ? 1.0e9 / static_cast<double>(period) : 0.0;
  // Same rule as presentation::display_shows_interpolation: a display that cannot show frames between
  // two native frames gets native pacing.
  if (displayHz > 0.0 && displayHz <= 63.2) {
    return 60.0;
  }
  double fps = 60.0;
  switch (mode) {
  case AURORA_FRAME_RATE_FIXED:
    fps = static_cast<double>(s_rateFixedFps.load(std::memory_order_acquire));
    // A blocking present cannot go faster than the display.
    if (webgpu::vsync_enabled() && displayHz > 0.0) {
      fps = std::min(fps, displayHz);
    }
    break;
  case AURORA_FRAME_RATE_DISPLAY:
    fps = displayHz > 0.0 ? displayHz : 60.0;
    break;
  case AURORA_FRAME_RATE_UNCAPPED: {
    const uint64_t cost = s_presentCostNanos.load(std::memory_order_acquire);
    fps = cost != 0 ? kUncappedCostHeadroom * 1.0e9 / static_cast<double>(cost) : 120.0;
    break;
  }
  default:
    break;
  }
  fps = std::min(fps, static_cast<double>(s_rateCapFps.load(std::memory_order_acquire)));
  // VRR limiter: keep presents inside the display's variable-refresh window (refresh - margin).
  if (const double vrrLimit = gfx::presentation::vrr_limit_fps(); vrrLimit > 0.0) {
    fps = std::min(fps, vrrLimit);
  }
  fps = std::min(fps, 60.0 * (std::min(sampleBudget, MaxInterpolatedFrames) + 1));
  return std::max(fps, 60.0);
}

// Lays the next guest frame's present points on a continuous grid of period 60/fps guest frames, so
// the presented cadence is exactly `fps` whether or not it is a multiple of 60.
void plan_frame(uint32_t sampleBudget) noexcept {
  if (native_scene_enabled()) { s_plan = {}; s_plan.nativeShown = true; return; }
  const double fps = effective_target_fps(sampleBudget);
  if (sampleBudget == 0 || fps <= 60.0 + kGridSnap) {
    // At native 60 Hz (or when the pacing budget drops to 0 slots), reset the phase so we
    // present every native frame directly instead of carrying a half-phase interpolated slot
    // that hides nativeShown and stalls presentation if the slot guard drops it.
    s_gridPos = 1.0;
    s_plan = {};
    s_plan.nativeShown = true;
    s_plan.step = 1.0f;
    s_diagPlannedFps.store(60.0f, std::memory_order_relaxed);
    s_diagPlannedPresents.store(1u, std::memory_order_relaxed);
    return;
  }
  const double step = 60.0 / fps;
  if (s_gridReset.exchange(false, std::memory_order_acq_rel)) {
    s_gridPos = step;
  }
  double position = std::clamp(s_gridPos, 1.0e-6, step);
  std::array<float, MaxInterpolatedFrames + 1> points{};
  uint32_t count = 0;
  while (count < points.size()) {
    double weight = position;
    if (weight > 1.0 + kGridSnap) {
      break;
    }
    if (weight > 1.0 - kGridSnap) {
      weight = 1.0;
    }
    points[count++] = static_cast<float>(weight);
    position = weight + step;
  }
  s_gridPos = position > 1.0 + kGridSnap ? position - 1.0 : step;

  const bool nativeOnGrid = count != 0 && points[count - 1] == 1.0f;
  uint32_t slots = nativeOnGrid ? count - 1 : count;
  slots = std::min(slots, MaxInterpolatedFrames);
  s_plan = {};
  s_plan.slots = slots;
  s_plan.nativeShown = nativeOnGrid || slots == 0;
  s_plan.step = static_cast<float>(step);
  for (uint32_t i = 0; i < slots; ++i) {
    s_plan.weight[i] = points[i];
  }
  s_diagPlannedFps.store(static_cast<float>(fps), std::memory_order_relaxed);
  s_diagPlannedPresents.store(slots + (s_plan.nativeShown ? 1u : 0u), std::memory_order_relaxed);
}

constexpr float kMinimumScale = 1.0e-5f;
constexpr float kMaximumTranslationPerFrame = 1500.0f;
constexpr float kMinimumQuaternionDot = 0.70710678f;
constexpr size_t kNoPreparedPair = std::numeric_limits<size_t>::max();

HashType combine_identity(HashType first, HashType second) noexcept {
  return xxh3_hash(second, first);
}

HashType stable_identity(const FrameInterpolationDrawIdentity& identity) noexcept {
  return combine_identity(combine_identity(identity.pipeline, identity.texture),
                          identity.matrixTopology);
}

float dot3(const std::array<float, 3>& a, const std::array<float, 3>& b) noexcept {
  return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

std::array<float, 3> cross3(const std::array<float, 3>& a, const std::array<float, 3>& b) noexcept {
  return {
      a[1] * b[2] - a[2] * b[1],
      a[2] * b[0] - a[0] * b[2],
      a[0] * b[1] - a[1] * b[0],
  };
}

Quaternion quaternion_from_rotation(const std::array<std::array<float, 3>, 3>& m) noexcept {
  Quaternion q;
  const float trace = m[0][0] + m[1][1] + m[2][2];
  if (trace > 0.0f) {
    const float s = std::sqrt(trace + 1.0f) * 2.0f;
    q.w = 0.25f * s;
    q.x = (m[2][1] - m[1][2]) / s;
    q.y = (m[0][2] - m[2][0]) / s;
    q.z = (m[1][0] - m[0][1]) / s;
  } else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
    const float s = std::sqrt(1.0f + m[0][0] - m[1][1] - m[2][2]) * 2.0f;
    q.w = (m[2][1] - m[1][2]) / s;
    q.x = 0.25f * s;
    q.y = (m[0][1] + m[1][0]) / s;
    q.z = (m[0][2] + m[2][0]) / s;
  } else if (m[1][1] > m[2][2]) {
    const float s = std::sqrt(1.0f + m[1][1] - m[0][0] - m[2][2]) * 2.0f;
    q.w = (m[0][2] - m[2][0]) / s;
    q.x = (m[0][1] + m[1][0]) / s;
    q.y = 0.25f * s;
    q.z = (m[1][2] + m[2][1]) / s;
  } else {
    const float s = std::sqrt(1.0f + m[2][2] - m[0][0] - m[1][1]) * 2.0f;
    q.w = (m[1][0] - m[0][1]) / s;
    q.x = (m[0][2] + m[2][0]) / s;
    q.y = (m[1][2] + m[2][1]) / s;
    q.z = 0.25f * s;
  }
  return q;
}

bool decompose_affine(const Mat3x4<float>& matrix, std::array<std::array<float, 3>, 3>& rotation,
                      std::array<float, 3>& scale, std::array<float, 3>& translation,
                      Quaternion& quaternion) noexcept {
  const std::array<Vec4<float>, 3> rows{matrix.m0, matrix.m1, matrix.m2};
  // V*T*R*S puts non-uniform model scale on the columns, so scale must be read off the
  // columns; row extraction misreads R*S as shear whenever the rotation tilts an axis.
  for (size_t row = 0; row < 3; ++row) {
    translation[row] = rows[row].w();
    if (!std::isfinite(translation[row])) {
      return false;
    }
  }
  for (size_t column = 0; column < 3; ++column) {
    const float x = rows[0][column];
    const float y = rows[1][column];
    const float z = rows[2][column];
    scale[column] = std::sqrt(x * x + y * y + z * z);
    if (!std::isfinite(scale[column]) || scale[column] < kMinimumScale) {
      return false;
    }
    rotation[0][column] = x / scale[column];
    rotation[1][column] = y / scale[column];
    rotation[2][column] = z / scale[column];
  }

  const auto rotationColumn = [&rotation](size_t column) noexcept {
    return std::array<float, 3>{rotation[0][column], rotation[1][column], rotation[2][column]};
  };
  if (std::abs(dot3(rotationColumn(0), rotationColumn(1))) > 0.05f ||
      std::abs(dot3(rotationColumn(0), rotationColumn(2))) > 0.05f ||
      std::abs(dot3(rotationColumn(1), rotationColumn(2))) > 0.05f) {
    return false;
  }

  const float determinant = dot3(rotation[0], cross3(rotation[1], rotation[2]));
  if (!std::isfinite(determinant) || std::abs(std::abs(determinant) - 1.0f) > 0.1f) {
    return false;
  }
  if (determinant < 0.0f) {
    scale[0] = -scale[0];
    for (size_t row = 0; row < 3; ++row) {
      rotation[row][0] = -rotation[row][0];
    }
  }

  quaternion = quaternion_from_rotation(rotation);
  return std::isfinite(quaternion.x) && std::isfinite(quaternion.y) && std::isfinite(quaternion.z) &&
         std::isfinite(quaternion.w);
}

std::array<std::array<float, 3>, 3> rotation_from_quaternion(const Quaternion& q) noexcept {
  const float xx = q.x * q.x;
  const float yy = q.y * q.y;
  const float zz = q.z * q.z;
  const float xy = q.x * q.y;
  const float xz = q.x * q.z;
  const float yz = q.y * q.z;
  const float wx = q.w * q.x;
  const float wy = q.w * q.y;
  const float wz = q.w * q.z;
  return {{
      {{1.0f - 2.0f * (yy + zz), 2.0f * (xy - wz), 2.0f * (xz + wy)}},
      {{2.0f * (xy + wz), 1.0f - 2.0f * (xx + zz), 2.0f * (yz - wx)}},
      {{2.0f * (xz - wy), 2.0f * (yz + wx), 1.0f - 2.0f * (xx + yy)}},
  }};
}

struct PreparedAffinePair {
  Mat3x4<float> previous{};
  Mat3x4<float> current{};
  std::array<float, 3> previousScale{};
  std::array<float, 3> currentScale{};
  std::array<float, 3> previousTranslation{};
  std::array<float, 3> currentTranslation{};
  Quaternion previousQuaternion{};
  Quaternion currentQuaternion{};
  bool linear = false;
  bool identical = false;
  bool valid = false;
};

struct PreparedTransformInterpolation {
  size_t nonIndexedPairOffset = kNoPreparedPair;
  std::array<size_t, MaxPnMtx> indexedPairOffsets{};
  // Previous-frame entry the projection interpolates from. For a draw that borrowed
  // its matrices from a sibling, that is the sibling's partner.
  size_t previousProjectionEntry = kNoPreparedPair;
  bool indexedValid = false;

  PreparedTransformInterpolation() {
    indexedPairOffsets.fill(kNoPreparedPair);
  }
};

PreparedAffinePair prepare_affine_pair(const Mat3x4<float>& previous,
                                       const Mat3x4<float>& current) noexcept {
  PreparedAffinePair pair{.previous = previous, .current = current};
  if (std::memcmp(&previous, &current, sizeof(current)) == 0) {
    pair.identical = true;
    pair.valid = true;
    return pair;
  }

  std::array<std::array<float, 3>, 3> previousRotation{};
  std::array<std::array<float, 3>, 3> currentRotation{};
  if (!decompose_affine(previous, previousRotation, pair.previousScale,
                        pair.previousTranslation, pair.previousQuaternion) ||
      !decompose_affine(current, currentRotation, pair.currentScale,
                        pair.currentTranslation, pair.currentQuaternion)) {
    return pair;
  }

  float translationDeltaSquared = 0.0f;
  for (size_t i = 0; i < 3; ++i) {
    const float delta = pair.currentTranslation[i] - pair.previousTranslation[i];
    translationDeltaSquared += delta * delta;
  }
  if (!std::isfinite(translationDeltaSquared) ||
      translationDeltaSquared > kMaximumTranslationPerFrame * kMaximumTranslationPerFrame) {
    return pair;
  }

  float quaternionDot = pair.previousQuaternion.x * pair.currentQuaternion.x +
                        pair.previousQuaternion.y * pair.currentQuaternion.y +
                        pair.previousQuaternion.z * pair.currentQuaternion.z +
                        pair.previousQuaternion.w * pair.currentQuaternion.w;
  if (quaternionDot < 0.0f) {
    pair.currentQuaternion.x = -pair.currentQuaternion.x;
    pair.currentQuaternion.y = -pair.currentQuaternion.y;
    pair.currentQuaternion.z = -pair.currentQuaternion.z;
    pair.currentQuaternion.w = -pair.currentQuaternion.w;
    quaternionDot = -quaternionDot;
  }
  if (!std::isfinite(quaternionDot) || quaternionDot < kMinimumQuaternionDot) {
    return pair;
  }
  pair.valid = true;
  return pair;
}

// Indexed matrices are final palette transforms, so interpolate coefficients instead
// of decomposing: ((1-t)M0 + tM1)v keeps a shared mesh boundary shared.
PreparedAffinePair prepare_indexed_pair(const Mat3x4<float>& previous,
                                        const Mat3x4<float>& current) noexcept {
  PreparedAffinePair pair{
      .previous = previous,
      .current = current,
      .linear = true,
  };
  if (std::memcmp(&previous, &current, sizeof(current)) == 0) {
    pair.identical = true;
    pair.valid = true;
    return pair;
  }

  const std::array<Vec4<float>, 3> previousRows{previous.m0, previous.m1, previous.m2};
  const std::array<Vec4<float>, 3> currentRows{current.m0, current.m1, current.m2};
  for (size_t row = 0; row < 3; ++row) {
    for (size_t column = 0; column < 4; ++column) {
      if (!std::isfinite(previousRows[row][column]) ||
          !std::isfinite(currentRows[row][column])) {
        return pair;
      }
    }
  }

  const float dx = current.m0.w() - previous.m0.w();
  const float dy = current.m1.w() - previous.m1.w();
  const float dz = current.m2.w() - previous.m2.w();
  const float translationDeltaSquared = dx * dx + dy * dy + dz * dz;
  if (!(translationDeltaSquared <=
        kMaximumTranslationPerFrame * kMaximumTranslationPerFrame)) {
    return pair;
  }
  pair.valid = true;
  return pair;
}

bool evaluate_affine_pair(const PreparedAffinePair& pair, float weight,
                          Mat3x4<float>& output) noexcept {
  if (!pair.valid || pair.identical) {
    output = pair.current;
    return pair.valid;
  }

  if (pair.linear) {
    const std::array<const Vec4<float>*, 3> previousRows{
        &pair.previous.m0, &pair.previous.m1, &pair.previous.m2};
    const std::array<const Vec4<float>*, 3> currentRows{
        &pair.current.m0, &pair.current.m1, &pair.current.m2};
    const std::array<Vec4<float>*, 3> outputRows{&output.m0, &output.m1, &output.m2};
    for (size_t row = 0; row < 3; ++row) {
      for (size_t column = 0; column < 4; ++column) {
        const float before = (*previousRows[row])[column];
        (*outputRows[row])[column] =
            before + ((*currentRows[row])[column] - before) * weight;
      }
    }
    return true;
  }

  // Consecutive 60 Hz transforms stay in one hemisphere and within 90 degrees, so
  // normalized lerp is stable and skips three transcendentals per matrix.
  const float previousWeight = 1.0f - weight;
  const float currentWeight = weight;
  Quaternion interpolated{
      pair.previousQuaternion.x * previousWeight + pair.currentQuaternion.x * currentWeight,
      pair.previousQuaternion.y * previousWeight + pair.currentQuaternion.y * currentWeight,
      pair.previousQuaternion.z * previousWeight + pair.currentQuaternion.z * currentWeight,
      pair.previousQuaternion.w * previousWeight + pair.currentQuaternion.w * currentWeight,
  };
  const float quaternionLength = std::sqrt(interpolated.x * interpolated.x +
                                           interpolated.y * interpolated.y +
                                           interpolated.z * interpolated.z +
                                           interpolated.w * interpolated.w);
  if (!std::isfinite(quaternionLength) || quaternionLength < kMinimumScale) {
    output = pair.current;
    return false;
  }
  interpolated.x /= quaternionLength;
  interpolated.y /= quaternionLength;
  interpolated.z /= quaternionLength;
  interpolated.w /= quaternionLength;

  const auto interpolatedRotation = rotation_from_quaternion(interpolated);
  std::array<float, 3> interpolatedScale{};
  std::array<float, 3> interpolatedTranslation{};
  for (size_t i = 0; i < 3; ++i) {
    interpolatedScale[i] = pair.previousScale[i] +
                           (pair.currentScale[i] - pair.previousScale[i]) * weight;
    interpolatedTranslation[i] =
        pair.previousTranslation[i] +
        (pair.currentTranslation[i] - pair.previousTranslation[i]) * weight;
  }
  // Column scale mirrors decompose_affine: the reconstruction is R*S, with
  // each scale component applied down its column.
  output = {
      {interpolatedRotation[0][0] * interpolatedScale[0],
       interpolatedRotation[0][1] * interpolatedScale[1],
       interpolatedRotation[0][2] * interpolatedScale[2], interpolatedTranslation[0]},
      {interpolatedRotation[1][0] * interpolatedScale[0],
       interpolatedRotation[1][1] * interpolatedScale[1],
       interpolatedRotation[1][2] * interpolatedScale[2], interpolatedTranslation[1]},
      {interpolatedRotation[2][0] * interpolatedScale[0],
       interpolatedRotation[2][1] * interpolatedScale[1],
       interpolatedRotation[2][2] * interpolatedScale[2], interpolatedTranslation[2]},
  };
  return true;
}

bool interpolate_affine_impl(const Mat3x4<float>& previous, const Mat3x4<float>& current,
                             float weight, Mat3x4<float>& output) noexcept {
  return evaluate_affine_pair(prepare_affine_pair(previous, current), weight, output);
}

Mat4x4<float> interpolate_projection(const Mat4x4<float>& previous, const Mat4x4<float>& current,
                                     float weight) noexcept {
  Mat4x4<float> result = current;
  for (size_t row = 0; row < 4; ++row) {
    for (size_t column = 0; column < 4; ++column) {
      const float before = previous[row][column];
      const float after = current[row][column];
      if (std::isfinite(before) && std::isfinite(after)) {
        result[row][column] = before + (after - before) * weight;
      }
    }
  }
  return result;
}
} // namespace

bool interpolate_transform(const Mat3x4<float>& previous, const Mat3x4<float>& current,
                           float weight, Mat3x4<float>& output) noexcept {
  return interpolate_affine_impl(previous, current, std::clamp(weight, 0.0f, 1.0f), output);
}

bool interpolate_transform_midpoint(const Mat3x4<float>& previous, const Mat3x4<float>& current,
                                    Mat3x4<float>& output) noexcept {
  return interpolate_transform(previous, current, 0.5f, output);
}

bool interpolate_indexed_transform(const Mat3x4<float>& previous,
                                   const Mat3x4<float>& current, float weight,
                                   Mat3x4<float>& output) noexcept {
  return evaluate_affine_pair(prepare_indexed_pair(previous, current),
                              std::clamp(weight, 0.0f, 1.0f), output);
}

float transform_match_distance_squared(const Mat3x4<float>& previous,
                                       const Mat3x4<float>& current) noexcept {
  // Translation dominates in game units; the 3x3 part only breaks ties between
  // repeated meshes at the same origin. IEEE-754 guarantees any NaN/Inf input
  // makes `distance` non-finite (compiled with -fno-finite-math-only).
  const auto rowDiffSq = [](const Vec4<float>& a, const Vec4<float>& b) noexcept {
    const double d0 = static_cast<double>(b[0]) - static_cast<double>(a[0]);
    const double d1 = static_cast<double>(b[1]) - static_cast<double>(a[1]);
    const double d2 = static_cast<double>(b[2]) - static_cast<double>(a[2]);
    const double d3 = static_cast<double>(b[3]) - static_cast<double>(a[3]);
    return d0 * d0 + d1 * d1 + d2 * d2 + d3 * d3;
  };
  const double distance = rowDiffSq(previous.m0, current.m0) + rowDiffSq(previous.m1, current.m1) +
                          rowDiffSq(previous.m2, current.m2);
  if (!std::isfinite(distance) || distance > std::numeric_limits<float>::max()) {
    return std::numeric_limits<float>::infinity();
  }
  return static_cast<float>(distance);
}

namespace {
// Translation-only delta, matching the kMaximumTranslationPerFrame gate. Non-finite
// inputs propagate NaN; callers compare with `<=` so NaN fails the gate.
float translation_delta_squared(const Mat3x4<float>& previous,
                                const Mat3x4<float>& current) noexcept {
  const float dx = current.m0.w() - previous.m0.w();
  const float dy = current.m1.w() - previous.m1.w();
  const float dz = current.m2.w() - previous.m2.w();
  return dx * dx + dy * dy + dz * dz;
}

// Skinned (PNMTXIDX) draws used to bypass the translation gate, and a lone previous/current pair was
// accepted unconditionally. When one instance of a repeated skinned mesh (e.g. stage 2's harpoon
// riders) leaves and another appears, that paired two different objects and the interpolated frames
// blended one into the other: stretched bodies and long rope lines for one frame. A pair is plausible
// only if its joint centroid moved within the per-frame gate and the joints kept their layout around
// it: the squared residual over the mean squared radius is 2(1 - cos t) for a rotation by t, so 0.27
// allows about 30 degrees (or ~1.5x scale) per guest frame.
bool indexed_pair_plausible(const FrameTransformSnapshot& previous, const FrameTransformSnapshot& current) noexcept {
  if (!previous.indexedMatrices || !current.indexedMatrices || previous.usedMatrixMask != current.usedMatrixMask ||
      current.usedMatrixMask == 0) {
    return false;
  }
  const auto& prevIdx = *previous.indexedMatrices;
  const auto& currIdx = *current.indexedMatrices;
  const double count = static_cast<double>(currIdx.slotCount);
  const double invCount = 1.0 / count;
  const double before0 = prevIdx.posSum[0] * invCount;
  const double before1 = prevIdx.posSum[1] * invCount;
  const double before2 = prevIdx.posSum[2] * invCount;
  const double after0 = currIdx.posSum[0] * invCount;
  const double after1 = currIdx.posSum[1] * invCount;
  const double after2 = currIdx.posSum[2] * invCount;
  const double md0 = after0 - before0;
  const double md1 = after1 - before1;
  const double md2 = after2 - before2;
  const double moved = md0 * md0 + md1 * md1 + md2 * md2;
  if (!(moved <= double(kMaximumTranslationPerFrame) * kMaximumTranslationPerFrame)) return false;
  // Per joint as well as overall: when a slot holds a different bone than last frame, the averages
  // barely move but that one joint (and every vertex on it) is blended from another bone's place.
  double jointResidual[MaxPnMtx];
  double jointRadius[MaxPnMtx];
  double residual = 0, extent = 0;
  uint32_t mask = current.usedMatrixMask;
  while (mask != 0) {
    const unsigned i = static_cast<unsigned>(std::countr_zero(mask));
    mask &= mask - 1u;
    const auto& bp = prevIdx.position[i];
    const auto& ap = currIdx.position[i];
    const double x0 = static_cast<double>(ap.m0.w()) - after0;
    const double y0 = static_cast<double>(bp.m0.w()) - before0;
    const double x1 = static_cast<double>(ap.m1.w()) - after1;
    const double y1 = static_cast<double>(bp.m1.w()) - before1;
    const double x2 = static_cast<double>(ap.m2.w()) - after2;
    const double y2 = static_cast<double>(bp.m2.w()) - before2;
    const double d0 = x0 - y0, d1 = x1 - y1, d2 = x2 - y2;
    const double jr = d0 * d0 + d1 * d1 + d2 * d2;
    const double jrad = 0.5 * (x0 * x0 + y0 * y0 + x1 * x1 + y1 * y1 + x2 * x2 + y2 * y2);
    jointResidual[i] = jr;
    jointRadius[i] = jrad;
    residual += jr;
    extent += jrad;
  }
  if (!std::isfinite(residual) || residual > 0.27 * extent + 1e-6 * count) return false;
  const double meanRadius = extent * invCount;
  mask = current.usedMatrixMask;
  while (mask != 0) {
    const unsigned i = static_cast<unsigned>(std::countr_zero(mask));
    mask &= mask - 1u;
    if (jointResidual[i] > 0.27 * (jointRadius[i] + meanRadius) + 1e-6) return false;
  }
  return true;
}

// Same gate for any pair: rigid draws by translation, skinned draws by indexed_pair_plausible.
bool snapshot_pair_plausible(const FrameTransformSnapshot& previous, const FrameTransformSnapshot& current) noexcept {
  if (static_cast<bool>(previous.indexedMatrices) != static_cast<bool>(current.indexedMatrices)) return false;
  if (current.indexedMatrices) return indexed_pair_plausible(previous, current);
  return translation_delta_squared(previous.position, current.position) <=
         kMaximumTranslationPerFrame * kMaximumTranslationPerFrame;
}

// 2*current - previous. Not a valid rigid transform, but it is only a matching
// reference and its one-frame error stays far below instance spacing.
Mat3x4<float> extrapolate_transform(const Mat3x4<float>& previous,
                                    const Mat3x4<float>& current) noexcept {
  Mat3x4<float> predicted{};
  const std::array<const Vec4<float>*, 3> previousRows{&previous.m0, &previous.m1, &previous.m2};
  const std::array<const Vec4<float>*, 3> currentRows{&current.m0, &current.m1, &current.m2};
  const std::array<Vec4<float>*, 3> predictedRows{&predicted.m0, &predicted.m1, &predicted.m2};
  for (size_t row = 0; row < 3; ++row) {
    for (size_t column = 0; column < 4; ++column) {
      (*predictedRows[row])[column] =
          2.0f * (*currentRows[row])[column] - (*previousRows[row])[column];
    }
  }
  return predicted;
}
} // namespace

float snapshot_match_distance_squared(const FrameTransformEntry& previousEntry,
                                      const FrameTransformSnapshot& current) noexcept {
  const FrameTransformSnapshot& previous = previousEntry.transform;
  if (static_cast<bool>(previous.indexedMatrices) != static_cast<bool>(current.indexedMatrices)) {
    return std::numeric_limits<float>::infinity();
  }
  if (!current.indexedMatrices) {
    // Match against the predicted position, falling back to the last known one for
    // entries with no motion history.
    const Mat3x4<float>& reference =
        previousEntry.hasPrediction ? previousEntry.predictedPosition : previous.position;
    return transform_match_distance_squared(reference, current.position);
  }

  if (previous.usedMatrixMask == 0 || current.usedMatrixMask == 0) {
    return std::numeric_limits<float>::infinity();
  }

  // PNMTXIDX is an absolute palette slot baked into the vertices, so nearest matching
  // swaps joint histories. A changed mask has no safe correspondence: leave the draw.
  if (previous.usedMatrixMask != current.usedMatrixMask || !indexed_pair_plausible(previous, current)) {
    return std::numeric_limits<float>::infinity();
  }

  double distance = 0.0;
  size_t matchedMatrices = 0;
  uint32_t mask = current.usedMatrixMask;
  while (mask != 0) {
    const size_t currentIndex = static_cast<size_t>(std::countr_zero(mask));
    mask &= mask - 1u;
    const float matrixDistance = transform_match_distance_squared(
        previous.indexedMatrices->position[currentIndex],
        current.indexedMatrices->position[currentIndex]);
    if (!std::isfinite(matrixDistance)) {
      return std::numeric_limits<float>::infinity();
    }
    distance += matrixDistance;
    ++matchedMatrices;
  }
  if (matchedMatrices == 0 || !std::isfinite(distance) ||
      distance > std::numeric_limits<float>::max()) {
    return std::numeric_limits<float>::infinity();
  }
  return static_cast<float>(distance / static_cast<double>(matchedMatrices));
}

void set_frame_interpolation_fps(uint32_t targetFps) noexcept {
  set_frame_rate(targetFps > 60 ? AURORA_FRAME_RATE_FIXED : AURORA_FRAME_RATE_OFF, targetFps,
                 s_rateCapFps.load(std::memory_order_acquire));
}

void get_frame_rate(AuroraFrameRateMode& mode, uint32_t& fixedFps, uint32_t& capFps) noexcept {
  mode = static_cast<AuroraFrameRateMode>(s_rateMode.load(std::memory_order_acquire));
  fixedFps = s_rateFixedFps.load(std::memory_order_acquire);
  capFps = s_rateCapFps.load(std::memory_order_acquire);
}

gfx::InterpolationPlan current_interpolation_plan() noexcept { return s_plan; }

void report_present_cost(uint64_t nanos) noexcept {
  // Single writer (the render worker), so a plain load/store EMA is race-free.
  const uint64_t previous = s_presentCostNanos.load(std::memory_order_relaxed);
  nanos = std::max<uint64_t>(nanos, 1);
  // Fast attack, slow release: the slot budget in the render worker must not underestimate a
  // present that just became expensive (it would let slots delay the native frame).
  s_presentCostNanos.store(previous == 0 || nanos > previous ? nanos : previous - previous / 8 + nanos / 8,
                           std::memory_order_release);
}

void decay_present_cost() noexcept {
  // Called when the budget skipped every slot of a frame: no new samples arrive then, so let the
  // estimate fall until a slot fits again and re-measures the real cost.
  const uint64_t previous = s_presentCostNanos.load(std::memory_order_relaxed);
  s_presentCostNanos.store(previous - previous / 16, std::memory_order_release);
}

uint64_t present_cost_nanos() noexcept { return s_presentCostNanos.load(std::memory_order_acquire); }

void set_frame_rate(AuroraFrameRateMode mode, uint32_t fixedFps, uint32_t capFps) noexcept {
  capFps = capFps == 0 ? kHardCapFps : std::clamp(capFps, 60u, kHardCapFps);
  if (mode == AURORA_FRAME_RATE_FIXED && fixedFps <= 60) {
    mode = AURORA_FRAME_RATE_OFF;
  }
  if (mode != AURORA_FRAME_RATE_FIXED && mode != AURORA_FRAME_RATE_DISPLAY && mode != AURORA_FRAME_RATE_UNCAPPED) {
    mode = AURORA_FRAME_RATE_OFF;
  }
  fixedFps = std::min(fixedFps, kHardCapFps);
  s_rateCapFps.store(capFps, std::memory_order_release);
  s_rateFixedFps.store(fixedFps, std::memory_order_release);
  s_rateMode.store(mode, std::memory_order_release);
  s_diagFrameRateMode.store(mode, std::memory_order_relaxed);
  s_presentCostNanos.store(0, std::memory_order_release);
  s_gridReset.store(true, std::memory_order_release);
  webgpu::set_present_uncapped(mode == AURORA_FRAME_RATE_UNCAPPED);
  const uint32_t active =
      mode == AURORA_FRAME_RATE_OFF ? 0u : (mode == AURORA_FRAME_RATE_FIXED ? std::min(fixedFps, capFps) : capFps);
  detail::g_frameInterpolationFps.store(active, std::memory_order_release);
  // Start at the configured quality; the controller backs off from here (and, for uncapped, climbs).
  s_interpolationSampleTarget.store(initial_interpolation_samples(), std::memory_order_release);
  s_dropInterpolationAtSeal.store(false, std::memory_order_release);
  s_pacingWindowFrames.store(0, std::memory_order_release);
  s_pacingWindowMisses.store(0, std::memory_order_release);
  s_pacingCleanWindows = 0;
  s_pacingRestoreWindows = 1;
  s_pacingTrialRestore = false;
  // A reconfiguration starts a fresh diagnostic window.
  s_diagFramesSealed.store(0, std::memory_order_relaxed);
  s_diagFramesLowMatch.store(0, std::memory_order_relaxed);
  s_diagFramesReplayUnsafe.store(0, std::memory_order_relaxed);
  s_diagSlotReductions.store(0, std::memory_order_relaxed);
  s_diagLateSealDrops.store(0, std::memory_order_relaxed);
}

void report_producer_paced(bool paced) noexcept {
  const uint32_t maximumSamples = maximum_interpolation_samples();
  if (maximumSamples == 0) {
    s_dropInterpolationAtSeal.store(false, std::memory_order_release);
    s_pacingWindowFrames.store(0, std::memory_order_release);
    s_pacingWindowMisses.store(0, std::memory_order_release);
    s_interpolationSampleTarget.store(0, std::memory_order_release);
    s_pacingCleanWindows = 0;
    s_pacingTrialRestore = false;
    return;
  }

  // Per-frame decision, no streaks: a late frame seals without its inserted slots and
  // the next one is back at full count. See s_dropInterpolationAtSeal.
  s_dropInterpolationAtSeal.store(!paced, std::memory_order_release);

  const uint32_t frames = s_pacingWindowFrames.load(std::memory_order_acquire) + 1;
  const uint32_t misses =
      s_pacingWindowMisses.load(std::memory_order_acquire) + (paced ? 0u : 1u);
  const bool overloaded = misses >= kPacingReduceMisses;
  if (frames < kPacingWindowFrames && !overloaded) {
    s_pacingWindowFrames.store(frames, std::memory_order_release);
    s_pacingWindowMisses.store(misses, std::memory_order_release);
    return;
  }
  // Window complete (or cut short by overload): adjust the target one step at most, then start over.
  uint32_t target =
      std::min(s_interpolationSampleTarget.load(std::memory_order_acquire), maximumSamples);
  if (overloaded) {
    s_pacingCleanWindows = 0;
    if (target > 0) {
      --target;
      if (s_pacingTrialRestore) {
        // The level just restored could not hold 60 Hz either: wait longer before the next try.
        s_pacingRestoreWindows = std::min(s_pacingRestoreWindows * 2, kPacingMaxRestoreWindows);
      }
      s_diagSlotReductions.fetch_add(1, std::memory_order_relaxed);
      Log.info("interpolation slots reduced to {}: {}/{} frames overran their retrace budget (next restore after {} "
               "clean windows)",
               target, misses, frames, s_pacingRestoreWindows);
    }
    s_pacingTrialRestore = false;
  } else if (misses == 0) {
    ++s_pacingCleanWindows;
    if (s_pacingTrialRestore && s_pacingCleanWindows >= kPacingTrustedWindows) {
      s_pacingTrialRestore = false;
      s_pacingRestoreWindows = 1;
    }
    if (target < maximumSamples && s_pacingCleanWindows >= s_pacingRestoreWindows) {
      ++target;
      s_pacingCleanWindows = 0;
      s_pacingTrialRestore = true;
      Log.info("interpolation slots restored to {} after a clean window", target);
    }
  } else {
    s_pacingCleanWindows = 0;
  }
  s_interpolationSampleTarget.store(target, std::memory_order_release);
  s_pacingWindowFrames.store(0, std::memory_order_release);
  s_pacingWindowMisses.store(0, std::memory_order_release);
}

void begin_frame_interpolation() noexcept {
  begin_native_scene();
  const uint32_t targetFps = frame_interpolation_fps();
  if (targetFps != s_previousInterpolationFps) {
    recycle_transform_entries(s_previousFrameTransforms);
    s_previousInterpolationFps = targetFps;
  }
  // Latch the slot count for the frame starting here; see s_activeInterpolationSamples
  // for why it cannot move again until the seal.
  plan_frame(std::min(s_interpolationSampleTarget.load(std::memory_order_acquire),
                      maximum_interpolation_samples()));
  s_activeInterpolationSamples.store(targetFps == 0 ? 0u : s_plan.slots, std::memory_order_release);
  // Normally empty (finalize swapped and recycled); an aborted frame can leave
  // entries behind, whose matrix blocks go back to the pool here.
  recycle_transform_entries(s_currentFrameTransforms);
  // Keep buckets, nodes and capacities across frames so a stable race scene does not
  // pay thousands of small allocations every frame.
  clear_index_map_keep_nodes(s_previousTransformIndices, s_previousFrameTransforms.size());
  clear_index_map_keep_nodes(s_previousStableTransformIndices, s_previousFrameTransforms.size());
  for (size_t i = 0; i < s_previousFrameTransforms.size(); ++i) {
    const auto& identity = s_previousFrameTransforms[i].identity;
    s_previousTransformIndices[identity.combined].push_back(i);
    s_previousStableTransformIndices[stable_identity(identity)].push_back(i);
  }
  clear_index_map_keep_nodes(s_currentTransformIndices, s_previousFrameTransforms.size());
  clear_index_map_keep_nodes(s_currentStableTransformIndices, s_previousFrameTransforms.size());
  s_pendingUniformInterpolations.clear();
  s_sourceUniformMirror.clear();
  s_perspectiveCandidates = 0;
  s_perspectiveMatchable = 0;
  s_perspectiveMatches = 0;
  s_hasInterpolatedFrame.store(false, std::memory_order_release);
  s_frameInterpolationReplaySafe.store(true, std::memory_order_release);
}

void finalize_frame_interpolation() noexcept {
  // A frame reported late seals without inserted slots, so the encode phase renders
  // the native frame only. Its transforms still seed the next frame's matching.
  if (s_dropInterpolationAtSeal.exchange(false, std::memory_order_acq_rel)) {
    s_diagLateSealDrops.fetch_add(1, std::memory_order_relaxed);
    s_hasInterpolatedFrame.store(false, std::memory_order_release);
    s_pendingUniformInterpolations.clear();
    s_sourceUniformMirror.clear();
    retire_frame_transforms();
    return;
  }
  // Below this bound a direct all-pairs build is cheaper than setting up the
  // spatial grid; the produced edge set is identical either way.
  constexpr size_t kAllPairsEdgeLimit = 1024;
  // Bounds the all-pairs cost for indexed groups, which have no single translation to
  // bucket on. Non-indexed groups of any size use the grid instead.
  constexpr size_t kMaximumAssignmentEdges = 16384;
  // Hard bound for the grid path; only a swarm co-located within one cell reaches it,
  // which is the CPU-deformed shape the ordered fallback exists for.
  constexpr size_t kMaximumGridEdges = 65536;

  struct MatchEdge {
    float distance = std::numeric_limits<float>::infinity();
    size_t previous = SIZE_MAX;
    size_t current = SIZE_MAX;
  };

  // Frame-persistent matching scratch: sized to the frame's draw count, so a
  // stable scene performs no matching allocations at all after warm-up.
  static std::vector<size_t> currentToPrevious;
  static std::vector<uint8_t> previousMatched;
  static std::vector<uint8_t> currentMatched;
  static std::vector<size_t> groupCurrentIndices;
  static std::vector<size_t> groupPreviousIndices;
  static std::vector<MatchEdge> edges;
  static absl::flat_hash_map<uint64_t, std::vector<uint32_t>> gridCells;
  currentToPrevious.assign(s_currentFrameTransforms.size(), SIZE_MAX);
  previousMatched.assign(s_previousFrameTransforms.size(), 0);
  currentMatched.assign(s_currentFrameTransforms.size(), 0);

  // Quantizes a translation onto the matching grid. Cell size equals the gate distance,
  // so every acceptable pair lies within one cell along every axis.
  constexpr uint64_t kInvalidCell = std::numeric_limits<uint64_t>::max();
  const auto translation_cell = [](const Mat3x4<float>& m) noexcept -> uint64_t {
    const float x = m.m0.w();
    const float y = m.m1.w();
    const float z = m.m2.w();
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
      return kInvalidCell;
    }
    constexpr float kInverseCell = 1.0f / kMaximumTranslationPerFrame;
    constexpr int64_t kBias = int64_t{1} << 20;
    const int64_t cx = static_cast<int64_t>(std::floor(x * kInverseCell)) + kBias;
    const int64_t cy = static_cast<int64_t>(std::floor(y * kInverseCell)) + kBias;
    const int64_t cz = static_cast<int64_t>(std::floor(z * kInverseCell)) + kBias;
    // One cell of margin at each field edge so the +-1 neighbor arithmetic cannot borrow
    // into the next packed coordinate.
    if (cx < 1 || cy < 1 || cz < 1 || cx >= (kBias << 1) - 1 || cy >= (kBias << 1) - 1 ||
        cz >= (kBias << 1) - 1) {
      return kInvalidCell;
    }
    return (static_cast<uint64_t>(cx) << 42) | (static_cast<uint64_t>(cy) << 21) |
           static_cast<uint64_t>(cz);
  };

  const auto matchGroups =
      [&](const auto& currentGroups, const auto& previousGroups,
          bool allowOrderedFallback) {
    for (const auto& [signature, allCurrentIndices] : currentGroups) {
      if (allCurrentIndices.empty()) {
        continue;
      }
      const auto previousIt = previousGroups.find(signature);
      if (previousIt == previousGroups.end() || previousIt->second.empty()) {
        continue;
      }
      groupCurrentIndices.clear();
      groupPreviousIndices.clear();
      for (const size_t index : allCurrentIndices) {
        if (!currentMatched[index]) {
          groupCurrentIndices.push_back(index);
        }
      }
      for (const size_t index : previousIt->second) {
        if (!previousMatched[index]) {
          groupPreviousIndices.push_back(index);
        }
      }
      if (groupCurrentIndices.empty() || groupPreviousIndices.empty()) {
        continue;
      }

      // A unique draw has no identity ambiguity. Keep the conservative
      // interpolation fallback for malformed/non-finite matrices.
      if (groupPreviousIndices.size() == 1 && groupCurrentIndices.size() == 1) {
        if (!snapshot_pair_plausible(s_previousFrameTransforms[groupPreviousIndices.front()].transform,
                                     s_currentFrameTransforms[groupCurrentIndices.front()].transform)) {
          continue;  // a replaced instance: snap instead of blending two objects
        }
        currentToPrevious[groupCurrentIndices.front()] = groupPreviousIndices.front();
        previousMatched[groupPreviousIndices.front()] = 1;
        currentMatched[groupCurrentIndices.front()] = 1;
        continue;
      }

      // Drop pairs past the translation gate (`<=` also drops a NaN delta): they can only
      // render as a snap, and matching them steals a neighbor's true partner.
      const auto appendEdge = [&](size_t previousIndex, size_t currentIndex) {
        const auto& previousEntry = s_previousFrameTransforms[previousIndex];
        const auto& currentSnapshot = s_currentFrameTransforms[currentIndex].transform;
        if (!previousEntry.transform.indexedMatrices && !currentSnapshot.indexedMatrices &&
            !(translation_delta_squared(previousEntry.transform.position,
                                        currentSnapshot.position) <=
              kMaximumTranslationPerFrame * kMaximumTranslationPerFrame)) {
          return;
        }
        const float distance = snapshot_match_distance_squared(previousEntry, currentSnapshot);
        if (std::isfinite(distance)) {
          edges.push_back({
              .distance = distance,
              .previous = previousIndex,
              .current = currentIndex,
          });
        }
      };

      const auto orderedFallback = [&] {
        // GX preserves submission order for these draws, so pair the leftovers in order
        // once exact identities have claimed their instances.
        if (!allowOrderedFallback) {
          return;
        }
        const size_t pairCount = std::min(groupPreviousIndices.size(), groupCurrentIndices.size());
        for (size_t i = 0; i < pairCount; ++i) {
          // Submission order shifts when the transparent sort reorders or culling drops an
          // instance; leave over-gate pairs unmatched so they snap instead of sweeping.
          const auto& previousEntry = s_previousFrameTransforms[groupPreviousIndices[i]];
          const auto& currentEntry = s_currentFrameTransforms[groupCurrentIndices[i]];
          if (!snapshot_pair_plausible(previousEntry.transform, currentEntry.transform)) {
            continue;
          }
          currentToPrevious[groupCurrentIndices[i]] = groupPreviousIndices[i];
          previousMatched[groupPreviousIndices[i]] = 1;
          currentMatched[groupCurrentIndices[i]] = 1;
        }
      };

      edges.clear();
      const size_t allPairsEdges = groupPreviousIndices.size() * groupCurrentIndices.size();
      if (allPairsEdges <= kAllPairsEdgeLimit) {
        for (const size_t currentIndex : groupCurrentIndices) {
          for (const size_t previousIndex : groupPreviousIndices) {
            appendEdge(previousIndex, currentIndex);
          }
        }
      } else {
        // Grid buckets need one translation per entry, which mixed or skinned groups lack,
        // so those stay on the bounded all-pairs path.
        bool gridable = true;
        for (const size_t index : groupCurrentIndices) {
          if (s_currentFrameTransforms[index].transform.indexedMatrices) {
            gridable = false;
            break;
          }
        }
        if (gridable) {
          for (const size_t index : groupPreviousIndices) {
            if (s_previousFrameTransforms[index].transform.indexedMatrices) {
              gridable = false;
              break;
            }
          }
        }
        if (!gridable) {
          if (groupPreviousIndices.size() > kMaximumAssignmentEdges / groupCurrentIndices.size()) {
            orderedFallback();
            continue;
          }
          for (const size_t currentIndex : groupCurrentIndices) {
            for (const size_t previousIndex : groupPreviousIndices) {
              appendEdge(previousIndex, currentIndex);
            }
          }
        } else {
          // Previous entries are matched against their predicted position, so bucket them by
          // that same reference (see snapshot_match_distance_squared).
          gridCells.clear();
          for (const size_t previousIndex : groupPreviousIndices) {
            const auto& previousEntry = s_previousFrameTransforms[previousIndex];
            const Mat3x4<float>& reference = previousEntry.hasPrediction
                                                 ? previousEntry.predictedPosition
                                                 : previousEntry.transform.position;
            const uint64_t cell = translation_cell(reference);
            if (cell == kInvalidCell) {
              continue;
            }
            gridCells[cell].push_back(static_cast<uint32_t>(previousIndex));
          }
          bool overflowed = false;
          for (const size_t currentIndex : groupCurrentIndices) {
            const auto& position = s_currentFrameTransforms[currentIndex].transform.position;
            const uint64_t cell = translation_cell(position);
            if (cell == kInvalidCell) {
              continue;
            }
            for (int64_t dx = -1; dx <= 1 && !overflowed; ++dx) {
              for (int64_t dy = -1; dy <= 1 && !overflowed; ++dy) {
                for (int64_t dz = -1; dz <= 1 && !overflowed; ++dz) {
                  const uint64_t neighbor = cell + (static_cast<uint64_t>(dx) << 42) +
                                            (static_cast<uint64_t>(dy) << 21) +
                                            static_cast<uint64_t>(dz);
                  const auto cellIt = gridCells.find(neighbor);
                  if (cellIt == gridCells.end()) {
                    continue;
                  }
                  for (const uint32_t previousIndex : cellIt->second) {
                    appendEdge(previousIndex, currentIndex);
                    if (edges.size() > kMaximumGridEdges) {
                      overflowed = true;
                      break;
                    }
                  }
                }
              }
            }
            if (overflowed) {
              break;
            }
          }
          if (overflowed) {
            orderedFallback();
            continue;
          }
        }
      }

      std::sort(edges.begin(), edges.end(), [](const MatchEdge& lhs, const MatchEdge& rhs) {
        return lhs.distance < rhs.distance;
      });
      for (const auto& edge : edges) {
        if (previousMatched[edge.previous] || currentMatched[edge.current]) {
          continue;
        }
        currentToPrevious[edge.current] = edge.previous;
        previousMatched[edge.previous] = 1;
        currentMatched[edge.current] = 1;
      }
    }
  };
  matchGroups(s_currentTransformIndices, s_previousTransformIndices, false);
  matchGroups(s_currentStableTransformIndices, s_previousStableTransformIndices, true);

  s_perspectiveMatches = static_cast<uint32_t>(std::count_if(
      currentToPrevious.begin(), currentToPrevious.end(),
      [](size_t previousIndex) { return previousIndex != SIZE_MAX; }));
  // Interpolation never pauses on match quality: an unmatched draw just renders its
  // end-frame state, while a ratio gate flapped the whole output cadence instead.
  const bool eligible = frame_interpolation_fps() != 0;

  // Overlay observability: the live match ratio, and how often the scene sits in
  // low-match territory where inserted slots mostly duplicate draws.
  {
    constexpr uint32_t kLowMatchPercent = 55;
    const bool replaySafe = frame_interpolation_replay_safe();
    s_diagCandidates.store(s_perspectiveCandidates, std::memory_order_relaxed);
    s_diagMatchable.store(s_perspectiveMatchable, std::memory_order_relaxed);
    s_diagMatches.store(s_perspectiveMatches, std::memory_order_relaxed);
    s_diagEligible.store(eligible, std::memory_order_relaxed);
    s_diagReplaySafe.store(replaySafe, std::memory_order_relaxed);
    if (eligible) {
      s_diagFramesSealed.fetch_add(1, std::memory_order_relaxed);
      if (s_perspectiveMatchable != 0 &&
          s_perspectiveMatches * 100 < s_perspectiveMatchable * kLowMatchPercent) {
        s_diagFramesLowMatch.fetch_add(1, std::memory_order_relaxed);
      }
      if (!replaySafe) {
        s_diagFramesReplayUnsafe.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }

  // Only ordinary one-matrix draws use motion prediction. Indexed draws keep the slot
  // identity encoded by PNMTXIDX and are prepared as one coherent draw below.
  constexpr float kMaximumPredictionSeedDeltaSquared =
      kMaximumTranslationPerFrame * kMaximumTranslationPerFrame;
  for (size_t currentIndex = 0; currentIndex < currentToPrevious.size(); ++currentIndex) {
    const size_t previousIndex = currentToPrevious[currentIndex];
    if (previousIndex == SIZE_MAX) {
      continue;
    }
    auto& currentEntry = s_currentFrameTransforms[currentIndex];
    const auto& previousEntry = s_previousFrameTransforms[previousIndex];
    if (currentEntry.transform.indexedMatrices || previousEntry.transform.indexedMatrices) {
      continue;
    }
    // Seed the next frame's matching with a constant-velocity reference, but never from
    // a pair the interpolator would reject as a teleport (`<=` so NaN fails too).
    if (translation_delta_squared(previousEntry.transform.position,
                                  currentEntry.transform.position) <=
        kMaximumPredictionSeedDeltaSquared) {
      currentEntry.predictedPosition = extrapolate_transform(previousEntry.transform.position,
                                                             currentEntry.transform.position);
      currentEntry.hasPrediction = true;
    }
  }

  if (eligible) {
    // Prepare each matched pair once: every sample of a draw shares the same
    // previous/current matrices. Static scratch avoids per-frame heap churn.
    static std::vector<PreparedTransformInterpolation> preparedTransforms;
    static std::vector<uint8_t> preparedTransformState;
    static std::vector<PreparedAffinePair> preparedPairs;
    preparedTransforms.assign(s_currentFrameTransforms.size(), PreparedTransformInterpolation{});
    preparedTransformState.assign(s_currentFrameTransforms.size(), 0);
    preparedPairs.clear();
    preparedPairs.reserve(s_pendingUniformInterpolations.size() * 2);

    const auto appendPreparedPair = [&](const Mat3x4<float>& previousPosition,
                                        const Mat3x4<float>& currentPosition,
                                        const Mat3x4<float>& previousNormal,
                                        const Mat3x4<float>& currentNormal) {
      const size_t pairOffset = preparedPairs.size();
      // PN matrices are already-composed model/view transforms. Independently
      // decomposing and rejoining their TRS components can move shared vertices
      // by different amounts when model pieces use different matrices. Linear
      // coefficient interpolation preserves endpoint joins in every draw:
      // lerp(Ma * pA, Mb * pB, t) when both endpoints coincide.
      preparedPairs.push_back(prepare_indexed_pair(previousPosition, currentPosition));
      preparedPairs.push_back(prepare_indexed_pair(previousNormal, currentNormal));
      return pairOffset;
    };

    // Content-keyed palette pairing: a mesh split across draws repeats bone matrices byte
    // for byte, so a chunk with no partner of its own can borrow a sibling's.
    static std::vector<int32_t> paletteDrawIndex; // draw -> compact palette index
    static std::vector<uint32_t> paletteDraws;    // compact palette index -> draw
    paletteDrawIndex.assign(s_currentFrameTransforms.size(), -1);
    paletteDraws.clear();
    for (size_t drawIndex = 0; drawIndex < s_currentFrameTransforms.size(); ++drawIndex) {
      const auto& transform = s_currentFrameTransforms[drawIndex].transform;
      if (!transform.indexedMatrices || transform.usedMatrixMask == 0) {
        continue;
      }
      paletteDrawIndex[drawIndex] = static_cast<int32_t>(paletteDraws.size());
      paletteDraws.push_back(static_cast<uint32_t>(drawIndex));
    }

    struct PaletteSlotKey {
      HashType hash = 0;
      uint32_t palette = 0;
      uint32_t slot = 0;
    };
    struct ResolvedSlot {
      const Mat3x4<float>* position = nullptr;
      const Mat3x4<float>* normal = nullptr;
    };
    static std::vector<PaletteSlotKey> paletteSlotKeys;
    static std::vector<ResolvedSlot> resolvedSlots;
    static std::vector<size_t> resolvedProjectionEntry;
    paletteSlotKeys.clear();
    resolvedSlots.assign(paletteDraws.size() * MaxPnMtx, ResolvedSlot{});
    resolvedProjectionEntry.assign(paletteDraws.size(), kNoPreparedPair);

    for (uint32_t palette = 0; palette < paletteDraws.size(); ++palette) {
      const auto& transform = s_currentFrameTransforms[paletteDraws[palette]].transform;
      uint32_t mask = transform.usedMatrixMask;
      while (mask != 0) {
        const uint32_t slot = static_cast<uint32_t>(std::countr_zero(mask));
        mask &= mask - 1u;
        paletteSlotKeys.push_back({combine_identity(transform.indexedMatrices->slotHash[slot],
                                                   transform.viewportIdentity), palette, slot});
      }
    }
    std::sort(paletteSlotKeys.begin(), paletteSlotKeys.end(),
              [](const PaletteSlotKey& lhs, const PaletteSlotKey& rhs) {
                if (lhs.hash != rhs.hash) {
                  return lhs.hash < rhs.hash;
                }
                if (lhs.palette != rhs.palette) {
                  return lhs.palette < rhs.palette;
                }
                return lhs.slot < rhs.slot;
              });

    // A draw's own matched partner is authoritative for its slots. Distinct bones can
    // hold byte-identical matrices in one frame (coincident or collapsed joints) while
    // their previous matrices differ; pooling them by content marks the shared hash
    // ambiguous and used to drop the whole palette to its end pose while every
    // neighbouring draw interpolated, which opened visible seams in skinned models.
    // Sibling borrowing below only fills slots a draw cannot resolve itself.
    for (uint32_t palette = 0; palette < paletteDraws.size(); ++palette) {
      const uint32_t drawIndex = paletteDraws[palette];
      const size_t previousIndex = currentToPrevious[drawIndex];
      if (previousIndex >= s_previousFrameTransforms.size()) {
        continue;
      }
      const auto& current = s_currentFrameTransforms[drawIndex].transform;
      const auto& previous = s_previousFrameTransforms[previousIndex].transform;
      if (!previous.indexedMatrices || previous.usedMatrixMask != current.usedMatrixMask) {
        continue;
      }
      uint32_t mask = current.usedMatrixMask;
      while (mask != 0) {
        const uint32_t slot = static_cast<uint32_t>(std::countr_zero(mask));
        mask &= mask - 1u;
        resolvedSlots[static_cast<size_t>(palette) * MaxPnMtx + slot] = {
            &previous.indexedMatrices->position[slot], &previous.indexedMatrices->normal[slot]};
      }
      resolvedProjectionEntry[palette] = previousIndex;
    }

    for (size_t runStart = 0; runStart < paletteSlotKeys.size();) {
      size_t runEnd = runStart + 1;
      while (runEnd < paletteSlotKeys.size() &&
             paletteSlotKeys[runEnd].hash == paletteSlotKeys[runStart].hash) {
        ++runEnd;
      }
      // Where this matrix was last frame, per the draws that did match. Partners that
      // disagree mean no single previous pose, so the coupled unit duplicates.
      const Mat3x4<float>* sourcePosition = nullptr;
      const Mat3x4<float>* sourceNormal = nullptr;
      size_t sourceEntry = kNoPreparedPair;
      HashType sourceHash = 0;
      bool ambiguous = false;
      for (size_t keyIndex = runStart; keyIndex < runEnd && !ambiguous; ++keyIndex) {
        const uint32_t drawIndex = paletteDraws[paletteSlotKeys[keyIndex].palette];
        const size_t previousIndex = currentToPrevious[drawIndex];
        if (previousIndex >= s_previousFrameTransforms.size()) {
          continue;
        }
        const auto& current = s_currentFrameTransforms[drawIndex].transform;
        const auto& previous = s_previousFrameTransforms[previousIndex].transform;
        // A slot index is an absolute palette address, which is why it pairs matched draws
        // and why a changed layout invalidates every slot as a source.
        if (!previous.indexedMatrices || previous.usedMatrixMask != current.usedMatrixMask) {
          continue;
        }
        const uint32_t slot = paletteSlotKeys[keyIndex].slot;
        const HashType candidateHash = previous.indexedMatrices->slotHash[slot];
        if (sourcePosition == nullptr) {
          sourcePosition = &previous.indexedMatrices->position[slot];
          sourceNormal = &previous.indexedMatrices->normal[slot];
          sourceHash = candidateHash;
          sourceEntry = previousIndex;
        } else if (candidateHash != sourceHash) {
          ambiguous = true;
        }
      }
      if (ambiguous || sourcePosition == nullptr) {
        runStart = runEnd;
        continue;
      }
      for (size_t keyIndex = runStart; keyIndex < runEnd; ++keyIndex) {
        const auto& key = paletteSlotKeys[keyIndex];
        auto& resolved = resolvedSlots[static_cast<size_t>(key.palette) * MaxPnMtx + key.slot];
        if (resolved.position != nullptr) {
          continue;
        }
        resolved = {sourcePosition, sourceNormal};
        if (resolvedProjectionEntry[key.palette] == kNoPreparedPair) {
          resolvedProjectionEntry[key.palette] = sourceEntry;
        }
      }
      runStart = runEnd;
    }

    for (const auto& task : s_pendingUniformInterpolations) {
      if (task.currentTransformIndex >= preparedTransformState.size() ||
          preparedTransformState[task.currentTransformIndex] != 0) {
        continue;
      }
      preparedTransformState[task.currentTransformIndex] = 1;

      const auto& current = s_currentFrameTransforms[task.currentTransformIndex].transform;
      auto& prepared = preparedTransforms[task.currentTransformIndex];
      if (task.indexedMatrices) {
        const int32_t palette = paletteDrawIndex[task.currentTransformIndex];
        if (palette < 0) {
          continue;
        }
        prepared.previousProjectionEntry = resolvedProjectionEntry[palette];
        // A palette is one deformation unit: interpolating only the resolved slots cracks
        // the mesh, so any unresolved slot duplicates the whole current draw.
        bool allSlotsValid = true;
        uint32_t mask = current.usedMatrixMask;
        while (mask != 0) {
          const size_t slot = static_cast<size_t>(std::countr_zero(mask));
          mask &= mask - 1u;
          const auto& resolved = resolvedSlots[static_cast<size_t>(palette) * MaxPnMtx + slot];
          if (resolved.position == nullptr) {
            allSlotsValid = false;
            break;
          }
          const size_t pairOffset =
              appendPreparedPair(*resolved.position, current.indexedMatrices->position[slot],
                                 *resolved.normal, current.indexedMatrices->normal[slot]);
          prepared.indexedPairOffsets[slot] = pairOffset;
          if (!preparedPairs[pairOffset].valid || !preparedPairs[pairOffset + 1].valid) {
            allSlotsValid = false;
            break;
          }
        }
        prepared.indexedValid = allSlotsValid;
      } else {
        const size_t previousTransformIndex = currentToPrevious[task.currentTransformIndex];
        if (previousTransformIndex >= s_previousFrameTransforms.size()) {
          continue;
        }
        const auto& previous = s_previousFrameTransforms[previousTransformIndex].transform;
        prepared.previousProjectionEntry = previousTransformIndex;
        prepared.nonIndexedPairOffset = appendPreparedPair(
            previous.position, current.position, previous.normal, current.normal);
      }
    }

    // SIN_INTERP_AUDIT=1: classify every recorded perspective draw of this frame as
    // interpolated or presented at its end pose, and count viewports that mix both
    // (a mixed viewport is where split models can open seams).
    static const bool audit = [] {
      const char* v = std::getenv("SIN_INTERP_AUDIT");
      return v && *v && *v != '0';
    }();
    if (audit) {
      static uint32_t auditFrames = 0;
      enum Reason : uint8_t { Ok, Unstaged, Unmatched, NoPalette, Unresolved, BadPair, kReasons };
      static std::array<uint64_t, kReasons> totals{};
      static std::array<uint64_t, kReasons> mixedTotals{};
      static uint64_t mixedViewports = 0, viewportsSeen = 0;
      std::vector<uint8_t> reason(s_currentFrameTransforms.size(), Unstaged);
      for (size_t i = 0; i < s_currentFrameTransforms.size(); ++i) {
        if (!preparedTransformState[i]) continue;
        const auto& cur = s_currentFrameTransforms[i].transform;
        const auto& prep = preparedTransforms[i];
        if (cur.indexedMatrices) {
          if (paletteDrawIndex[i] < 0) reason[i] = NoPalette;
          else if (prep.indexedValid) reason[i] = Ok;
          else {
            bool unresolved = false;
            for (size_t slot = 0; slot < MaxPnMtx; ++slot)
              if ((cur.usedMatrixMask & (1u << slot)) &&
                  resolvedSlots[static_cast<size_t>(paletteDrawIndex[i]) * MaxPnMtx + slot].position == nullptr)
                unresolved = true;
            reason[i] = unresolved ? Unresolved : BadPair;
            if (unresolved) {
              const size_t prevIndex = currentToPrevious[i];
              const bool selfMatched = prevIndex < s_previousFrameTransforms.size();
              const bool sameMask = selfMatched && s_previousFrameTransforms[prevIndex].transform.indexedMatrices &&
                                    s_previousFrameTransforms[prevIndex].transform.usedMatrixMask == cur.usedMatrixMask;
              s_auditUnresolvedDetail[selfMatched ? (sameMask ? 2 : 1) : 0]++;
            }
          }
        } else {
          reason[i] = currentToPrevious[i] < s_previousFrameTransforms.size() ? Ok : Unmatched;
        }
      }
      std::unordered_map<HashType, std::pair<uint32_t, uint32_t>> perViewport;
      for (size_t i = 0; i < reason.size(); ++i) {
        auto& counts = perViewport[s_currentFrameTransforms[i].transform.viewportIdentity];
        (reason[i] == Ok ? counts.first : counts.second)++;
      }
      for (size_t i = 0; i < reason.size(); ++i) {
        totals[reason[i]]++;
        const auto& counts = perViewport[s_currentFrameTransforms[i].transform.viewportIdentity];
        if (counts.first && counts.second) mixedTotals[reason[i]]++;
      }
      for (const auto& [vp, counts] : perViewport) {
        viewportsSeen++;
        mixedViewports += counts.first && counts.second;
      }
      if (++auditFrames % 120 == 0) {
        std::fprintf(stderr,
                     "[interp-audit] frames=%u directParticles=%u draws ok=%llu unstaged=%llu unmatched=%llu nopalette=%llu "
                     "unresolved=%llu badpair=%llu | in-mixed-viewports: unstaged=%llu unmatched=%llu "
                     "nopalette=%llu unresolved=%llu badpair=%llu | mixed viewports %llu/%llu | unresolved: self-unmatched=%llu mask-changed=%llu own-partner-ok=%llu\n",
                     auditFrames, s_auditDirectParticles.exchange(0), (unsigned long long)totals[Ok], (unsigned long long)totals[Unstaged],
                     (unsigned long long)totals[Unmatched], (unsigned long long)totals[NoPalette],
                     (unsigned long long)totals[Unresolved], (unsigned long long)totals[BadPair],
                     (unsigned long long)mixedTotals[Unstaged], (unsigned long long)mixedTotals[Unmatched],
                     (unsigned long long)mixedTotals[NoPalette], (unsigned long long)mixedTotals[Unresolved],
                     (unsigned long long)mixedTotals[BadPair], (unsigned long long)mixedViewports,
                     (unsigned long long)viewportsSeen, (unsigned long long)s_auditUnresolvedDetail[0],
                     (unsigned long long)s_auditUnresolvedDetail[1], (unsigned long long)s_auditUnresolvedDetail[2]);
        s_auditUnresolvedDetail.fill(0);
        totals.fill(0);
        mixedTotals.fill(0);
        mixedViewports = viewportsSeen = 0;
      }
    }

    const uint8_t* const uniformMirrorBase = s_sourceUniformMirror.data();
    const auto interpolatePendingUniform = [&](const auto& task) {
      if (task.currentTransformIndex >= s_currentFrameTransforms.size()) {
        return;
      }

      const uint8_t* const srcUniform = uniformMirrorBase + task.sourceUniformOffset;
      const auto& current = s_currentFrameTransforms[task.currentTransformIndex].transform;
      const auto& prepared = preparedTransforms[task.currentTransformIndex];
      const size_t previousTransformIndex = prepared.previousProjectionEntry;
      if ((task.indexedMatrices && !prepared.indexedValid) ||
          previousTransformIndex >= s_previousFrameTransforms.size()) {
        std::memcpy(task.uniformData, srcUniform, task.uniformSize);
        return;
      }

      // Assemble and patch the interpolated uniform block in L1-cached thread-local scratch, then
      // emit one sequential streaming copy into the D3D12 write-combined staging buffer.
      thread_local std::vector<uint8_t> scratch;
      if (scratch.size() < task.uniformSize) {
        scratch.resize(task.uniformSize);
      }
      uint8_t* const dst = scratch.data();
      std::memcpy(dst, srcUniform, task.uniformSize);

      // The projection comes from whichever previous entry supplied the transforms, which
      // for a borrowed palette is a sibling's partner.
      const auto& previous = s_previousFrameTransforms[previousTransformIndex].transform;
      const float weight = task.weight;
      const auto interpolatedProjection =
          interpolate_projection(previous.projection, current.projection, weight);
      std::memcpy(dst + task.projectionOffset, &interpolatedProjection, sizeof(interpolatedProjection));

      const auto interpolateMatrixSlot = [&](size_t currentIndex, size_t pairOffset) {
        if (pairOffset == kNoPreparedPair) {
          return;
        }
        Mat3x4<float> interpolatedPosition{};
        Mat3x4<float> interpolatedNormal{};
        evaluate_affine_pair(preparedPairs[pairOffset], weight, interpolatedPosition);
        evaluate_affine_pair(preparedPairs[pairOffset + 1], weight, interpolatedNormal);
        std::memcpy(dst + task.positionOffset + currentIndex * sizeof(Mat3x4<float>),
                    &interpolatedPosition, sizeof(interpolatedPosition));
        std::memcpy(dst + task.normalOffset + currentIndex * sizeof(Mat3x4<float>),
                    &interpolatedNormal, sizeof(interpolatedNormal));
      };
      if (task.indexedMatrices) {
        if (current.indexedMatrices) {
          uint32_t mask = current.usedMatrixMask;
          while (mask != 0) {
            const size_t currentIndex = static_cast<size_t>(std::countr_zero(mask));
            mask &= mask - 1u;
            interpolateMatrixSlot(currentIndex, prepared.indexedPairOffsets[currentIndex]);
          }
        }
      } else {
        interpolateMatrixSlot(task.currentMatrix, prepared.nonIndexedPairOffset);
      }
      std::memcpy(task.uniformData, dst, task.uniformSize);
    };
    // A handful of tasks costs more to schedule than to run. The pool stands in for
    // std::execution::par, which libc++ does not provide at all.
    constexpr size_t kMinimumParallelInterpolationTasks = 64;
    if (s_pendingUniformInterpolations.size() < kMinimumParallelInterpolationTasks) {
      std::for_each(s_pendingUniformInterpolations.begin(), s_pendingUniformInterpolations.end(),
                    interpolatePendingUniform);
    } else {
      InterpolationWorkerPool::instance().run(
          s_pendingUniformInterpolations.size(),
          [&](size_t index) { interpolatePendingUniform(s_pendingUniformInterpolations[index]); });
    }
  }
  s_hasInterpolatedFrame.store(eligible, std::memory_order_release);
  s_pendingUniformInterpolations.clear();
  s_sourceUniformMirror.clear();
  // The index maps are emptied node-preservingly by the next
  // begin_frame_interpolation.
  retire_frame_transforms();
}

void get_frame_interpolation_diagnostics(AuroraFrameInterpolationDiagnostics& diagnostics) noexcept {
  diagnostics.targetFps = frame_interpolation_fps();
  diagnostics.targetSamples = std::min(s_interpolationSampleTarget.load(std::memory_order_acquire),
                                       maximum_interpolation_samples());
  diagnostics.activeSamples = s_activeInterpolationSamples.load(std::memory_order_acquire);
  diagnostics.candidates = s_diagCandidates.load(std::memory_order_relaxed);
  diagnostics.matchable = s_diagMatchable.load(std::memory_order_relaxed);
  diagnostics.matches = s_diagMatches.load(std::memory_order_relaxed);
  diagnostics.eligible = s_diagEligible.load(std::memory_order_relaxed) ? 1 : 0;
  diagnostics.replaySafe = s_diagReplaySafe.load(std::memory_order_relaxed) ? 1 : 0;
  diagnostics.framesSealed = s_diagFramesSealed.load(std::memory_order_relaxed);
  diagnostics.framesLowMatch = s_diagFramesLowMatch.load(std::memory_order_relaxed);
  diagnostics.framesReplayUnsafe = s_diagFramesReplayUnsafe.load(std::memory_order_relaxed);
  diagnostics.slotReductions = s_diagSlotReductions.load(std::memory_order_relaxed);
  diagnostics.lateSealDrops = s_diagLateSealDrops.load(std::memory_order_relaxed);
  diagnostics.frameRateMode = s_diagFrameRateMode.load(std::memory_order_relaxed);
  diagnostics.plannedFps = s_diagPlannedFps.load(std::memory_order_relaxed);
  diagnostics.plannedPresents = s_diagPlannedPresents.load(std::memory_order_relaxed);
}

bool has_interpolated_frame() noexcept {
  return s_hasInterpolatedFrame.load(std::memory_order_acquire);
}

uint32_t interpolated_frame_count() noexcept {
  if (!has_interpolated_frame()) {
    return 0;
  }
  // The count latched when this frame began recording, not the configured maximum:
  // build_uniform staged exactly this many ranges for every draw.
  return s_activeInterpolationSamples.load(std::memory_order_acquire);
}

void drop_pending_frame_interpolation_uniforms() noexcept {
  discard_native_scene();
  // Pending tasks hold raw pointers into the mapped uniform staging range, so anything
  // that unmaps or rotates that buffer first has to drop the tasks.
  s_pendingUniformInterpolations.clear();
  s_sourceUniformMirror.clear();
}

void mark_frame_interpolation_replay_unsafe() noexcept {
  s_frameInterpolationReplaySafe.store(false, std::memory_order_release);
  // Marking the frame unsafe rotates the staging buffer mid-frame, and the seal then
  // duplicates slots instead of replaying, so drop the copies staged so far.
  drop_pending_frame_interpolation_uniforms();
}

bool frame_interpolation_replay_safe() noexcept {
  return s_frameInterpolationReplaySafe.load(std::memory_order_acquire);
}

void audit_note_direct_particle_draw() noexcept {
  static const bool enabled = [] {
    const char* v = std::getenv("SIN_INTERP_AUDIT");
    return v && *v && *v != '0';
  }();
  if (enabled) {
    s_auditDirectParticles.fetch_add(1, std::memory_order_relaxed);
  }
}

void extend_interpolation_draw(uint16_t usedPnMtxMask) noexcept {
  if (s_currentFrameTransforms.empty()) {
    return;
  }
  auto& snapshot = s_currentFrameTransforms.back().transform;
  if (!snapshot.indexedMatrices) {
    // One-matrix draws all read the current matrix index, which a merge cannot
    // have changed either.
    return;
  }
  const uint16_t addedSlots = static_cast<uint16_t>(usedPnMtxMask & ~snapshot.usedMatrixMask);
  if (addedSlots == 0) {
    return;
  }
  uint32_t mask = addedSlots;
  while (mask != 0) {
    const size_t slot = static_cast<size_t>(std::countr_zero(mask));
    mask &= mask - 1u;
    const auto& pos = g_gxState.pnMtx[slot].pos;
    const auto& nrm = g_gxState.pnMtx[slot].nrm;
    snapshot.indexedMatrices->position[slot] = pos;
    snapshot.indexedMatrices->normal[slot] = nrm;
    snapshot.indexedMatrices->slotHash[slot] =
        xxh3_hash_s(&pos, sizeof(Mat3x4<float>), xxh3_hash_s(&nrm, sizeof(Mat3x4<float>)));
    snapshot.indexedMatrices->posSum[0] += static_cast<double>(pos.m0.w());
    snapshot.indexedMatrices->posSum[1] += static_cast<double>(pos.m1.w());
    snapshot.indexedMatrices->posSum[2] += static_cast<double>(pos.m2.w());
    ++snapshot.indexedMatrices->slotCount;
  }
  snapshot.usedMatrixMask |= addedSlots;
}

std::array<gfx::Range, MaxInterpolatedFrames> record_interpolation_draw(
    const FrameInterpolationDrawIdentity& drawIdentity, const Mat4x4<float>& projection,
    uint16_t usedPnMtxMask, const InterpolatedUniformLayout& uniformLayout) noexcept {
  // Split-screen cameras can draw identical meshes in unrelated view spaces.
  // Scope exact, material-only and sibling-palette history to the guest viewport.
  // Logical coordinates keep render-scale changes out of the camera identity.
  const auto& viewport = g_gxState.logicalViewport;
  const std::array viewportValues{viewport.left, viewport.top, viewport.width,
                                  viewport.height, viewport.znear, viewport.zfar};
  static std::array<float, 6> cachedViewportValues{};
  static HashType cachedViewportIdentity = 0;
  static bool hasCachedViewport = false;
  if (!hasCachedViewport || cachedViewportValues != viewportValues) {
    cachedViewportValues = viewportValues;
    cachedViewportIdentity = xxh3_hash_s(viewportValues.data(), sizeof(viewportValues));
    hasCachedViewport = true;
  }
  const HashType viewportIdentity = cachedViewportIdentity;
  auto identity = drawIdentity;
  identity.combined = combine_identity(identity.combined, viewportIdentity);
  identity.pipeline = combine_identity(identity.pipeline, viewportIdentity);
  FrameTransformSnapshot snapshot{
      .projection = projection,
      .viewportIdentity = viewportIdentity,
      .usedMatrixMask = usedPnMtxMask,
  };
  if (uniformLayout.indexedMatrices) {
    snapshot.indexedMatrices = acquire_indexed_matrices();
    snapshot.indexedMatrices->posSum[0] = 0.0;
    snapshot.indexedMatrices->posSum[1] = 0.0;
    snapshot.indexedMatrices->posSum[2] = 0.0;
    snapshot.indexedMatrices->slotCount = 0;
    // Only the used slots are copied; consumers mask with usedMatrixMask, so the stale
    // pool contents of unused slots are never read.
    uint32_t mask = usedPnMtxMask;
    while (mask != 0) {
      const size_t i = static_cast<size_t>(std::countr_zero(mask));
      mask &= mask - 1u;
      const auto& pos = g_gxState.pnMtx[i].pos;
      const auto& nrm = g_gxState.pnMtx[i].nrm;
      snapshot.indexedMatrices->position[i] = pos;
      snapshot.indexedMatrices->normal[i] = nrm;
      snapshot.indexedMatrices->slotHash[i] =
          xxh3_hash_s(&pos, sizeof(Mat3x4<float>), xxh3_hash_s(&nrm, sizeof(Mat3x4<float>)));
      snapshot.indexedMatrices->posSum[0] += static_cast<double>(pos.m0.w());
      snapshot.indexedMatrices->posSum[1] += static_cast<double>(pos.m1.w());
      snapshot.indexedMatrices->posSum[2] += static_cast<double>(pos.m2.w());
      ++snapshot.indexedMatrices->slotCount;
    }
  } else {
    const size_t currentMatrix = std::min<size_t>(g_gxState.currentPnMtx, MaxPnMtx - 1);
    snapshot.position = g_gxState.pnMtx[currentMatrix].pos;
    snapshot.normal = g_gxState.pnMtx[currentMatrix].nrm;
  }

  const size_t currentTransformIndex = s_currentFrameTransforms.size();
  s_currentFrameTransforms.emplace_back(FrameTransformEntry{
      .identity = identity,
      .transform = std::move(snapshot),
  });
  s_currentTransformIndices[identity.combined].push_back(currentTransformIndex);
  const HashType stableIdentity = stable_identity(identity);
  s_currentStableTransformIndices[stableIdentity].push_back(currentTransformIndex);

  std::array<gfx::Range, MaxInterpolatedFrames> interpolatedRanges{};
  ++s_perspectiveCandidates;
  const auto exactPrevious = s_previousTransformIndices.find(identity.combined);
  const auto stablePrevious = s_previousStableTransformIndices.find(stableIdentity);
  const bool hasPreviousPartner =
      (exactPrevious != s_previousTransformIndices.end() && !exactPrevious->second.empty()) ||
      (stablePrevious != s_previousStableTransformIndices.end() && !stablePrevious->second.empty());
  if (hasPreviousPartner) {
    ++s_perspectiveMatchable;
  }
  // A skinned draw with no identity partner can still borrow sibling transforms at
  // seal time, so stage copies whenever the previous frame held any palette.
  const bool stageInterpolation =
      hasPreviousPartner ||
      (uniformLayout.indexedMatrices && s_previousFrameHasIndexedMatrices);
  // A frame already split by a submitted prefix duplicates its slots instead of
  // replaying, so staging copies for the resumed suffix would only waste space.
  // Interpolated copies multiply uniform usage; past the staging budget the draw just presents uninterpolated.
  constexpr size_t UniformReserve = 2u << 20;
  const uint32_t sampleCount = s_activeInterpolationSamples.load(std::memory_order_acquire);
  if (frame_interpolation_replay_safe() && stageInterpolation && sampleCount > 0 &&
      gfx::uniform_space_available(uniformLayout.uniformSize, sampleCount, UniformReserve)) {
    const size_t mirrorOffset = s_sourceUniformMirror.size();
    s_sourceUniformMirror.resize(mirrorOffset + uniformLayout.uniformSize);
    std::memcpy(s_sourceUniformMirror.data() + mirrorOffset, uniformLayout.sourceUniformData,
                uniformLayout.uniformSize);
    for (uint32_t sample = 0; sample < sampleCount; ++sample) {
      auto [interpolatedBuffer, interpolatedRange] = gfx::map_uniform(uniformLayout.uniformSize);
      s_pendingUniformInterpolations.push_back({
          .currentTransformIndex = currentTransformIndex,
          .sourceUniformOffset = mirrorOffset,
          .uniformData = interpolatedBuffer.data(),
          .uniformSize = uniformLayout.uniformSize,
          .projectionOffset = uniformLayout.projectionOffset,
          .positionOffset = uniformLayout.positionOffset,
          .normalOffset = uniformLayout.normalOffset,
          .currentMatrix = uniformLayout.currentMatrix,
          .weight = s_plan.weight[sample],
          .indexedMatrices = uniformLayout.indexedMatrices,
      });
      interpolatedRanges[sample] = interpolatedRange;
    }
  }
  return interpolatedRanges;
}
} // namespace aurora::gx
