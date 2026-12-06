#pragma once

#include "rtgi.hpp"
#include <absl/container/flat_hash_map.h>
#include <bit>
#include <cmath>
#include <limits>

namespace aurora::webgpu::rtgi {

// The camera rows are sampled on the thread submitting GX draws. A rigid
// camera permits an inexpensive inverse and preserves world-space identity.
struct Camera {
  std::array<float, 12> view{};
  uint32_t scene = 0;

  bool valid() const noexcept {
    for (unsigned i = 0; i < 3; ++i) {
      for (unsigned j = i; j < 3; ++j) {
        const float dot = view[i * 4] * view[j * 4] + view[i * 4 + 1] * view[j * 4 + 1] +
                          view[i * 4 + 2] * view[j * 4 + 2];
        if (!(std::abs(dot - float(i == j)) < 0.012f)) return false;
      }
    }
    return true;
  }

  Point to_world(const Point& p) const noexcept {
    const float dx = p[0] - view[3];
    const float dy = p[1] - view[7];
    const float dz = p[2] - view[11];
    return {
        view[0] * dx + view[4] * dy + view[8] * dz,
        view[1] * dx + view[5] * dy + view[9] * dz,
        view[2] * dx + view[6] * dy + view[10] * dz,
    };
  }

  Point to_view(const Point& p) const noexcept {
    return {
        view[0] * p[0] + view[1] * p[1] + view[2] * p[2] + view[3],
        view[4] * p[0] + view[5] * p[1] + view[6] * p[2] + view[7],
        view[8] * p[0] + view[9] * p[1] + view[10] * p[2] + view[11],
    };
  }
};

class GeometryHistory {
public:
  void clear() {
    entries.clear();
    lastCamera = {};
    frame = 0;
  }

  size_t extend(std::vector<Triangle>& live, const Camera& camera, const std::array<float, 4>& projection,
                const std::array<float, 2>& screenCenter) {
    if (!camera.valid()) {
      clear();
      return 0;
    }
    const Point position = camera.to_world({});
    const Point old = lastCamera.to_world({});
    const float facing =
        camera.view[8] * lastCamera.view[8] + camera.view[9] * lastCamera.view[9] + camera.view[10] * lastCamera.view[10];
    const float dx = position[0] - old[0];
    const float dy = position[1] - old[1];
    const float dz = position[2] - old[2];
    if (frame && (lastCamera.scene != camera.scene || facing < 0.82f || dx * dx + dy * dy + dz * dz > 130.f * 130.f))
      clear();
    lastCamera = camera;
    ++frame;
    const auto liveCount = live.size();
    // Observe a stable subset of large triangles. Thin and small triangles
    // provide weak diffuse bounce and are poor candidates for retention.
    const size_t stride = std::max<size_t>(2, (liveCount + 2399) / 2400);
    for (size_t i = 0; i < liveCount; i += stride) {
      const auto& t = live[i];
      const float ex = std::max(t.a[0], std::max(t.b[0], t.c[0])) - std::min(t.a[0], std::min(t.b[0], t.c[0]));
      const float ey = std::max(t.a[1], std::max(t.b[1], t.c[1])) - std::min(t.a[1], std::min(t.b[1], t.c[1]));
      const float ez = std::max(t.a[2], std::max(t.b[2], t.c[2])) - std::min(t.a[2], std::min(t.b[2], t.c[2]));
      if (std::max(ex, std::max(ey, ez)) < 12.f) continue;
      const Triangle world{camera.to_world(t.a), t.red, camera.to_world(t.b), t.green, camera.to_world(t.c), t.blue};
      const uint64_t key = world_key(world);
      auto it = entries.find(key);
      if (it == entries.end()) {
        if (entries.size() < HistoryLimit) entries.emplace(key, Entry{world, frame, 1});
        continue;
      }
      auto& entry = it->second;
      if (entry.lastSeen == frame) continue;
      entry.stability = frame - entry.lastSeen <= 4 ? std::min(30u, entry.stability + 1) : 1;
      entry.lastSeen = frame;
      entry.world = world;
    }

    const size_t maxLive = std::min(TriangleLimit, liveCount + RetainLimit);
    for (auto it = entries.begin(); it != entries.end();) {
      const auto& entry = it->second;
      const unsigned age = frame - entry.lastSeen;
      if (age > (entry.stability >= 5 ? 120u : 8u)) {
        entries.erase(it++);
        continue;
      }
      ++it;
      if (age < 2 || entry.stability < 5 || live.size() >= maxLive) continue;
      const auto& w = entry.world;
      const Triangle local{camera.to_view(w.a), w.red, camera.to_view(w.b), w.green, camera.to_view(w.c), w.blue};
      if (outside_view(local, projection, screenCenter)) live.push_back(local);
    }
    return live.size() - liveCount;
  }

private:
  static constexpr size_t HistoryLimit = 9000;
  static constexpr size_t RetainLimit = 1600;
  struct Entry {
    Triangle world;
    unsigned lastSeen;
    unsigned stability;
  };
  absl::flat_hash_map<uint64_t, Entry> entries;
  Camera lastCamera{};
  unsigned frame = 0;

  static uint64_t world_key(const Triangle& world) noexcept {
    uint64_t hash = 14695981039346656037ull;
    const auto append = [&](int32_t value) noexcept { hash = (hash ^ uint32_t(value)) * 1099511628211ull; };
    const auto appendPt = [&](const Point& p) noexcept {
      append(static_cast<int32_t>(std::lrintf(p[0] * 0.5f)));
      append(static_cast<int32_t>(std::lrintf(p[1] * 0.5f)));
      append(static_cast<int32_t>(std::lrintf(p[2] * 0.5f)));
    };
    appendPt(world.a);
    appendPt(world.b);
    appendPt(world.c);
    append(static_cast<int32_t>(world.red * 63.f));
    append(static_cast<int32_t>(world.green * 63.f));
    append(static_cast<int32_t>(world.blue * 63.f));
    return hash;
  }

  static bool outside_view(const Triangle& t, const std::array<float, 4>& projection,
                           const std::array<float, 2>& center) noexcept {
    const float p0 = projection[0], p1 = projection[1];
    const float c0 = center[0], c1 = center[1];
    auto classify = [&](const Point& p, float& minDist) noexcept -> unsigned {
      const float z = -p[2];
      const float x = p[0] * p0 + z * c0;
      const float y = -p[1] * p1 + z * c1;
      const float edge = 1.04f * (z > 0.f ? z : 0.f);
      const float d = p[0] * p[0] + p[1] * p[1] + p[2] * p[2];
      if (d < minDist) minDist = d;
      return unsigned(x < -edge) | (unsigned(x > edge) << 1) | (unsigned(y < -edge) << 2) |
             (unsigned(y > edge) << 3) | (unsigned(z <= 0.f) << 4);
    };
    float distance = std::numeric_limits<float>::max();
    unsigned common = classify(t.a, distance);
    if (!common) return false;
    common &= classify(t.b, distance);
    if (!common) return false;
    common &= classify(t.c, distance);
    return common && distance < 3500.f * 3500.f;
  }
};
} // namespace aurora::webgpu::rtgi
