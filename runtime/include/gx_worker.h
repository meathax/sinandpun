#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <type_traits>
#include <utility>

// Dedicated GX thread (Dolphin "dual core"): the game thread records GX HLE calls in order and
// the worker executes them. While active, GX work runs on the worker except inside inline scopes,
// which run on the game thread after the worker has caught up.
namespace GxWorker {

namespace detail {
inline constexpr size_t kAlign = 16;

extern std::atomic<bool> g_active;
extern constinit thread_local bool t_onWorker;
extern constinit thread_local int t_inlineDepth;
extern bool g_fifoPending;
// Game-thread gather-pipe staging: consecutive writes as one big-endian byte run, handed to the
// worker as a single burst record when full or before any other recorded command.
inline constexpr size_t kFifoStageBytes = 8 * 1024;
extern uint8_t g_fifoStage[kFifoStageBytes];
extern size_t g_fifoUsed;

void* Reserve(size_t payloadSize, void (*run)(void*));
void Commit();
void FlushFifo();
} // namespace detail

// Starts the worker unless [video] gx_worker disables it. Call once Aurora is up.
void Start();
void Stop();
// Stops without running queued work; bounded, for fatal exits.
void Abandon();

inline bool Active() noexcept { return detail::g_active.load(std::memory_order_relaxed); }
inline bool OnWorker() noexcept { return detail::t_onWorker; }
// True when a GX entry point on this thread must be recorded instead of executed.
inline bool ShouldDefer() noexcept {
    return Active() && !detail::t_onWorker && detail::t_inlineDepth == 0;
}

template <typename F>
void Submit(F&& fn) {
    using Fn = std::decay_t<F>;
    static_assert(alignof(Fn) <= detail::kAlign, "over-aligned GX command");
    if (detail::g_fifoPending) {
        detail::FlushFifo();
    }
    void* storage = detail::Reserve(sizeof(Fn), [](void* p) {
        struct Destroy {
            Fn* f;
            ~Destroy() { f->~Fn(); }
        } guard{static_cast<Fn*>(p)};
        (*guard.f)();
    });
    new (storage) Fn(std::forward<F>(fn));
    detail::Commit();
}

// Records fn when deferring, otherwise runs it now. Read call-time guest memory before calling.
template <typename F>
void Run(F&& fn) {
    if (ShouldDefer()) {
        Submit(std::forward<F>(fn));
    } else {
        fn();
    }
}

// Gather-pipe writes, coalesced into one byte run per stretch of consecutive writes and replayed
// through the burst path (byte-for-byte equivalent to the sized writes). Inline: every vertex
// word the guest stores to the gather pipe comes through here.
inline void FifoWrite(uint32_t value, uint32_t sizeBytes) {
    // Same widths the direct path pushes: 0 means a full word, wider requests clamp to one word.
    const uint32_t count = (sizeBytes == 0 || sizeBytes > 4) ? 4u : sizeBytes;
    if (detail::g_fifoUsed + 4u > detail::kFifoStageBytes) [[unlikely]] {
        detail::FlushFifo();
    }
    uint8_t* out = detail::g_fifoStage + detail::g_fifoUsed;
    if (count == 4) {
        const uint32_t be = __builtin_bswap32(value);
        std::memcpy(out, &be, sizeof(be));
    } else if (count == 2) {
        const uint16_t be = __builtin_bswap16(static_cast<uint16_t>(value));
        std::memcpy(out, &be, sizeof(be));
    } else {
        out[0] = static_cast<uint8_t>(value);
    }
    detail::g_fifoUsed += count;
    detail::g_fifoPending = true;
    if (detail::g_fifoUsed >= detail::kFifoStageBytes) [[unlikely]] {
        detail::FlushFifo();
    }
}
void FifoBurst(const uint8_t* data, uint32_t sizeBytes);

// Called about every millisecond while the game thread waits in Sync.
void SetWaitCallback(void (*callback)());

// Blocks until every recorded command has executed.
void Sync();

// Hands every recorded command to the worker now without waiting for it.
void Kick();

// Perf counters (SIN_PERF_LOG): Sync wait time and calls since the previous call, and the worker
// thread's cumulative CPU cycles.
void PerfTake(uint64_t& syncNs, uint64_t& syncs, uint64_t& workerCycles);

// GX entry points run inline on the game thread while inside (after a Sync), for work whose
// results the guest needs immediately.
void BeginInline();
void EndInline();

class InlineScope {
public:
    InlineScope() { BeginInline(); }
    ~InlineScope() { EndInline(); }
    InlineScope(const InlineScope&) = delete;
    InlineScope& operator=(const InlineScope&) = delete;
};

} // namespace GxWorker

// Records the enclosing call for the GX worker and returns, or falls through when it should run
// here (worker thread, inline scope, worker disabled).
#define GX_DEFER_CALL(fn, ...)                                                                     \
    do {                                                                                           \
        if (GxWorker::ShouldDefer()) {                                                             \
            GxWorker::Submit([=] { fn(__VA_ARGS__); });                                            \
            return;                                                                                \
        }                                                                                          \
    } while (false)

#define GX_DEFER_CALL0(fn)                                                                         \
    do {                                                                                           \
        if (GxWorker::ShouldDefer()) {                                                             \
            GxWorker::Submit([] { fn(); });                                                        \
            return;                                                                                \
        }                                                                                          \
    } while (false)

// Runs the rest of the enclosing function on this thread once the worker has caught up.
#define GX_SYNC_INLINE() GxWorker::InlineScope gxInlineScope_
