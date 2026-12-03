// Bounded frame-telemetry primitives: ring capacity/overflow, no-allocation
// push/pop, QPC semantics, explicit unavailable values, provenance mapping and
// aggregate disposition snapshots. No decoder, GPU, or session is required.

#include "diagnostics/frame_telemetry.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <new>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

int g_failures = 0;
std::atomic<std::size_t> g_allocations{0};

void* CountedAlloc(std::size_t size) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    void* p = std::malloc(size ? size : 1);
    if (!p) {
        throw std::bad_alloc();
    }
    return p;
}

void Expect(bool ok, const char* what) {
    std::cout << (ok ? "  ok   " : "  FAIL ") << what << "\n";
    if (!ok) {
        ++g_failures;
    }
}

void TestRingCapacityAndOverflow() {
    std::cout << "Trace ring\n";
    brp::diag::TraceRing ring;
    constexpr std::size_t kExtra = 44;
    std::size_t accepted = 0;
    for (std::size_t i = 0; i < brp::diag::TraceRing::kCapacity + kExtra; ++i) {
        brp::diag::FrameTrace trace;
        trace.source_id = i;
        if (ring.Push(trace)) {
            ++accepted;
        }
    }
    Expect(accepted == brp::diag::TraceRing::kCapacity,
           "ring accepts exactly its fixed capacity");
    Expect(ring.Size() == brp::diag::TraceRing::kCapacity,
           "ring stays at capacity after overflow");
    Expect(ring.Dropped() == kExtra, "ring counts every overflowed event");

    brp::diag::FrameTrace out;
    bool fifo = true;
    for (std::size_t i = 0; i < brp::diag::TraceRing::kCapacity; ++i) {
        if (!ring.TryPop(out) || out.source_id != i) {
            fifo = false;
            break;
        }
    }
    Expect(fifo, "ring preserves FIFO order while full");
    Expect(!ring.TryPop(out), "empty ring reports no event");

    ring.Push(brp::diag::FrameTrace{});
    ring.Reset();
    Expect(ring.Size() == 0 && ring.Dropped() == 0,
           "reset clears entries and overflow");
}

void TestRingNoAllocation() {
    std::cout << "Trace ring allocation\n";
    brp::diag::TraceRing ring;
    brp::diag::FrameTrace trace;
    trace.source_id = 7;
    const std::size_t before = g_allocations.load(std::memory_order_relaxed);
    for (int i = 0; i < 2000; ++i) {
        ring.Push(trace);
        brp::diag::FrameTrace out;
        ring.TryPop(out);
    }
    const std::size_t after = g_allocations.load(std::memory_order_relaxed);
    Expect(after == before, "bounded push/pop performs no heap allocation");
    static_assert(std::is_trivially_copyable<brp::diag::FrameTrace>::value,
                  "trace records must stay plain copyable values");
}

void TestUnavailableValues() {
    std::cout << "Unavailable values\n";
    Expect(brp::diag::kTransportSeqUnavailable == 0xFFFFFFFFu,
           "transport sequence sentinel is explicit");
    Expect(brp::diag::kTelemetryUnavailable == -1,
           "telemetry sentinel is negative");
    brp::diag::FrameTrace trace;
    Expect(trace.transport_seq == brp::diag::kTransportSeqUnavailable,
           "trace starts with transport sequence unavailable");
    Expect(trace.sample_zero == brp::diag::kTelemetryUnavailable &&
               trace.sample_changed == brp::diag::kTelemetryUnavailable,
           "trace starts with sample evidence unavailable");
    Expect((trace.flags & brp::diag::kTelemetryTransportSeqUnavailable) != 0 &&
               (trace.flags & brp::diag::kTelemetrySampleUnavailable) != 0 &&
               (trace.flags &
                brp::diag::kTelemetryClassifierEvidenceUnavailable) != 0,
           "unavailable flags are set by default");
    Expect(!brp::diag::ClassifierEvidenceAvailable(-1, 0),
           "missing zero evidence is unavailable");
    Expect(!brp::diag::ClassifierEvidenceAvailable(0, -1),
           "missing changed evidence is unavailable");
    Expect(brp::diag::ClassifierEvidenceAvailable(0, 0),
           "two compared samples provide evidence");
}

void TestProvenanceMapping() {
    std::cout << "Sample provenance\n";
    Expect(brp::diag::SampleSourceForClassifier(1) ==
               brp::diag::FrameSampleSource::CpuRgba,
           "classifier source 1 is CPU RGBA");
    Expect(brp::diag::SampleSourceForClassifier(2) ==
               brp::diag::FrameSampleSource::GpuRgbaFallback,
           "classifier source 2 is GPU RGBA fallback");
    Expect(brp::diag::SampleSourceForClassifier(3) ==
               brp::diag::FrameSampleSource::GpuNv12Luma,
           "classifier source 3 is GPU NV12 luma");
    Expect(brp::diag::SampleSourceForClassifier(0) ==
               brp::diag::FrameSampleSource::Unavailable,
           "unknown classifier source stays unavailable");
    Expect(brp::diag::DuplicateClassFor(true, false) ==
               brp::diag::DuplicateClass::Duplicate,
           "exact duplicate maps to duplicate");
    Expect(brp::diag::DuplicateClassFor(false, true) ==
               brp::diag::DuplicateClass::NearDuplicate,
           "similar frame maps to near-duplicate");
    Expect(brp::diag::DuplicateClassFor(false, false) ==
               brp::diag::DuplicateClass::Unique,
           "distinct frame maps to unique");
}

void TestQpc() {
    std::cout << "QPC\n";
    Expect(brp::diag::QpcFrequency() > 0, "QPC frequency is available");
    const std::uint64_t first = brp::diag::QpcNow();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const std::uint64_t second = brp::diag::QpcNow();
    Expect(second >= first, "QPC does not run backwards");
    const double delta_us = brp::diag::QpcDeltaUs(first, second);
    Expect(delta_us >= 500.0 && delta_us < 1000000.0,
           "QPC delta is in microseconds");
}

void TestConfigDefaults() {
    std::cout << "Telemetry config\n";
    brp::diag::TelemetryConfig defaults;
    Expect(!defaults.trace_enabled && !defaults.verbose,
           "tracing is disabled by default");

    _putenv_s("BRP_FRAME_TRACE", "");
    _putenv_s("BRP_FRAME_TRACE_VERBOSE", "");
    auto off = brp::diag::TelemetryConfigFromEnvironment();
    Expect(!off.trace_enabled && !off.verbose,
           "empty environment keeps tracing off");

    _putenv_s("BRP_FRAME_TRACE", "1");
    auto on = brp::diag::TelemetryConfigFromEnvironment();
    Expect(on.trace_enabled && !on.verbose,
           "opt-in enables bounded tracing without verbose output");

    _putenv_s("BRP_FRAME_TRACE_VERBOSE", "1");
    auto verbose = brp::diag::TelemetryConfigFromEnvironment();
    Expect(verbose.trace_enabled && verbose.verbose,
           "verbose diagnostics require the opt-in flag");

    _putenv_s("BRP_FRAME_TRACE", "");
    _putenv_s("BRP_FRAME_TRACE_VERBOSE", "");
}

void TestDispositionSnapshot() {
    std::cout << "Disposition aggregates\n";
    brp::diag::SourceDispositionCounters counters;
    counters.queued.store(10);
    counters.submitted.store(6);
    counters.duplicate_trimmed.store(1);
    counters.near_duplicate_trimmed.store(1);
    counters.fresh_unique_dropped.store(1);
    counters.stale_unique_dropped.store(1);
    counters.discarded.store(2);
    counters.teardown_encoded.store(3);
    counters.teardown_decoded_unique.store(1);
    counters.teardown_decoded_duplicate.store(1);
    counters.teardown_decoded_near.store(0);

    const auto snapshot = brp::diag::SnapshotDispositions(counters, 42);
    Expect(snapshot.session_id == 42, "snapshot carries the session epoch");
    Expect(snapshot.queued == 10 && snapshot.submitted == 6,
           "queued and submitted aggregates are preserved");
    Expect(snapshot.duplicate_trimmed == 1 &&
               snapshot.near_duplicate_trimmed == 1,
           "exact and near trims stay distinct");
    Expect(snapshot.fresh_unique_dropped == 1 &&
               snapshot.stale_unique_dropped == 1,
           "fresh and stale drops stay distinct");
    Expect(snapshot.discarded == 2 && snapshot.teardown_encoded == 3,
           "discard and teardown aggregates are preserved");
    Expect(snapshot.teardown_decoded_unique == 1 &&
               snapshot.teardown_decoded_duplicate == 1,
           "teardown decoded breakdown is preserved");

    counters.Reset();
    const auto cleared = brp::diag::SnapshotDispositions(counters, 43);
    Expect(cleared.queued == 0 && cleared.submitted == 0 &&
               cleared.discarded == 0 && cleared.teardown_encoded == 0,
           "reset clears every aggregate");
}

void TestRingDrainAndOverflow() {
    std::cout << "Trace ring drain\n";
    brp::diag::TraceRing ring;
    constexpr std::size_t kExtra = 44;
    for (std::uint64_t i = 0; i < brp::diag::TraceRing::kCapacity + kExtra;
         ++i) {
        brp::diag::FrameTrace trace;
        trace.source_id = i;
        ring.Push(trace);
    }
    Expect(ring.Size() == brp::diag::TraceRing::kCapacity,
           "full ring exposes its bounded size");
    Expect(ring.Dropped() == kExtra, "overflow count is exposed");
    brp::diag::FrameTrace out[brp::diag::TraceRing::kCapacity];
    const std::size_t drained =
        ring.Drain(out, brp::diag::TraceRing::kCapacity);
    Expect(drained == brp::diag::TraceRing::kCapacity,
           "bounded drain removes exactly the buffered records");
    Expect(out[0].source_id == 0 &&
               out[brp::diag::TraceRing::kCapacity - 1].source_id ==
                   brp::diag::TraceRing::kCapacity - 1,
           "drain preserves FIFO order");
    brp::diag::FrameTrace fresh;
    fresh.source_id = 300;
    Expect(ring.Push(fresh), "new event is accepted after a drain");
    Expect(ring.Drain(out, 1) == 1 && out[0].source_id == 300,
           "new events remain observable beyond the first ring capacity");

    brp::diag::TraceRing batch_ring;
    std::uint64_t expected = 0;
    std::uint64_t observed = 0;
    bool ordered = true;
    for (int batch = 0; batch < 6; ++batch) {
        for (int i = 0; i < 200; ++i) {
            brp::diag::FrameTrace trace;
            trace.source_id = expected++;
            batch_ring.Push(trace);
        }
        std::size_t count = 0;
        while ((count = batch_ring.Drain(out, 200)) > 0) {
            for (std::size_t i = 0; i < count; ++i) {
                if (out[i].source_id != observed) {
                    ordered = false;
                }
                ++observed;
            }
        }
    }
    Expect(ordered && observed == expected,
           "periodic draining keeps every new event observable and ordered");
}

void TestRingSpscStress() {
    std::cout << "Trace ring SPSC stress\n";
    brp::diag::TraceRing ring;
    constexpr std::uint64_t kTotal = 200000;
    std::atomic<std::uint64_t> accepted{0};
    std::atomic<std::uint64_t> consumed{0};
    std::atomic<bool> done{false};
    std::atomic<bool> bad{false};

    std::thread producer([&]() {
        for (std::uint64_t i = 0; i < kTotal; ++i) {
            brp::diag::FrameTrace trace;
            trace.session_id = i;
            trace.source_id = i;
            trace.qpc = i * 3;
            trace.queue_depth = static_cast<std::uint32_t>(i);
            if (ring.Push(trace)) {
                accepted.fetch_add(1, std::memory_order_relaxed);
            }
        }
        done.store(true, std::memory_order_release);
    });
    std::thread consumer([&]() {
        std::uint64_t count = 0;
        std::uint64_t last = 0;
        bool have_last = false;
        auto check = [&](const brp::diag::FrameTrace& trace) {
            if (trace.session_id != trace.source_id ||
                trace.qpc != trace.source_id * 3 ||
                trace.queue_depth !=
                    static_cast<std::uint32_t>(trace.source_id)) {
                bad.store(true, std::memory_order_relaxed);
            }
            if (have_last && trace.source_id <= last) {
                bad.store(true, std::memory_order_relaxed);
            }
            last = trace.source_id;
            have_last = true;
            ++count;
            consumed.store(count, std::memory_order_relaxed);
        };
        brp::diag::FrameTrace trace;
        for (;;) {
            if (ring.TryPop(trace)) {
                check(trace);
            } else if (done.load(std::memory_order_acquire) &&
                       ring.Size() == 0) {
                break;
            } else {
                std::this_thread::yield();
            }
        }
        while (ring.TryPop(trace)) {
            check(trace);
        }
    });
    producer.join();
    consumer.join();

    Expect(!bad.load(), "SPSC records are never torn or reordered");
    Expect(consumed.load() == accepted.load(),
           "the consumer drains every accepted record");
    Expect(accepted.load() + ring.Dropped() == kTotal,
           "accepted plus overflow accounts for every produced record");
}

void TestRingResetRace() {
    std::cout << "Trace ring reset race\n";
    brp::diag::TraceRing ring;
    constexpr std::uint64_t kTotal = 50000;
    std::atomic<bool> done{false};
    std::atomic<bool> bad{false};

    std::thread producer([&]() {
        for (std::uint64_t i = 0; i < kTotal; ++i) {
            brp::diag::FrameTrace trace;
            trace.session_id = i;
            trace.source_id = i;
            trace.qpc = i * 2;
            trace.queue_depth = static_cast<std::uint32_t>(i ^ 0x5a5a);
            ring.Push(trace);
            if ((i & 1023) == 0) {
                std::this_thread::yield();
            }
        }
        done.store(true, std::memory_order_release);
    });
    std::thread consumer([&]() {
        brp::diag::FrameTrace trace;
        for (;;) {
            if (ring.TryPop(trace)) {
                if (trace.session_id != trace.source_id ||
                    trace.qpc != trace.source_id * 2 ||
                    trace.queue_depth !=
                        static_cast<std::uint32_t>(trace.source_id ^ 0x5a5a)) {
                    bad.store(true, std::memory_order_relaxed);
                }
            } else if (done.load(std::memory_order_acquire) &&
                       ring.Size() == 0) {
                break;
            } else {
                std::this_thread::yield();
            }
        }
        while (ring.TryPop(trace)) {
            if (trace.session_id != trace.source_id ||
                trace.qpc != trace.source_id * 2 ||
                trace.queue_depth !=
                    static_cast<std::uint32_t>(trace.source_id ^ 0x5a5a)) {
                bad.store(true, std::memory_order_relaxed);
            }
        }
    });
    auto reset_worker = [&]() {
        while (!done.load(std::memory_order_acquire)) {
            ring.Reset();
            std::this_thread::yield();
        }
    };
    std::thread reset_one(reset_worker);
    std::thread reset_two(reset_worker);

    producer.join();
    reset_one.join();
    reset_two.join();
    consumer.join();
    brp::diag::FrameTrace trace;
    while (ring.TryPop(trace)) {
        if (trace.session_id != trace.source_id ||
            trace.qpc != trace.source_id * 2 ||
            trace.queue_depth !=
                static_cast<std::uint32_t>(trace.source_id ^ 0x5a5a)) {
            bad.store(true, std::memory_order_relaxed);
        }
    }
    Expect(!bad.load(), "reset never tears or reorders active records");
}

void TestRingConcurrentConsumers() {
    std::cout << "Trace ring concurrent consumers\n";
    brp::diag::TraceRing ring;
    constexpr std::uint64_t kTotal = 100000;
    std::atomic<std::uint64_t> accepted{0};
    std::atomic<bool> done{false};
    std::atomic<bool> bad{false};
    std::vector<std::uint64_t> ids_one;
    std::vector<std::uint64_t> ids_two;
    ids_one.reserve(kTotal / 2);
    ids_two.reserve(kTotal / 2);

    std::thread producer([&]() {
        for (std::uint64_t i = 0; i < kTotal; ++i) {
            brp::diag::FrameTrace trace;
            trace.session_id = i;
            trace.source_id = i;
            trace.qpc = i * 5;
            trace.queue_depth = static_cast<std::uint32_t>(i);
            if (ring.Push(trace)) {
                accepted.fetch_add(1, std::memory_order_relaxed);
            }
        }
        done.store(true, std::memory_order_release);
    });
    auto consume = [&](std::vector<std::uint64_t>& ids) {
        brp::diag::FrameTrace batch[16];
        for (;;) {
            const std::size_t count = ring.Drain(batch, 16);
            for (std::size_t i = 0; i < count; ++i) {
                if (batch[i].session_id != batch[i].source_id ||
                    batch[i].qpc != batch[i].source_id * 5 ||
                    batch[i].queue_depth !=
                        static_cast<std::uint32_t>(batch[i].source_id)) {
                    bad.store(true, std::memory_order_relaxed);
                }
                ids.push_back(batch[i].source_id);
            }
            if (count == 0 && done.load(std::memory_order_acquire) &&
                ring.Size() == 0) {
                break;
            }
            if (count == 0) {
                std::this_thread::yield();
            }
        }
    };
    std::thread consumer_one([&]() { consume(ids_one); });
    std::thread consumer_two([&]() { consume(ids_two); });

    producer.join();
    consumer_one.join();
    consumer_two.join();

    std::vector<bool> seen(static_cast<std::size_t>(kTotal), false);
    std::size_t delivered = 0;
    for (std::uint64_t id : ids_one) {
        if (id >= kTotal || seen[static_cast<std::size_t>(id)]) {
            bad.store(true, std::memory_order_relaxed);
        } else {
            seen[static_cast<std::size_t>(id)] = true;
            ++delivered;
        }
    }
    for (std::uint64_t id : ids_two) {
        if (id >= kTotal || seen[static_cast<std::size_t>(id)]) {
            bad.store(true, std::memory_order_relaxed);
        } else {
            seen[static_cast<std::size_t>(id)] = true;
            ++delivered;
        }
    }
    Expect(!bad.load(),
           "concurrent drains never duplicate or tear a record");
    Expect(delivered == accepted.load(),
           "concurrent drains deliver every accepted record exactly once");
}

void TestOverhead() {
    std::cout << "Telemetry overhead\n";
    constexpr int kIterations = 1000000;
    brp::diag::TraceRing ring;
    brp::diag::FrameTrace trace;
    brp::diag::FrameTrace out;
    // Warm the ring and the timer path before timing.
    ring.Push(trace);
    ring.TryPop(out);
    const std::uint64_t push_start = brp::diag::QpcNow();
    for (int i = 0; i < kIterations; ++i) {
        trace.source_id = static_cast<std::uint64_t>(i);
        ring.Push(trace);
        ring.TryPop(out);
    }
    const std::uint64_t push_end = brp::diag::QpcNow();
    const double push_ns =
        brp::diag::QpcDeltaUs(push_start, push_end) * 1000.0 / kIterations;

    brp::diag::SourceDispositionCounters counters;
    const std::uint64_t aggregate_start = brp::diag::QpcNow();
    for (int i = 0; i < kIterations; ++i) {
        counters.queued.fetch_add(1, std::memory_order_relaxed);
        counters.submitted.fetch_add(1, std::memory_order_relaxed);
        counters.duplicate_trimmed.fetch_add(1, std::memory_order_relaxed);
    }
    const std::uint64_t aggregate_end = brp::diag::QpcNow();
    const double aggregate_ns =
        brp::diag::QpcDeltaUs(aggregate_start, aggregate_end) * 1000.0 /
        kIterations;

    const std::uint64_t gate_start = brp::diag::QpcNow();
    int enabled = 0;
    for (int i = 0; i < kIterations; ++i) {
        if (brp::diag::TraceEnabled()) {
            ++enabled;
        }
    }
    const std::uint64_t gate_end = brp::diag::QpcNow();
    const double gate_ns =
        brp::diag::QpcDeltaUs(gate_start, gate_end) * 1000.0 / kIterations;

    const std::uint64_t qpc_start = brp::diag::QpcNow();
    std::uint64_t qpc_sum = 0;
    for (int i = 0; i < kIterations; ++i) {
        qpc_sum += brp::diag::QpcNow();
    }
    const std::uint64_t qpc_end = brp::diag::QpcNow();
    const double qpc_ns =
        brp::diag::QpcDeltaUs(qpc_start, qpc_end) * 1000.0 / kIterations;
    (void)qpc_sum;

    std::cout << "       QPC read: " << qpc_ns << " ns/call\n";
    std::cout << "       trace-on push+pop: " << push_ns << " ns/event\n";
    std::cout << "       aggregate counters: " << aggregate_ns
              << " ns/frame (3 atomics)\n";
    std::cout << "       trace-off gate: " << gate_ns << " ns/frame\n";
    Expect(enabled == 0, "the gate benchmark runs with tracing disabled");
}

}  // namespace

void* operator new(std::size_t size) { return CountedAlloc(size); }
void* operator new[](std::size_t size) { return CountedAlloc(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

int main() {
    std::cout << "Veyla frame telemetry tests\n";
    TestRingCapacityAndOverflow();
    TestRingNoAllocation();
    TestUnavailableValues();
    TestProvenanceMapping();
    TestQpc();
    TestConfigDefaults();
    TestDispositionSnapshot();
    TestRingDrainAndOverflow();
    TestRingSpscStress();
    TestRingResetRace();
    TestRingConcurrentConsumers();
    TestOverhead();
    std::cout << (g_failures == 0 ? std::string("ALL PASS")
                                  : "FAILURES: " + std::to_string(g_failures))
              << "\n";
    return g_failures == 0 ? 0 : 1;
}
