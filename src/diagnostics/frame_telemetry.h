#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

#include "frame_diag.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <thread>

namespace brp::diag {

// Transport sequence is not exposed by the chiaki video callback. Keep the
// sentinel explicit so telemetry can distinguish "unknown" from sequence zero.
constexpr std::uint32_t kTransportSeqUnavailable = 0xFFFFFFFFu;
constexpr std::int32_t kTelemetryUnavailable = -1;

enum TelemetryFlag : std::uint8_t {
    kTelemetryTransportSeqUnavailable = 1u << 0,
    kTelemetrySampleUnavailable = 1u << 1,
    kTelemetryClassifierEvidenceUnavailable = 1u << 2,
};

enum class FrameSampleSource : std::uint8_t {
    Unavailable = 0,
    CpuRgba = 1,
    GpuNv12Luma = 2,
    GpuRgbaFallback = 3,
};

enum class DuplicateClass : std::uint8_t {
    Unknown = 0,
    Unique = 1,
    NearDuplicate = 2,
    Duplicate = 3,
};

enum class FrameStage : std::uint8_t {
    Decode = 0,
    Queue = 1,
    Take = 2,
    Discard = 3,
    Control = 4,
};

// One ring per production stage. Each ring has exactly one producer thread:
// Decode = decode thread, Take = presenter/take thread, Control = lifecycle
// caller under frame_mutex_. A diagnostics consumer may drain any of them from
// one thread; the per-ring SPSC contract is unchanged.
enum class TelemetryRingId : std::uint8_t {
    Decode = 0,
    Take = 1,
    Control = 2,
    Count = 3,
};

struct TelemetryRingStats {
    std::size_t size = 0;
    // Cumulative since the ring was created or explicitly reset. Production
    // session start no longer resets the rings, so this is lifetime overflow.
    std::uint64_t dropped = 0;
};

enum class FrameDisposition : std::uint8_t {
    Queued = 0,
    Submitted = 1,
    DuplicateTrimmed = 2,
    NearDuplicateTrimmed = 3,
    FreshUniqueDropped = 4,
    StaleUniqueDropped = 5,
    Discarded = 6,
    DiscardedAtTeardown = 7,
};

// Decoder sample-source constants: 0 none, 1 CPU RGBA, 2 GPU RGBA, 3 GPU NV12
// luma. The mapping lives here so the provenance contract can be tested
// without constructing a decoder.
inline FrameSampleSource SampleSourceForClassifier(int source) {
    switch (source) {
        case 1:
            return FrameSampleSource::CpuRgba;
        case 2:
            return FrameSampleSource::GpuRgbaFallback;
        case 3:
            return FrameSampleSource::GpuNv12Luma;
        default:
            return FrameSampleSource::Unavailable;
    }
}

inline DuplicateClass DuplicateClassFor(bool duplicate, bool near_duplicate) {
    if (duplicate) {
        return DuplicateClass::Duplicate;
    }
    if (near_duplicate) {
        return DuplicateClass::NearDuplicate;
    }
    return DuplicateClass::Unique;
}

// A comparison has evidence only after two valid samples were compared. The
// first frame, a reset, or a sample-size mismatch leaves -1.
inline bool ClassifierEvidenceAvailable(int zero, int changed) {
    return zero >= 0 && changed >= 0;
}

enum class FrameReason : std::uint8_t {
    None = 0,
    QueueCapacity = 1,
    QueuePressure = 2,
    DecoderOverflow = 3,
    Teardown = 4,
    FeedFailure = 5,
    Watchdog = 6,
    QueueOverflow = 7,
};

struct FrameTrace {
    std::uint64_t session_id = 0;
    std::uint64_t source_id = 0;
    std::uint64_t qpc = 0;
    std::uint64_t qpc_decode_start = 0;
    // Decode output available (after avcodec_receive_frame).
    std::uint64_t qpc_receive_end = 0;
    // Decode + colour conversion complete (after Convert).
    std::uint64_t qpc_decode_end = 0;
    std::uint64_t qpc_sample_start = 0;
    std::uint64_t qpc_sample_end = 0;
    // Queue insertion; queue_wait_us is measured from this point only.
    std::uint64_t qpc_enqueued = 0;
    std::uint32_t queue_depth = 0;
    std::uint32_t queue_depth_at_take = 0;
    std::uint32_t queue_wait_us = 0;
    std::uint32_t transport_seq = kTransportSeqUnavailable;
    std::int32_t sample_zero = kTelemetryUnavailable;
    std::int32_t sample_changed = kTelemetryUnavailable;
    std::uint8_t stage = static_cast<std::uint8_t>(FrameStage::Decode);
    std::uint8_t disposition =
        static_cast<std::uint8_t>(FrameDisposition::Queued);
    std::uint8_t reason = static_cast<std::uint8_t>(FrameReason::None);
    std::uint8_t sample_source =
        static_cast<std::uint8_t>(FrameSampleSource::Unavailable);
    std::uint8_t duplicate_class =
        static_cast<std::uint8_t>(DuplicateClass::Unknown);
    std::uint8_t flags = static_cast<std::uint8_t>(
        kTelemetryTransportSeqUnavailable | kTelemetrySampleUnavailable |
        kTelemetryClassifierEvidenceUnavailable);
    std::uint16_t reserved = 0;
};

struct TelemetryConfig {
    bool trace_enabled = false;
    bool verbose = false;
};

inline TelemetryConfig TelemetryConfigFromEnvironment() {
    TelemetryConfig config;
    if (const char* value = std::getenv("BRP_FRAME_TRACE")) {
        config.trace_enabled = value[0] != '\0' && std::atoi(value) != 0;
    }
    if (const char* value = std::getenv("BRP_FRAME_TRACE_VERBOSE")) {
        config.verbose = value[0] != '\0' && std::atoi(value) != 0;
    }
    return config;
}

inline const TelemetryConfig& TelemetryConfigRef() {
    static const TelemetryConfig config = TelemetryConfigFromEnvironment();
    return config;
}

inline bool TraceEnabled() { return TelemetryConfigRef().trace_enabled; }
inline bool TraceVerbose() {
    return TelemetryConfigRef().trace_enabled && TelemetryConfigRef().verbose;
}

inline double QpcDeltaUs(std::uint64_t start, std::uint64_t end) {
    return static_cast<double>(end - start) * 1000000.0 /
           static_cast<double>(QpcFrequency());
}

// Fixed-size SPSC ring. Each stage/thread owns one logical producer; Push is
// lock-free and allocation-free. Consumer drains and lifecycle resets are
// serialized by mutexes so concurrent callers cannot corrupt the tail or
// overlap a reset. A full ring drops the newest event and increments a bounded
// overflow counter, which is itself part of the telemetry snapshot.
class TraceRing {
public:
    static constexpr std::size_t kCapacity = 256;

    bool Push(const FrameTrace& trace) {
        if (!BeginOp()) {
            return false;
        }
        const std::uint64_t head = head_.load(std::memory_order_relaxed);
        const std::uint64_t tail = tail_.load(std::memory_order_acquire);
        if (head - tail >= kCapacity) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            EndOp();
            return false;
        }
        entries_[static_cast<std::size_t>(head % kCapacity)] = trace;
        head_.store(head + 1, std::memory_order_release);
        EndOp();
        return true;
    }

    bool TryPop(FrameTrace& out) {
        // The consumer mutex serializes drains. This is diagnostics-only; it
        // keeps a second caller from reading the same tail slot and makes the
        // single-consumer requirement safe to enforce rather than document-only.
        std::lock_guard<std::mutex> lock(consumer_mutex_);
        return TryPopLocked(out);
    }

    // Bounded drain for a diagnostics consumer. Returns the number of records
    // copied into `out`; never allocates. A whole Drain batch is serialized
    // against other consumers so records are delivered exactly once.
    std::size_t Drain(FrameTrace* out, std::size_t max) {
        if (!out) {
            return 0;
        }
        std::lock_guard<std::mutex> lock(consumer_mutex_);
        std::size_t count = 0;
        while (count < max && TryPopLocked(out[count])) {
            ++count;
        }
        return count;
    }

    std::size_t Size() const {
        if (resetting_.load(std::memory_order_acquire)) {
            return 0;
        }
        const std::uint64_t head = head_.load(std::memory_order_acquire);
        const std::uint64_t tail = tail_.load(std::memory_order_acquire);
        // A reset that started between the two loads must not turn the
        // unsigned subtraction into a huge transient size.
        if (resetting_.load(std::memory_order_acquire) || head < tail) {
            return 0;
        }
        return static_cast<std::size_t>(head - tail);
    }

    std::uint64_t Dropped() const {
        return dropped_.load(std::memory_order_relaxed);
    }

    // Lifecycle-only reset. Resets are serialized, wait for in-flight
    // Push/TryPop operations to leave, and exclude Drain batches. This is never
    // on the hot path; production session start no longer calls it.
    void Reset() {
        std::lock_guard<std::mutex> reset_lock(reset_mutex_);
        std::lock_guard<std::mutex> consumer_lock(consumer_mutex_);
        resetting_.store(true, std::memory_order_release);
        while (active_.load(std::memory_order_acquire) != 0) {
            std::this_thread::yield();
        }
        head_.store(0, std::memory_order_relaxed);
        tail_.store(0, std::memory_order_relaxed);
        dropped_.store(0, std::memory_order_relaxed);
        resetting_.store(false, std::memory_order_release);
    }

private:
    bool TryPopLocked(FrameTrace& out) {
        if (!BeginOp()) {
            return false;
        }
        const std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        const std::uint64_t head = head_.load(std::memory_order_acquire);
        if (tail == head) {
            EndOp();
            return false;
        }
        out = entries_[static_cast<std::size_t>(tail % kCapacity)];
        tail_.store(tail + 1, std::memory_order_release);
        EndOp();
        return true;
    }

    bool BeginOp() {
        if (resetting_.load(std::memory_order_acquire)) {
            return false;
        }
        active_.fetch_add(1, std::memory_order_acq_rel);
        if (resetting_.load(std::memory_order_acquire)) {
            active_.fetch_sub(1, std::memory_order_release);
            return false;
        }
        return true;
    }

    void EndOp() { active_.fetch_sub(1, std::memory_order_release); }

    std::array<FrameTrace, kCapacity> entries_{};
    std::atomic<std::uint64_t> head_{0};
    std::atomic<std::uint64_t> tail_{0};
    std::atomic<std::uint64_t> dropped_{0};
    std::atomic<int> active_{0};
    std::atomic<bool> resetting_{false};
    std::mutex consumer_mutex_;
    std::mutex reset_mutex_;
};

// Aggregate source-frame dispositions. These are cumulative for the session and
// are deliberately separate from the interval counters in StreamStats.
struct SourceDispositionCounters {
    std::atomic<std::uint64_t> queued{0};
    std::atomic<std::uint64_t> submitted{0};
    std::atomic<std::uint64_t> duplicate_trimmed{0};
    std::atomic<std::uint64_t> near_duplicate_trimmed{0};
    std::atomic<std::uint64_t> fresh_unique_dropped{0};
    std::atomic<std::uint64_t> stale_unique_dropped{0};
    std::atomic<std::uint64_t> discarded{0};
    std::atomic<std::uint64_t> teardown_encoded{0};
    std::atomic<std::uint64_t> teardown_decoded_unique{0};
    std::atomic<std::uint64_t> teardown_decoded_duplicate{0};
    std::atomic<std::uint64_t> teardown_decoded_near{0};

    void Reset() {
        queued.store(0, std::memory_order_relaxed);
        submitted.store(0, std::memory_order_relaxed);
        duplicate_trimmed.store(0, std::memory_order_relaxed);
        near_duplicate_trimmed.store(0, std::memory_order_relaxed);
        fresh_unique_dropped.store(0, std::memory_order_relaxed);
        stale_unique_dropped.store(0, std::memory_order_relaxed);
        discarded.store(0, std::memory_order_relaxed);
        teardown_encoded.store(0, std::memory_order_relaxed);
        teardown_decoded_unique.store(0, std::memory_order_relaxed);
        teardown_decoded_duplicate.store(0, std::memory_order_relaxed);
        teardown_decoded_near.store(0, std::memory_order_relaxed);
    }
};

struct SourceDispositionSnapshot {
    std::uint64_t session_id = 0;
    std::uint64_t queued = 0;
    std::uint64_t submitted = 0;
    std::uint64_t duplicate_trimmed = 0;
    std::uint64_t near_duplicate_trimmed = 0;
    std::uint64_t fresh_unique_dropped = 0;
    std::uint64_t stale_unique_dropped = 0;
    std::uint64_t discarded = 0;
    std::uint64_t teardown_encoded = 0;
    std::uint64_t teardown_decoded_unique = 0;
    std::uint64_t teardown_decoded_duplicate = 0;
    std::uint64_t teardown_decoded_near = 0;
};

inline SourceDispositionSnapshot SnapshotDispositions(
    const SourceDispositionCounters& counters, std::uint64_t session_id) {
    SourceDispositionSnapshot out;
    out.session_id = session_id;
    out.queued = counters.queued.load(std::memory_order_relaxed);
    out.submitted = counters.submitted.load(std::memory_order_relaxed);
    out.duplicate_trimmed =
        counters.duplicate_trimmed.load(std::memory_order_relaxed);
    out.near_duplicate_trimmed =
        counters.near_duplicate_trimmed.load(std::memory_order_relaxed);
    out.fresh_unique_dropped =
        counters.fresh_unique_dropped.load(std::memory_order_relaxed);
    out.stale_unique_dropped =
        counters.stale_unique_dropped.load(std::memory_order_relaxed);
    out.discarded = counters.discarded.load(std::memory_order_relaxed);
    out.teardown_encoded =
        counters.teardown_encoded.load(std::memory_order_relaxed);
    out.teardown_decoded_unique =
        counters.teardown_decoded_unique.load(std::memory_order_relaxed);
    out.teardown_decoded_duplicate =
        counters.teardown_decoded_duplicate.load(std::memory_order_relaxed);
    out.teardown_decoded_near =
        counters.teardown_decoded_near.load(std::memory_order_relaxed);
    return out;
}

}  // namespace brp::diag
