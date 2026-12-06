#pragma once

#include "../thread.hpp"
#include <algorithm>
#if defined(__SSE2__) || defined(_M_X64)
#include <xmmintrin.h>
#include <cstring>
#endif
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace aurora::webgpu::rtgi {
using Point = std::array<float, 3>;
struct alignas(16) Triangle {
  Point a;
  float red;
  Point b;
  float green;
  Point c;
  float blue;
};
struct alignas(16) Node {
  Point low;
  uint32_t escape;
  Point high;
  uint32_t leaf; // First triangle index in the upper bits, count (0 for branches) in the low three.
};
static_assert(sizeof(Triangle) == 48 && sizeof(Node) == 32);
constexpr size_t TriangleLimit = 40960;
constexpr size_t LiveTriangleLimit = TriangleLimit - 1600;

namespace detail {
// Compact per-triangle build entry: 16-byte centroid + original triangle index for fast
// partitioning, paired with precomputed SSE AABBs indexed by original triangle index.
struct BuildRef {
  float c[3];
  uint32_t idx;
};
struct alignas(16) TriBox {
  float low[4];
  float high[4];
};
static_assert(sizeof(BuildRef) == 16 && sizeof(TriBox) == 32);

struct BvhBuildScratch {
  std::vector<BuildRef> refs;
  std::vector<TriBox> boxes;
  std::vector<Triangle> sorted;
  std::array<std::vector<Node>, 4> parts;
};

inline BvhBuildScratch& bvh_scratch() {
  thread_local BvhBuildScratch s;
  return s;
}

inline void prepare_build_range(const std::vector<Triangle>& triangles, std::vector<BuildRef>& refs,
                                std::vector<TriBox>& boxes, uint32_t first, uint32_t end) {
#if defined(__SSE2__) || defined(_M_X64)
  const auto load4 = [](const Triangle& t, size_t offset) noexcept {
    __m128 v;
    std::memcpy(&v, reinterpret_cast<const char*>(&t) + offset, sizeof(v));
    return v;
  };
  for (uint32_t i = first; i < end; ++i) {
    const auto& t = triangles[i];
    const __m128 a = load4(t, offsetof(Triangle, a));
    const __m128 b = load4(t, offsetof(Triangle, b));
    const __m128 c = load4(t, offsetof(Triangle, c));
    const __m128 lo = _mm_min_ps(a, _mm_min_ps(b, c));
    const __m128 hi = _mm_max_ps(a, _mm_max_ps(b, c));
    const __m128 sum = _mm_add_ps(a, _mm_add_ps(b, c));
    _mm_store_ps(boxes[i].low, lo);
    _mm_store_ps(boxes[i].high, hi);
    alignas(16) float s[4];
    _mm_store_ps(s, sum);
    refs[i] = {{s[0], s[1], s[2]}, i};
  }
#else
  for (uint32_t i = first; i < end; ++i) {
    const auto& t = triangles[i];
    for (unsigned axis = 0; axis < 3; ++axis) {
      boxes[i].low[axis] = std::min({t.a[axis], t.b[axis], t.c[axis]});
      boxes[i].high[axis] = std::max({t.a[axis], t.b[axis], t.c[axis]});
      refs[i].c[axis] = t.a[axis] + t.b[axis] + t.c[axis];
    }
    boxes[i].low[3] = 0.f;
    boxes[i].high[3] = 0.f;
    refs[i].idx = i;
  }
#endif
}

inline void prepare_build_data(const std::vector<Triangle>& triangles, std::vector<BuildRef>& refs,
                               std::vector<TriBox>& boxes) {
  const uint32_t count = static_cast<uint32_t>(triangles.size());
  refs.resize(count);
  boxes.resize(count);
  prepare_build_range(triangles, refs, boxes, 0, count);
}

// One node of the build: bounds over [first, end) and, for a branch, the partition point.
struct BvhSplit {
  Node node;
  uint32_t middle;
  bool leaf;
};

inline BvhSplit split_bvh_refs(std::vector<BuildRef>& refs, const std::vector<TriBox>& boxes, uint32_t first,
                               uint32_t end) {
  Node node{};
#if defined(__SSE2__) || defined(_M_X64)
  const TriBox& b0 = boxes[refs[first].idx];
  __m128 low = _mm_load_ps(b0.low);
  __m128 high = _mm_load_ps(b0.high);
  for (uint32_t i = first + 1; i < end; ++i) {
    const TriBox& b = boxes[refs[i].idx];
    low = _mm_min_ps(low, _mm_load_ps(b.low));
    high = _mm_max_ps(high, _mm_load_ps(b.high));
  }
  std::memcpy(node.low.data(), &low, sizeof(Point));
  std::memcpy(node.high.data(), &high, sizeof(Point));
#else
  const TriBox& b0 = boxes[refs[first].idx];
  for (unsigned axis = 0; axis < 3; ++axis) {
    node.low[axis] = b0.low[axis];
    node.high[axis] = b0.high[axis];
  }
  for (uint32_t i = first + 1; i < end; ++i) {
    const TriBox& b = boxes[refs[i].idx];
    for (unsigned axis = 0; axis < 3; ++axis) {
      node.low[axis] = std::min(node.low[axis], b.low[axis]);
      node.high[axis] = std::max(node.high[axis], b.high[axis]);
    }
  }
#endif
  if (end - first <= 6) {
    node.leaf = (first << 3) | (end - first);
    return {node, end, true};
  }
  unsigned axis = 0;
  float bestExtent = node.high[0] - node.low[0];
  if (const float e1 = node.high[1] - node.low[1]; e1 > bestExtent) {
    bestExtent = e1;
    axis = 1;
  }
  if (const float e2 = node.high[2] - node.low[2]; e2 > bestExtent) {
    axis = 2;
  }
  const float splitAt = 1.5f * (node.low[axis] + node.high[axis]);
  const auto start = refs.begin() + first;
  const auto finish = refs.begin() + end;
  auto partition = std::partition(start, finish, [axis, splitAt](const BuildRef& r) noexcept {
    return r.c[axis] < splitAt;
  });
  const auto minimumSide = static_cast<ptrdiff_t>((end - first) / 4);
  if (partition - start < minimumSide || finish - partition < minimumSide) {
    partition = start + (end - first) / 2;
    std::nth_element(start, partition, finish, [axis](const BuildRef& a, const BuildRef& b) noexcept {
      return a.c[axis] < b.c[axis];
    });
  }
  return {node, static_cast<uint32_t>(partition - refs.begin()), false};
}

// Depth-first subtree over [first, end) appended to `nodes`; escape links are indices into `nodes`.
inline void build_bvh_range_refs(std::vector<BuildRef>& refs, const std::vector<TriBox>& boxes, uint32_t first,
                                 uint32_t end, std::vector<Node>& nodes) {
  const auto split = split_bvh_refs(refs, boxes, first, end);
  const auto index = nodes.size();
  nodes.push_back(split.node);
  if (!split.leaf) {
    build_bvh_range_refs(refs, boxes, first, split.middle, nodes);
    build_bvh_range_refs(refs, boxes, split.middle, end, nodes);
  }
  nodes[index].escape = static_cast<uint32_t>(nodes.size());
}

// Persistent 3-worker pool for parallel BVH subtree builds (leaked singleton so shutdown order is safe
// and we never pay per-frame OS CreateThread + DLL_THREAD_ATTACH loader-lock overhead).
class BvhWorkerPool {
public:
  static BvhWorkerPool& instance() {
    static BvhWorkerPool* pool = new BvhWorkerPool();
    return *pool;
  }

  template <typename Fn>
  void run_three_and_self(const Fn& fn) {
    {
      std::lock_guard lock(m_mutex);
      m_fn = [&fn](int idx) { fn(idx); };
      m_remaining.store(3, std::memory_order_relaxed);
      ++m_generation;
    }
    m_wake.notify_all();
    fn(0);
    while (m_remaining.load(std::memory_order_acquire) != 0) {
      std::this_thread::yield();
    }
    m_fn = nullptr;
  }

private:
  BvhWorkerPool() {
    for (int i = 0; i < 3; ++i) {
      m_workers[i] = std::thread([this, taskIdx = i + 1] { worker_loop(taskIdx); });
    }
  }

  void worker_loop(int taskIdx) {
    thread::set_current({
        .name = "Aurora BVH worker",
        .priority = thread::Priority::Normal,
        .affinity = thread::Affinity::SharedCache,
    });
    uint64_t seen = 0;
    while (true) {
      std::function<void(int)> fn;
      {
        std::unique_lock lock(m_mutex);
        m_wake.wait(lock, [&] { return m_generation != seen; });
        seen = m_generation;
        fn = m_fn;
      }
      if (fn) {
        fn(taskIdx);
      }
      m_remaining.fetch_sub(1, std::memory_order_release);
    }
  }

  std::array<std::thread, 3> m_workers;
  std::mutex m_mutex;
  std::condition_variable m_wake;
  uint64_t m_generation = 0;
  std::function<void(int)> m_fn;
  std::atomic<int> m_remaining{0};
};

inline void reorder_triangles(std::vector<Triangle>& triangles, const std::vector<BuildRef>& refs,
                              std::vector<Triangle>& sorted) {
  const size_t count = refs.size();
  sorted.resize(count);
  for (size_t i = 0; i < count; ++i) {
    sorted[i] = triangles[refs[i].idx];
  }
  triangles.swap(sorted);
}
} // namespace detail

inline void build_bvh(std::vector<Triangle>& triangles, std::vector<Node>& nodes) {
  nodes.clear();
  if (triangles.empty()) return;
  auto& scratch = detail::bvh_scratch();
  detail::prepare_build_data(triangles, scratch.refs, scratch.boxes);
  nodes.reserve(triangles.size() / 2);
  detail::build_bvh_range_refs(scratch.refs, scratch.boxes, 0, static_cast<uint32_t>(triangles.size()), nodes);
  detail::reorder_triangles(triangles, scratch.refs, scratch.sorted);
}

// Same tree, node for node, as build_bvh: the top two levels are split serially, the four subtrees
// below them are built concurrently on the persistent worker pool and appended in depth-first order
// with their escape links rebased.
inline void build_bvh_parallel(std::vector<Triangle>& triangles, std::vector<Node>& nodes) {
  nodes.clear();
  const auto count = static_cast<uint32_t>(triangles.size());
  if (count < 4096) { // small scenes: threads cost more than they save
    build_bvh(triangles, nodes);
    return;
  }
  auto& scratch = detail::bvh_scratch();
  auto& pool = detail::BvhWorkerPool::instance();
  scratch.refs.resize(count);
  scratch.boxes.resize(count);
  const uint32_t quarter = (count + 3u) / 4u;
  pool.run_three_and_self([&](int i) {
    const uint32_t first = static_cast<uint32_t>(i) * quarter;
    const uint32_t end = std::min(count, first + quarter);
    if (first < end) {
      detail::prepare_build_range(triangles, scratch.refs, scratch.boxes, first, end);
    }
  });
  nodes.reserve(triangles.size() / 2);
  const auto root = detail::split_bvh_refs(scratch.refs, scratch.boxes, 0, count);
  if (root.leaf) {
    nodes.push_back(root.node);
    nodes.back().escape = 1;
    detail::reorder_triangles(triangles, scratch.refs, scratch.sorted);
    return;
  }
  const detail::BvhSplit halves[2] = {detail::split_bvh_refs(scratch.refs, scratch.boxes, 0, root.middle),
                                      detail::split_bvh_refs(scratch.refs, scratch.boxes, root.middle, count)};
  struct Range {
    uint32_t first, end;
  };
  std::array<Range, 4> ranges{};
  const Range spans[2] = {{0, root.middle}, {root.middle, count}};
  for (int h = 0; h < 2; ++h) {
    if (!halves[h].leaf) {
      ranges[h * 2] = {spans[h].first, halves[h].middle};
      ranges[h * 2 + 1] = {halves[h].middle, spans[h].end};
    }
  }
  auto& parts = scratch.parts;
  for (auto& p : parts) p.clear();
  scratch.sorted.resize(count);
  const auto build = [&](int i) {
    if (ranges[i].end > ranges[i].first) {
      parts[i].reserve((ranges[i].end - ranges[i].first) / 2);
      detail::build_bvh_range_refs(scratch.refs, scratch.boxes, ranges[i].first, ranges[i].end, parts[i]);
    }
  };
  pool.run_three_and_self(build);
  pool.run_three_and_self([&](int i) {
    const uint32_t first = static_cast<uint32_t>(i) * quarter;
    const uint32_t end = std::min(count, first + quarter);
    const Triangle* const src = triangles.data();
    Triangle* const dst = scratch.sorted.data();
    const detail::BuildRef* const refPtr = scratch.refs.data();
    for (uint32_t k = first; k < end; ++k) {
      dst[k] = src[refPtr[k].idx];
    }
  });
  triangles.swap(scratch.sorted);
  const auto append = [&](const std::vector<Node>& part) {
    const auto base = static_cast<uint32_t>(nodes.size());
    const size_t oldSize = nodes.size();
    nodes.resize(oldSize + part.size());
    for (size_t i = 0; i < part.size(); ++i) {
      Node node = part[i];
      node.escape += base;
      nodes[oldSize + i] = node;
    }
  };
  nodes.push_back(root.node);
  for (int h = 0; h < 2; ++h) {
    const auto index = nodes.size();
    nodes.push_back(halves[h].node);
    if (!halves[h].leaf) {
      append(parts[h * 2]);
      append(parts[h * 2 + 1]);
    }
    nodes[index].escape = static_cast<uint32_t>(nodes.size());
  }
  nodes[0].escape = static_cast<uint32_t>(nodes.size());
}

// A BVH built off the recording (FIFO) thread: submit_bvh_job hands it to a background builder, the
// render worker joins it with wait_bvh_job right before the pass's first encode.
struct BvhJob {
  std::vector<Triangle> triangles;
  std::vector<Node> nodes;
  std::atomic<bool> done{false};
};
void submit_bvh_job(std::shared_ptr<BvhJob> job);
inline void wait_bvh_job(BvhJob& job) { job.done.wait(false, std::memory_order_acquire); }
} // namespace aurora::webgpu::rtgi
