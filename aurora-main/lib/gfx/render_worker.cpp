#include "render_worker.hpp"
#include "presentation.hpp"

#include "../thread.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>

#include <tracy/Tracy.hpp>

namespace aurora::gfx::render_worker {
namespace {
constexpr size_t QueueCapacity = 256;
constexpr auto IdlePumpInterval = std::chrono::milliseconds{1};

BoundedQueue g_queue{QueueCapacity};
WorkCallback g_idleRender, g_idleRelease;
std::atomic_bool g_retireIdle=false;
thread::Thread g_thread;
std::atomic_bool g_running = false;
std::atomic_size_t g_pendingItems = 0;
std::thread::id g_workerThreadId;
std::atomic<ProducerWaitCallback> g_producerWaitCallback = nullptr;
std::atomic_uint32_t g_queuedEndFrames = 0; // EndFrame items pushed but not yet started by the worker
std::atomic_uint32_t g_producersWaiting = 0; // non-worker threads blocked on the worker

void complete_sync(const std::shared_ptr<SyncState>& sync) {
  if (!sync) {
    return;
  }
  ZoneScoped;
  {
    std::lock_guard lock{sync->mutex};
    sync->complete = true;
  }
  sync->cv.notify_all();
}

// SIN_RENDER_PROF=1: once per second log the render worker's per-item wall times (begin/pass/end/other).
const bool g_profile = [] {
  const char* v = std::getenv("SIN_RENDER_PROF");
  return v != nullptr && *v != '\0' && *v != '0';
}();

void profile_item(ItemType type, double ms) {
  struct Agg {
    double sum = 0;
    double max = 0;
    uint32_t count = 0;
  };
  static Agg aggs[6];
  static auto lastLog = std::chrono::steady_clock::now();
  static uint32_t overBudget = 0;
  auto& agg = aggs[std::min<size_t>(static_cast<size_t>(type), 5)];
  agg.sum += ms;
  agg.max = std::max(agg.max, ms);
  ++agg.count;
  if (ms > 8.0) {
    ++overBudget;
  }
  const auto now = std::chrono::steady_clock::now();
  if (now - lastLog < std::chrono::seconds(1)) {
    return;
  }
  lastLog = now;
  static const char* names[] = {"begin", "pass", "end", "sync", "idle", "shutdown"};
  std::string line = "[render-prof]";
  double total = 0;
  for (size_t i = 0; i < 6; ++i) {
    if (aggs[i].count == 0) {
      continue;
    }
    line += " " + std::string(names[i]) + "=" + std::to_string(aggs[i].sum / 1000.0 * 1000.0).substr(0, 7) + "ms/" +
            std::to_string(aggs[i].count) + "(max " + std::to_string(aggs[i].max).substr(0, 5) + ")";
    total += aggs[i].sum;
    aggs[i] = {};
  }
  line += " busy=" + std::to_string(total / 10.0).substr(0, 5) + "% items>8ms=" + std::to_string(overBudget) + "\n";
  overBudget = 0;
  std::fputs(line.c_str(), stderr);
}

void worker_main(std::stop_token token) {
  g_workerThreadId = std::this_thread::get_id();

  while (true) {
    if(g_retireIdle.exchange(false,std::memory_order_acq_rel)) clear_idle_render();
    bool closed = false;
    const bool sceneActive = g_idleRender && presentation::idle_render_active();
    auto item = g_queue.pop_for(sceneActive ? std::chrono::milliseconds{0} : IdlePumpInterval, closed);
    if (!item) {
      if (closed || token.stop_requested()) {
        break;
      }
      if (g_idleRender && presentation::idle_render_active()) {
        const auto start = std::chrono::steady_clock::now();
        g_idleRender();
        if (g_profile) profile_item(ItemType::IdleRender, std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
      }
      continue;
    }

    // Encoding records commands; it does not change GPU resources. Keep the
    // last complete scene renderable while the producer records the next one.
    // Retire it before submission or an explicitly synchronous GPU operation.
    if (item->type == ItemType::EndFrame) g_queuedEndFrames.fetch_sub(1, std::memory_order_acq_rel);
    if (item->type == ItemType::EndFrame ||
        item->type == ItemType::Shutdown || (item->type == ItemType::Sync && item->work)) clear_idle_render();
    if (item->work) {
      ZoneScopedN("QueueItem work");
      if (g_profile) {
        const auto t0 = std::chrono::steady_clock::now();
        item->work();
        profile_item(item->type, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
      } else {
        item->work();
      }
    }
    complete_sync(item->sync);
    g_pendingItems.fetch_sub(1, std::memory_order_acq_rel);
    if (item->type == ItemType::Shutdown) {
      break;
    }
  }

  clear_idle_render();
  g_workerThreadId = {};
}

void enqueue(QueueItem item) {
  ZoneScoped;
  if (is_worker_thread()) {
    if (item.work) {
      item.work();
    }
    complete_sync(item.sync);
    return;
  }

  if (!g_running.load(std::memory_order_acquire)) {
    if (item.work) {
      item.work();
    }
    complete_sync(item.sync);
    return;
  }

  g_pendingItems.fetch_add(1, std::memory_order_acq_rel);
  // A sealed frame is counted before the push, so the worker (possibly still encoding the previous
  // frame's interpolated slots) sees it at once, also while the push waits for queue space.
  const bool endFrame = item.type == ItemType::EndFrame;
  if (endFrame) g_queuedEndFrames.fetch_add(1, std::memory_order_acq_rel);
  if (!g_queue.push(std::move(item))) {
    g_pendingItems.fetch_sub(1, std::memory_order_acq_rel);
    if (endFrame) g_queuedEndFrames.fetch_sub(1, std::memory_order_acq_rel);
  }
}
} // namespace

BoundedQueue::BoundedQueue(size_t capacity) : m_capacity(capacity) {}

bool BoundedQueue::push(QueueItem item) {
  ZoneScoped;
  std::unique_lock lock{m_mutex};
  wait_servicing(m_notFull, lock, [&] { return m_closed || m_items.size() < m_capacity; });
  if (m_closed) {
    return false;
  }
  m_items.emplace_back(std::move(item));
  lock.unlock();
  m_notEmpty.notify_one();
  return true;
}

std::optional<QueueItem> BoundedQueue::pop_for(std::chrono::milliseconds timeout, bool& closed) {
  std::unique_lock lock{m_mutex};
  thread::wait_for(m_notEmpty, lock, timeout, [&] { return m_closed || !m_items.empty(); });
  closed = m_closed && m_items.empty();
  if (m_items.empty()) {
    return std::nullopt;
  }
  auto item = std::move(m_items.front());
  m_items.pop_front();
  lock.unlock();
  m_notFull.notify_one();
  return item;
}

void BoundedQueue::close() {
  {
    std::lock_guard lock{m_mutex};
    m_closed = true;
  }
  m_notEmpty.notify_all();
  m_notFull.notify_all();
}

void BoundedQueue::reset() {
  {
    std::lock_guard lock{m_mutex};
    m_items.clear();
    m_closed = false;
  }
  m_notFull.notify_all();
}

size_t BoundedQueue::size() const {
  std::lock_guard lock{m_mutex};
  return m_items.size();
}

FrameSlotPool::FrameSlotPool(size_t slotCount) : m_freeSlots(slotCount, true) {}

size_t FrameSlotPool::acquire() {
  std::unique_lock lock{m_mutex};
  wait_servicing(m_cv, lock, [&] {
    for (const bool free : m_freeSlots) {
      if (free) {
        return true;
      }
    }
    return false;
  });
  for (size_t i = 0; i < m_freeSlots.size(); ++i) {
    if (m_freeSlots[i]) {
      m_freeSlots[i] = false;
      return i;
    }
  }
  return 0;
}

std::optional<size_t> FrameSlotPool::try_acquire() {
  std::lock_guard lock{m_mutex};
  for (size_t i = 0; i < m_freeSlots.size(); ++i) {
    if (m_freeSlots[i]) {
      m_freeSlots[i] = false;
      return i;
    }
  }
  return std::nullopt;
}

void FrameSlotPool::release(size_t slot) {
  {
    std::lock_guard lock{m_mutex};
    if (slot < m_freeSlots.size()) {
      m_freeSlots[slot] = true;
    }
  }
  m_cv.notify_one();
}

void FrameSlotPool::reset() {
  {
    std::lock_guard lock{m_mutex};
    std::fill(m_freeSlots.begin(), m_freeSlots.end(), true);
  }
  m_cv.notify_all();
}

size_t FrameSlotPool::free_count() const {
  std::lock_guard lock{m_mutex};
  return static_cast<size_t>(std::ranges::count(m_freeSlots, true));
}

void clear_idle_render() {
  g_idleRender = {};
  auto release = std::exchange(g_idleRelease, {});
  if (release) release();
}
void request_idle_retire() { g_retireIdle.store(true,std::memory_order_release); }
void set_idle_render(WorkCallback render, WorkCallback release) {
  clear_idle_render();
  g_idleRelease = std::move(release);
  g_idleRender = std::move(render);
}

void initialize() {
  if (g_running.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  g_queue.reset();
  g_pendingItems.store(0, std::memory_order_release);
  g_queuedEndFrames.store(0, std::memory_order_release);
  g_thread = thread::Thread{{
                                .name = "Aurora render worker",
                                .priority = thread::Priority::High,
                                .affinity = thread::Affinity::SharedCache,
                            },
                            worker_main};
}

void shutdown() {
  if (!g_running.load(std::memory_order_acquire)) {
    return;
  }
  enqueue({
      .type = ItemType::Shutdown,
  });
  if (g_thread.joinable()) {
    g_thread.join();
  }
  g_running.store(false, std::memory_order_release);
  g_queue.close();
  g_queue.reset();
  g_pendingItems.store(0, std::memory_order_release);
  g_queuedEndFrames.store(0, std::memory_order_release);
}

void enqueue_begin_frame(uint64_t frameId, WorkCallback work) {
  enqueue({
      .type = ItemType::BeginFrame,
      .frameId = frameId,
      .work = std::move(work),
  });
}

void enqueue_encode_pass(uint64_t frameId, uint32_t passIndex, WorkCallback work) {
  enqueue({
      .type = ItemType::EncodePass,
      .frameId = frameId,
      .passIndex = passIndex,
      .work = std::move(work),
  });
}

void enqueue_end_frame(uint64_t frameId, WorkCallback work) {
  enqueue({
      .type = ItemType::EndFrame,
      .frameId = frameId,
      .work = std::move(work),
  });
}

bool newer_frame_pending() noexcept {
  return g_queuedEndFrames.load(std::memory_order_acquire) != 0 ||
         g_producersWaiting.load(std::memory_order_acquire) != 0;
}

bool work_pending() noexcept { return g_pendingItems.load(std::memory_order_acquire) != 0; }

ProducerWaitScope::ProducerWaitScope() noexcept : m_counted(!is_worker_thread()) {
  if (m_counted) g_producersWaiting.fetch_add(1, std::memory_order_acq_rel);
}

ProducerWaitScope::~ProducerWaitScope() {
  if (m_counted) g_producersWaiting.fetch_sub(1, std::memory_order_acq_rel);
}

void enqueue_work(WorkCallback work) {
  enqueue({
      .type = ItemType::Sync,
      .work = std::move(work),
  });
}

void synchronize() {
  if (is_worker_thread()) {
    return;
  }

  ZoneScoped;
  auto sync = std::make_shared<SyncState>();
  enqueue({
      .type = ItemType::Sync,
      .sync = sync,
  });
  std::unique_lock lock{sync->mutex};
  wait_servicing(sync->cv, lock, [&] { return sync->complete; });
}

bool synchronize_for(std::chrono::microseconds timeout) {
  if (is_worker_thread()) {
    return true;
  }

  ZoneScoped;
  auto sync = std::make_shared<SyncState>();
  enqueue({
      .type = ItemType::Sync,
      .sync = sync,
  });
  std::unique_lock lock{sync->mutex};
  ProducerWaitScope waiting;
  return thread::wait_for(sync->cv, lock, timeout, [&] { return sync->complete; });
}

bool is_worker_thread() noexcept { return g_workerThreadId == std::this_thread::get_id(); }

bool is_idle() noexcept { return g_pendingItems.load(std::memory_order_acquire) == 0; }

void set_producer_wait_callback(ProducerWaitCallback callback) noexcept {
  g_producerWaitCallback.store(callback, std::memory_order_release);
}

ProducerWaitCallback producer_wait_callback() noexcept {
  return g_producerWaitCallback.load(std::memory_order_acquire);
}

void service_producer_wait() noexcept {
  if (is_worker_thread()) {
    return;
  }
  if (const auto callback = producer_wait_callback()) {
    callback();
  }
}

} // namespace aurora::gfx::render_worker
