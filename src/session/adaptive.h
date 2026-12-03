#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

// Small, deterministic buffer policies shared by the session engine and the
// foundation tests. Keeping them pure makes the "does this adapt?" question
// testable without a PS5 or a specific network adapter.
namespace brp::session {

// Takion receive window and SO_RCVBUF. 160 ms of the requested bitrate is
// enough for a Wi-Fi jitter burst plus a scheduler delay; the 512 KB floor
// keeps low-bitrate sessions robust and the 4 MB cap stops a stalled decoder
// from accumulating seconds of buffered video.
inline std::uint32_t ReceiveWindowBytes(int bitrate_kbps) {
    const long long bytes = static_cast<long long>(bitrate_kbps) * 20;
    return static_cast<std::uint32_t>(
        std::clamp<long long>(bytes, 512LL * 1024LL, 4LL * 1024LL * 1024LL));
}

// Compressed-access-unit queue depth: ~300 ms of the stream. The decode thread
// drains this at a few milliseconds per frame, so the extra depth only matters
// during a burst; a fixed two-frame queue used to drop and request an IDR on
// every hiccup.
inline int EncodedQueueFrames(int fps, bool buffered) {
    const int rate = fps >= 50 ? 60 : 30;
    const int base = std::clamp(rate * 300 / 1000, 8, 40);
    return buffered ? std::min(48, base + base / 3) : base;
}

// "Frame buffer 0" still gets one frame of slack while NoteLoss recovery is in
// progress. It decays back to zero after the calm window.
inline int AdaptiveZeroBuffer(int target) {
    return std::clamp(target - 1, 0, 1);
}

// Target decoded-queue depth before the +1 presentation frame. Buffer 0 stays
// adaptive but never above one spare; a configured buffer is a floor for the
// steady-state target, clamped by the adaptive ceiling.
inline int BufferedQueueTarget(int configured, int adaptive_target, int floor) {
    const int buffer = std::clamp(configured, 0, 6);
    if (buffer == 0) {
        return AdaptiveZeroBuffer(adaptive_target);
    }
    return std::max(std::clamp(floor, 1, 3),
                    std::clamp(adaptive_target, 1, buffer));
}

// A unique frame is "fresh" while it is no older than two nominal source
// intervals; older than that it is stale and safe to trim first. The content
// rate is the measured unique rate, not the wire rate: a 30 fps game inside a
// 60 fps container has a 66.7 ms freshness window.
inline double StaleDropThresholdMs(int content_fps) {
    return 2000.0 / static_cast<double>(std::clamp(content_fps, 24, 120));
}

inline bool IsFreshUniqueDrop(double age_ms, int content_fps) {
    return age_ms >= 0.0 && age_ms <= StaleDropThresholdMs(content_fps);
}

// Advance a phase-locked source clock by one display interval. The phase is
// in source-frame units: below one means this display tick has no source slot;
// a delayed tick may release at most one frame (no catch-up burst), and a long
// stall cannot leave more than one frame of phase debt.
inline bool PacerFrameDue(double& phase, double elapsed_s, double source_fps) {
    phase += std::max(0.0, elapsed_s) * source_fps;
    if (phase < 1.0 - 1e-9) {
        if (phase < 0.0) {
            phase = 0.0;
        }
        return false;
    }
    phase -= 1.0;
    if (phase > 1.0) {
        phase = 1.0;
    }
    return true;
}

// Effective content rate for a DLSS-G/FSR-G pair. The long-window average is
// the steady state; a shorter measured unique-frame interval is a burst and
// must be consumed at the burst rate instead of waiting on the old grid. A
// 30 fps stream that briefly produces 60 fps unique frames therefore gets a
// 60 fps pair for those frames, without changing the queue depth or the
// default buffer. Duplicate frames are skipped by the caller and never enter
// this estimate.
inline double FgPairContentFps(double measured_unique_fps,
                               double last_unique_interval_ms) {
    double content = std::clamp(measured_unique_fps, 24.0, 120.0);
    if (last_unique_interval_ms >= 6.0 && last_unique_interval_ms <= 50.0) {
        content = std::max(content, 1000.0 / last_unique_interval_ms);
    }
    return std::clamp(content, 24.0, 120.0);
}

inline double FgPairIntervalSeconds(double measured_unique_fps,
                                    double last_unique_interval_ms) {
    return 1.0 / FgPairContentFps(measured_unique_fps, last_unique_interval_ms);
}

// Per-output-frame step of a pair schedule. The caller stores the pair
// interval in milliseconds; do not convert it to seconds or back in the log.
inline double FgStepMs(double pair_interval_ms, int slots) {
    return std::max(0.0, pair_interval_ms) /
           static_cast<double>(std::max(1, slots));
}

// Source-phase eligibility. The phase pacer must not stay on a 30 fps grid
// while a native 30/45 fps stream briefly produces 60 fps unique frames. This
// still releases at most one frame per tick, so it cannot create a catch-up
// burst; it only stops refusing the extra source frame.
inline double PacerBurstFps(double base_fps, double last_unique_interval_ms) {
    double fps = std::clamp(base_fps, 24.0, 60.0);
    if (last_unique_interval_ms >= 6.0 && last_unique_interval_ms <= 50.0) {
        fps = std::max(fps, 1000.0 / last_unique_interval_ms);
    }
    return std::clamp(fps, 24.0, 60.0);
}

// A short 60 fps burst must not collapse back to 30 fps on the first longer
// interval just because a pair was late. Hold the burst rate for a few pairs;
// a sustained 30 fps source never sets it, and a sustained 60 fps source
// refreshes it on every pair.
class FgBurstRate {
public:
    static constexpr int kHoldPairs = 3;

    void Reset() {
        burst_fps_ = 0.0;
        hold_ = 0;
    }

    double Update(double last_unique_interval_ms, double average_fps) {
        const double average = std::clamp(average_fps, 24.0, 120.0);
        if (last_unique_interval_ms <= 0.0) {
            // No recent unique interval: after a pause or a timestamp
            // discontinuity, do not carry a stale burst into the resume.
            Reset();
            return average;
        }
        if (last_unique_interval_ms >= 6.0 && last_unique_interval_ms <= 50.0) {
            const double fps = 1000.0 / last_unique_interval_ms;
            if (fps > average + 1.0) {
                burst_fps_ = std::clamp(fps, 24.0, 120.0);
                hold_ = kHoldPairs;
            }
        }
        if (hold_ > 0) {
            --hold_;
            return std::max(average, burst_fps_);
        }
        burst_fps_ = 0.0;
        return average;
    }

private:
    double burst_fps_ = 0.0;
    int hold_ = 0;
};

// Source cadence from decoder completion timestamps. Negative deltas and
// discontinuities are ignored rather than poisoning the pacer. The accepted
// window covers 20..125 fps; the pacer clamps the result again.
inline double SourceIntervalMs(double previous_decoded_ms,
                               double current_decoded_ms) {
    if (!(previous_decoded_ms > 0.0) || !(current_decoded_ms > previous_decoded_ms)) {
        return 0.0;
    }
    const double delta = current_decoded_ms - previous_decoded_ms;
    return (delta >= 6.0 && delta <= 50.0) ? delta : 0.0;
}

// Advance the pair output grid without accumulating debt. A pacer that is
// late by more than 5 ms restarts one ready-lead ahead instead of trying to
// replay every missed slot; on-time pairs keep the phase-locked grid.
inline double FgOutputBase(double previous_due_s, double now_s) {
    constexpr double kReadyLeadSeconds = 0.001;
    // Never schedule the first generated frame in the past. A previous pair
    // that is already inside the lead window is shifted to now+lead instead of
    // being presented late; the cadence continues from that point.
    if (previous_due_s < 0.0 || previous_due_s < now_s + kReadyLeadSeconds) {
        return now_s + kReadyLeadSeconds;
    }
    return previous_due_s;
}

// Find the first visually repeatable frame anywhere in a queue. The old
// buffer-0 path only removed repeats at the head; a queue such as
// [unique, duplicate, unique] then dropped the head unique frame even though
// the duplicate was free to discard. Keeping this search pure makes that
// ordering rule deterministic and testable.
template <typename Container, typename Predicate>
int FindRepeatedFrameIndex(const Container& frames, Predicate repeated) {
    int index = 0;
    for (const auto& frame : frames) {
        if (repeated(frame)) {
            return index;
        }
        ++index;
    }
    return -1;
}

// A decoded queue with three frames is already two source intervals deep in
// buffer 0. That is the pressure threshold the Phase 1.3 correlation uses.
inline constexpr int kQueuePressureDepth = 3;

inline bool QueuePressureObserved(int depth) {
    return depth >= kQueuePressureDepth;
}

// Lightweight snapshot taken only when queue pressure is observed. It holds
// enough to classify the event without storing or logging every frame.
struct QueuePressureSample {
    std::uint64_t seq = 0;
    int depth = 0;               // depth at entry, before repeat compaction
    int allowed = 0;             // presentation allowance after the policy
    int remaining_depth = 0;     // depth after this take
    int configured_buffer = 0;
    double oldest_age_ms = 0.0;
    double newest_age_ms = 0.0;
    bool head_duplicate = false;
    bool newest_duplicate = false;
    bool any_duplicate = false;
    bool any_near_duplicate = false;
    bool dropped_duplicate = false;
    bool dropped_unique = false;
    bool dropped_fresh = false;
    bool dropped_stale = false;
    bool emergency_raised = false;
    bool target_raised = false;
    int dropped_total = 0;
};

inline double FrameAgeMs(double decoded_ms, double now_ms) {
    const double age = now_ms - decoded_ms;
    return age >= 0.0 ? age : 0.0;
}

// Small bounded pool for compressed access-unit buffers. The RTP callback
// copies each network unit before handing it to the decode thread; reusing the
// vector capacity avoids an allocator round-trip on every frame while the
// caller keeps ownership explicit. Not thread-safe: Streaming owns all access
// under video_mutex_.
class EncodedBufferPool {
public:
    explicit EncodedBufferPool(std::size_t limit = 0) : limit_(limit) {}

    void SetLimit(std::size_t limit) { limit_ = limit; }

    std::vector<std::uint8_t> Take() {
        if (free_.empty()) {
            return {};
        }
        std::vector<std::uint8_t> out = std::move(free_.back());
        free_.pop_back();
        ++reused_;
        return out;
    }

    void Give(std::vector<std::uint8_t>&& buffer) {
        if (buffer.capacity() == 0 ||
            (limit_ != 0 && free_.size() >= limit_)) {
            return;
        }
        buffer.clear();
        free_.push_back(std::move(buffer));
    }

    void Clear() { free_.clear(); }
    std::size_t free_count() const { return free_.size(); }
    std::uint64_t reused() const { return reused_; }

private:
    std::size_t limit_ = 0;
    std::vector<std::vector<std::uint8_t>> free_;
    std::uint64_t reused_ = 0;
};

}  // namespace brp::session
