#pragma once

#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>

// Fixed-cost frame-delivery instrumentation shared by the DX12 presenter,
// the DLSS-G pipeline and the streaming queue. Nothing here allocates or
// locks in the hot path: every measurement is a QPC delta into a fixed
// histogram, and queue-pressure events are captured only when the decoded
// queue reaches the pressure threshold.
namespace brp::diag {

inline long long QpcNow() {
    LARGE_INTEGER counter{};
    ::QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

inline long long QpcFrequency() {
    static const long long frequency = [] {
        LARGE_INTEGER value{};
        ::QueryPerformanceFrequency(&value);
        return value.QuadPart > 0 ? value.QuadPart : 1LL;
    }();
    return frequency;
}

inline double QpcDeltaMs(long long start, long long end) {
    return static_cast<double>(end - start) * 1000.0 /
           static_cast<double>(QpcFrequency());
}

inline double QpcMs(long long counter) {
    return static_cast<double>(counter) * 1000.0 /
           static_cast<double>(QpcFrequency());
}

// Instrumentation can be switched off with BRP_FRAME_DIAG=0 so a session can
// be compared against the same build with the timers disabled. The default is
// on: instrumentation is required for the Phase 1.3 evidence run.
inline bool FrameDiagEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("BRP_FRAME_DIAG");
        return value == nullptr || value[0] == '\0' || std::atoi(value) != 0;
    }();
    return enabled;
}

// Linear histogram, 0..255.75 ms at 0.25 ms resolution. Presenter and queue
// stages are normally in the 0.01..20 ms range; the overflow bucket keeps the
// exact maximum without needing wider bins.
class Histogram {
public:
    static constexpr int kBinCount = 1024;
    static constexpr double kBinMs = 0.25;

    void Add(double value_ms) {
        if (!std::isfinite(value_ms) || value_ms < 0.0) {
            return;
        }
        ++count_;
        sum_ += value_ms;
        max_ = std::max(max_, value_ms);
        const double bin = value_ms / kBinMs;
        if (bin >= static_cast<double>(kBinCount)) {
            ++overflow_;
        } else {
            bins_[static_cast<std::size_t>(bin)]++;
        }
    }

    void Reset() {
        bins_.fill(0);
        count_ = 0;
        sum_ = 0.0;
        max_ = 0.0;
        overflow_ = 0;
    }

    std::uint64_t Count() const { return count_; }
    std::uint64_t Overflow() const { return overflow_; }
    double Sum() const { return sum_; }
    double Mean() const {
        return count_ == 0 ? 0.0 : sum_ / static_cast<double>(count_);
    }
    double Max() const { return max_; }

    double Percentile(double quantile) const {
        if (count_ == 0) {
            return 0.0;
        }
        const double q = std::clamp(quantile, 0.0, 1.0);
        // Nearest-rank on the occupied sample count, matching RollingStats.
        const std::uint64_t target = static_cast<std::uint64_t>(
            std::llround(q * static_cast<double>(count_ - 1)));
        std::uint64_t seen = 0;
        for (int i = 0; i < kBinCount; ++i) {
            seen += bins_[static_cast<std::size_t>(i)];
            if (seen > target) {
                // The bin midpoint is only an estimate. Never report a
                // percentile above the exact maximum: with all samples in the
                // first bin (0.00 ms), the midpoint would otherwise print 0.12
                // while Max() correctly prints 0.00.
                return std::min((static_cast<double>(i) + 0.5) * kBinMs, max_);
            }
        }
        return max_;
    }

private:
    std::array<std::uint64_t, kBinCount> bins_{};
    std::uint64_t count_ = 0;
    std::uint64_t overflow_ = 0;
    double sum_ = 0.0;
    double max_ = 0.0;
};

// DX12 presenter stages. CPU submission and fence-wait time are deliberately
// separate: the fence wait is the only number that says the CPU was blocked
// on GPU completion.
struct PresenterDiag {
    Histogram begin_total;
    Histogram wait_gpu;
    Histogram fence_wait;
    Histogram allocator_reset;
    Histogram list_reset;
    Histogram list_close;
    Histogram record;
    Histogram acquire;
    Histogram execute;
    Histogram signal;
    Histogram present;
    Histogram present_interval;
    Histogram submit_interval;
    Histogram waitable;
    Histogram capture_wait;

    std::uint64_t frame_calls = 0;
    std::uint64_t wait_calls = 0;
    std::uint64_t wait_blocked = 0;
    std::uint64_t wait_timeouts = 0;
    std::uint64_t present_calls = 0;
    std::uint64_t present_ok = 0;
    std::uint64_t present_fail = 0;
    std::uint64_t present_tearing = 0;
    std::uint64_t present_vsync = 0;
    std::uint64_t device_lost = 0;
    std::uint64_t resize_calls = 0;
    std::uint64_t resize_fail = 0;
    std::uint64_t waitable_calls = 0;
    std::uint64_t waitable_timeouts = 0;

    double last_begin_ms = 0.0;
    double last_wait_gpu_ms = 0.0;
    double last_fence_wait_ms = 0.0;
    double last_allocator_reset_ms = 0.0;
    double last_list_reset_ms = 0.0;
    double last_list_close_ms = 0.0;
    double last_record_ms = 0.0;
    double last_acquire_ms = 0.0;
    double last_execute_ms = 0.0;
    double last_signal_ms = 0.0;
    double last_present_ms = 0.0;
    double last_present_interval_ms = 0.0;
    double last_submit_interval_ms = 0.0;
    double last_waitable_ms = 0.0;
    long last_present_hr = 0;
    long long last_wait_qpc = 0;
    long long last_present_qpc = 0;
    long long last_submit_qpc = 0;
    long long record_start_qpc = 0;
    int last_backbuffer_index = -1;
    int last_present_flags = 0;
    bool last_waited = false;

    void Reset() { *this = PresenterDiag{}; }
};

// DLSS-G stages. The process total includes the entry wait, upload/evaluate
// submission and the fence wait; each is also recorded separately so a slow
// frame can be attributed to the runtime, the upload or the wait.
struct DlssFgDiag {
    Histogram process_total;
    Histogram entry_wait;
    Histogram fence_wait;
    Histogram submit;
    Histogram evaluate;
    Histogram ofa;
    std::uint64_t process_calls = 0;
    std::uint64_t process_fail = 0;
    std::uint64_t fence_calls = 0;
    std::uint64_t fence_waited = 0;
    std::uint64_t fence_timeouts = 0;
    std::uint64_t generated_frames = 0;
    double last_process_ms = 0.0;
    double last_entry_wait_ms = 0.0;
    double last_fence_wait_ms = 0.0;
    double last_submit_ms = 0.0;
    double last_evaluate_ms = 0.0;
    double last_ofa_ms = 0.0;

    void Reset() { *this = DlssFgDiag{}; }
};

}  // namespace brp::diag
