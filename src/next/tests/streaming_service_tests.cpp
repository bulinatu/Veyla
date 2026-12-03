// Fresh-profile lifecycle regression tests for StreamingService.
// No PS5, network, or GPU is required.

#include "streaming/streaming_service.h"

#include "app/app_host.h"
#include "session/streaming.h"
#include "config/settings.h"
#include "session/profile.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace brp::session {
struct StreamingTestPeer {
    static void AddFrame(Streaming& streaming, bool duplicate) {
        AddFrame(streaming, duplicate, false, 0, 0, 1.0);
    }

    static void AddFrame(Streaming& streaming, bool duplicate,
                         bool near_duplicate,
                         std::uint64_t id = 0,
                         std::uint64_t session_id = 0,
                         double decoded_ms = 1.0) {
        std::lock_guard<std::mutex> lock(streaming.frame_mutex_);
        media::DecodedFrame frame;
        frame.width = 1920;
        frame.height = 1080;
        frame.duplicate = duplicate;
        frame.near_duplicate = near_duplicate && !duplicate;
        frame.id = id;
        frame.session_id = session_id;
        frame.decoded_ms = decoded_ms;
        frame.sample_source = brp::diag::FrameSampleSource::GpuNv12Luma;
        frame.duplicate_class = brp::diag::DuplicateClassFor(
            frame.duplicate, frame.near_duplicate);
        frame.telemetry_flags = brp::diag::kTelemetryTransportSeqUnavailable;
        streaming.frames_.push_back(std::move(frame));
    }

    // Mirrors the decode queue's disposition accounting without requiring a
    // decoder: the frame enters the queue as a queued source frame.
    static void QueueFrame(Streaming& streaming, bool duplicate,
                           bool near_duplicate, std::uint64_t id,
                           std::uint64_t session_id, double decoded_ms = 1.0) {
        AddFrame(streaming, duplicate, near_duplicate, id, session_id,
                 decoded_ms);
        streaming.dispositions_.queued.fetch_add(1,
                                                 std::memory_order_relaxed);
    }

    static void BeginSession(Streaming& streaming) {
        streaming.BeginSessionTelemetry();
    }

    static std::uint64_t SessionId(Streaming& streaming) {
        return streaming.session_epoch_.load();
    }

    static std::uint64_t NextSourceId(Streaming& streaming) {
        return streaming.NextSourceId();
    }

    static void SetLive(Streaming& streaming, bool live) {
        streaming.session_live_.store(live);
    }

    static void SetIdrSink(Streaming& streaming, std::function<void()> sink) {
        streaming.idr_sink_ = std::move(sink);
    }

    static bool RequestIdr(Streaming& streaming, std::uint64_t now_ms,
                           brp::diag::FrameReason reason) {
        return streaming.RequestIdr(now_ms, reason);
    }

    static void ServiceIdr(Streaming& streaming, std::uint64_t now_ms) {
        streaming.ServiceIdr(now_ms);
    }

    static std::uint32_t IdrInterval(Streaming& streaming) {
        return streaming.idr_interval_ms_;
    }

    static std::uint64_t LastIdrRequest(Streaming& streaming) {
        return streaming.last_idr_request_ms_;
    }

    static void SetDecodedOutput(Streaming& streaming, std::uint64_t ms) {
        streaming.last_decoded_output_ms_ = ms;
    }

    static void SetIdrPending(Streaming& streaming,
                              brp::diag::FrameReason reason) {
        streaming.QueueIdrRequest(reason);
    }

    static void QueueIdrRequest(Streaming& streaming,
                                brp::diag::FrameReason reason) {
        streaming.QueueIdrRequest(reason);
    }

    static int PendingIdrReason(Streaming& streaming) {
        return streaming.idr_pending_reason_.load();
    }

    static bool IdrPending(Streaming& streaming) {
        return streaming.idr_pending_.load();
    }

    static void ResetIdrState(Streaming& streaming) {
        streaming.ResetIdrState();
    }

    static bool IdrServicing(Streaming& streaming) {
        std::lock_guard<std::mutex> lock(streaming.idr_mutex_);
        return streaming.idr_servicing_;
    }

    static std::size_t DrainTelemetry(Streaming& streaming,
                                      brp::diag::TelemetryRingId ring,
                                      brp::diag::FrameTrace* out,
                                      std::size_t max) {
        return streaming.DrainTelemetry(ring, out, max);
    }

    static brp::diag::TelemetryRingStats TelemetryStats(
        Streaming& streaming, brp::diag::TelemetryRingId ring) {
        return streaming.TelemetryStats(ring);
    }

    static void FlushVerbose(Streaming& streaming) {
        streaming.FlushVerboseTelemetry();
    }

    static bool VerbosePending(Streaming& streaming) {
        return streaming.verbose_pending_.load();
    }

    static void SetFrontFrameQpc(Streaming& streaming,
                                 std::uint64_t decode_start,
                                 std::uint64_t receive_end,
                                 std::uint64_t decode_end,
                                 std::uint64_t enqueued) {
        std::lock_guard<std::mutex> lock(streaming.frame_mutex_);
        if (!streaming.frames_.empty()) {
            streaming.frames_.front().qpc_decode_start = decode_start;
            streaming.frames_.front().qpc_receive_end = receive_end;
            streaming.frames_.front().qpc_decode_end = decode_end;
            streaming.frames_.front().qpc_enqueued = enqueued;
        }
    }

    static bool PopDecodeTrace(Streaming& streaming,
                               brp::diag::FrameTrace& out) {
        return streaming.decode_trace_.TryPop(out);
    }

    static void TraceQueued(Streaming& streaming,
                            const media::DecodedFrame& frame,
                            std::uint32_t depth) {
        streaming.TraceFrame(streaming.decode_trace_, frame,
                             brp::diag::FrameStage::Queue,
                             brp::diag::FrameDisposition::Queued,
                             brp::diag::FrameReason::None, depth);
    }

    static void SetBufferTarget(Streaming& streaming, int target) {
        streaming.buffer_target_.store(target);
    }

    static void SetMeasuredFps(Streaming& streaming, int fps) {
        streaming.measured_content_fps_.store(fps);
    }

    static void SetOrderedEmergency(Streaming& streaming, int emergency) {
        streaming.ordered_emergency_ = emergency;
    }

    static void SetStartedNow(Streaming& streaming) {
        streaming.started_ = std::chrono::steady_clock::now();
    }

    static std::unique_lock<std::mutex> LockFrames(Streaming& streaming) {
        return std::unique_lock<std::mutex>(streaming.frame_mutex_);
    }

    static void NoteLoss(Streaming& streaming) { streaming.NoteLoss(); }

    static double LastDrop(Streaming& streaming) {
        std::lock_guard<std::mutex> lock(streaming.frame_mutex_);
        return streaming.last_drop_;
    }

    static double LastRecovery(Streaming& streaming) {
        std::lock_guard<std::mutex> lock(streaming.frame_mutex_);
        return streaming.last_recovery_;
    }

    static void PushEncodedUnits(Streaming& streaming, std::size_t count) {
        std::lock_guard<std::mutex> lock(streaming.video_mutex_);
        for (std::size_t i = 0; i < count; ++i) {
            streaming.video_queue_.emplace_back();
        }
    }

    static bool PopTakeTrace(Streaming& streaming,
                             brp::diag::FrameTrace& out) {
        return streaming.take_trace_.TryPop(out);
    }

    static std::size_t TakeTraceSize(Streaming& streaming) {
        return streaming.take_trace_.Size();
    }

    static std::uint64_t PressureSeq(Streaming& streaming) {
        return streaming.queue_pressure_seq_.load();
    }

    static void TraceOne(Streaming& streaming,
                         const media::DecodedFrame& frame) {
        streaming.TraceFrame(streaming.take_trace_, frame,
                             brp::diag::FrameStage::Take,
                             brp::diag::FrameDisposition::Queued,
                             brp::diag::FrameReason::None, 1, 1);
    }

    static void SetCounters(Streaming& streaming, std::uint64_t received,
                            std::uint64_t submitted, std::uint64_t duplicates,
                            std::uint64_t unique_drops) {
        streaming.unique_received_total_.store(received);
        streaming.unique_submitted_total_.store(submitted);
        streaming.duplicate_drops_total_.store(static_cast<int>(duplicates));
        streaming.unique_drop_total_.store(unique_drops);
    }

    static void SetFailure(Streaming& streaming, const std::string& message) {
        std::lock_guard<std::mutex> lock(streaming.mutex_);
        streaming.state_.store(StreamState::Failed);
        streaming.message_ = message;
    }

    static void SetState(Streaming& streaming, StreamState state) {
        streaming.state_.store(state);
    }

    static StreamState State(Streaming& streaming) {
        return streaming.state_.load();
    }

    static bool TryEnterStreaming(Streaming& streaming) {
        return streaming.TryEnterStreaming();
    }

    static void SetFrameCount(Streaming& streaming, int frames) {
        streaming.frame_count_.store(frames);
    }

    static void SetVideoPacketAgeMs(Streaming& streaming, std::uint64_t age_ms) {
        const std::uint64_t now = ::GetTickCount64();
        streaming.last_video_packet_ms_.store(now > age_ms ? now - age_ms : 0);
    }

    static void SetVideoPacketNow(Streaming& streaming) {
        streaming.last_video_packet_ms_.store(::GetTickCount64());
    }

    static void ResetIdrForTest(Streaming& streaming) {
        streaming.ResetIdrState();
        streaming.last_idr_request_ms_ = 0;
        streaming.idr_interval_ms_ = 500;
        streaming.last_decoded_output_ms_ = 0;
    }

    static std::uint64_t CallbackGeneration(Streaming& streaming) {
        return streaming.callback_generation_.load();
    }

    static void SetVideoRun(Streaming& streaming, bool run) {
        streaming.video_run_ = run;
    }

    static std::size_t VideoQueueDepth(Streaming& streaming) {
        std::lock_guard<std::mutex> lock(streaming.video_mutex_);
        return streaming.video_queue_.size();
    }

    static bool DeliverVideo(Streaming& streaming, std::uint64_t generation,
                             std::uint8_t* data, std::size_t size) {
        Streaming::CallbackContext context{&streaming, generation};
        return Streaming::VideoCallback(data, size, 0, false, &context);
    }

    static void DeliverQuit(Streaming& streaming, std::uint64_t generation) {
        Streaming::CallbackContext context{&streaming, generation};
        ChiakiEvent event{};
        event.type = CHIAKI_EVENT_QUIT;
        Streaming::EventCallback(&event, &context);
    }
};
}  // namespace brp::session

namespace brp::next {

class FakePairing final : public session::IPairing {
public:
    bool Start(const session::Profile& profile, uint32_t) override {
        started_profile_ = profile;
        state_ = session::PairState::Running;
        message_ = "Pairing...";
        credentials_ready_ = false;
        return start_ok_;
    }

    void Poll() override {}

    session::PairState state() const override { return state_; }
    std::string message() const override { return message_; }

    bool TakeCredentials(session::Credentials& out) override {
        if (!credentials_ready_) {
            return false;
        }
        out = credentials_;
        credentials_ready_ = false;
        return true;
    }

    void Cancel() override {
        state_ = session::PairState::Failed;
        message_ = "Registration cancelled";
        credentials_ready_ = false;
    }

    void CompleteSuccess(const session::Credentials& credentials) {
        credentials_ = credentials;
        credentials_ready_ = true;
        state_ = session::PairState::Success;
        message_ = "Paired successfully";
    }

    void CompleteFailure() {
        state_ = session::PairState::Failed;
        message_ = "Registration failed";
        credentials_ready_ = false;
    }

    const session::Profile& started_profile() const { return started_profile_; }
    void set_start_ok(bool ok) { start_ok_ = ok; }

private:
    session::PairState state_ = session::PairState::Idle;
    std::string message_;
    session::Credentials credentials_;
    session::Profile started_profile_;
    bool credentials_ready_ = false;
    bool start_ok_ = true;
};

// The production class intentionally keeps its transaction methods private.
// This peer exercises those paths without exposing them on the public API.
struct StreamingServiceTestPeer {
    static FakePairing* InstallFakePairing(StreamingService& service) {
        auto fake = std::make_unique<FakePairing>();
        FakePairing* raw = fake.get();
        std::lock_guard<std::mutex> lock(service.mutex_);
        service.pairing_ = std::move(fake);
        return raw;
    }

    static void SetPsnComplete(
        StreamingService& service,
        std::function<bool(const std::string&, session::PsnAccount&, std::string&)> fn) {
        service.psn_complete_ = std::move(fn);
    }

    static void SetHostProbe(
        StreamingService& service,
        std::function<bool(const std::string&, int)> fn) {
        service.host_probe_ = std::move(fn);
    }

    static void SetStartSession(
        StreamingService& service,
        std::function<bool(const session::Profile&, int, int, int, std::string&)> fn) {
        service.start_session_ = std::move(fn);
    }

    static void SetSessionCounters(StreamingService& service, long long q3_events,
                                   long long q3_fresh, long long q3_stale,
                                   long long q3_dup, int q3_peak) {
        std::lock_guard<std::mutex> lock(service.mutex_);
        service.session_q3_events_ = q3_events;
        service.session_q3_fresh_ = q3_fresh;
        service.session_q3_stale_ = q3_stale;
        service.session_q3_duplicate_ = q3_dup;
        service.session_q3_peak_ = q3_peak;
    }

    static void SetSessionFailure(StreamingService& service,
                                  const std::string& message) {
        std::lock_guard<std::mutex> lock(service.mutex_);
        brp::session::StreamingTestPeer::SetFailure(service.streaming_, message);
    }

    static void SetConnecting(StreamingService& service, bool connecting) {
        service.connecting_.store(connecting);
    }

    static void SetNow(
        StreamingService& service,
        std::function<std::chrono::steady_clock::time_point()> now) {
        service.now_fn_ = std::move(now);
    }

    static void SetConnectOperation(StreamingService& service,
                                    std::uint64_t operation) {
        std::lock_guard<std::mutex> lock(service.mutex_);
        service.operation_seq_ = operation;
        service.connect_op_ = operation;
    }

    static brp::session::Streaming& StreamingForTest(StreamingService& service) {
        return service.streaming_;
    }

    static void WaitConnect(StreamingService& service) {
        service.JoinConnect();
    }

    static std::uint64_t ConnectOperation(StreamingService& service) {
        std::lock_guard<std::mutex> lock(service.mutex_);
        return service.connect_op_;
    }

    static void SetMessageForOperation(StreamingService& service,
                                       std::uint64_t operation,
                                       const std::string& text,
                                       const char* kind) {
        std::lock_guard<std::mutex> lock(service.mutex_);
        if (service.connect_op_ == operation) {
            service.SetMessageLocked(text, kind);
        }
    }

    static bool BlocksConsoleChange(session::StreamState state, bool connecting) {
        return StreamingService::SessionBlocksConsoleChange(state, connecting);
    }

    static std::string PairingTarget(StreamingService& service) {
        std::lock_guard<std::mutex> lock(service.mutex_);
        return service.pairing_target_id_;
    }
};

}  // namespace brp::next

namespace {

int g_failures = 0;

void Expect(bool condition, const std::string& message) {
    if (condition) {
        std::cout << "  ok   " << message << "\n";
    } else {
        std::cout << "  FAIL " << message << "\n";
        ++g_failures;
    }
}

fs::path TempRoot() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root = fs::temp_directory_path() /
                      ("veyla-streaming-profile-tests-" + std::to_string(stamp));
    fs::create_directories(root);
    return root;
}

brp::next::ConsoleCandidate Candidate(const std::string& address,
                                      const std::string& target_id,
                                      const std::string& name = "PS5 Test") {
    brp::next::ConsoleCandidate candidate;
    candidate.address = address;
    candidate.name = name;
    candidate.target_id = target_id;
    candidate.device_type = "PS5";
    return candidate;
}

brp::session::Credentials Credentials(std::uint8_t seed) {
    brp::session::Credentials credentials;
    credentials.rp_key[0] = seed;
    credentials.rp_key[15] = static_cast<std::uint8_t>(seed + 1);
    credentials.rp_regist_key[0] = static_cast<std::uint8_t>(seed + 2);
    credentials.rp_regist_key[15] = static_cast<std::uint8_t>(seed + 3);
    credentials.rp_key_type = 1;
    credentials.console_pin = 12345678;
    return credentials;
}

bool PairThroughPoll(brp::next::StreamingService& service,
                     const brp::session::Credentials& credentials) {
    auto* pairing =
        brp::next::StreamingServiceTestPeer::InstallFakePairing(service);
    if (!service.Pair(12345678).ok()) {
        return false;
    }
    pairing->CompleteSuccess(credentials);
    service.Poll();
    return service.Profile().credentials.present();
}

struct Paths {
    fs::path next;
    fs::path legacy;
};

Paths PathsFor(const fs::path& root, const std::string& name) {
    const fs::path dir = root / name;
    fs::create_directories(dir);
    return {dir / "session.json", dir / "legacy-session.json"};
}

void TestT01EmptyProfile(const fs::path& root) {
    std::cout << "T01 empty profile\n";
    const Paths paths = PathsFor(root, "t01");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(!service.profile_committed(), "empty profile is not committed");
    Expect(!service.ConnectReady(), "empty profile is not connect-ready");
    Expect(!service.Profile().has_console(), "empty profile has no console");
    Expect(!fs::exists(paths.next), "empty load does not create session.json");
}

void TestT02SuccessfulSelection(const fs::path& root) {
    std::cout << "T02 successful console selection\n";
    const Paths paths = PathsFor(root, "t02");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    const auto status =
        service.SetConsole(Candidate("192.0.2.10", "target-a", "PS5 A"));
    Expect(status.ok(), "SetConsole succeeds");
    Expect(service.profile_committed(), "selection commits the profile");
    Expect(service.Profile().host == "192.0.2.10", "host is active");
    Expect(service.Profile().target_id == "target-a", "target id is active");
    Expect(service.Profile().device_type == "PS5", "device type is active");
    Expect(!service.ConnectReady(), "selected but unpaired is not connect-ready");
    Expect(fs::exists(paths.next), "session.json exists after selection");

    brp::session::Profile persisted;
    std::string detail;
    Expect(brp::session::Load(paths.next.string(), persisted, detail),
           "committed profile reloads");
    Expect(persisted.host == "192.0.2.10", "persisted host matches");
    Expect(persisted.target_id == "target-a", "persisted target matches");
}

void TestT03FailedPersistence(const fs::path& root) {
    std::cout << "T03 failed selection persistence\n";
    const Paths paths = PathsFor(root, "t03");
    // A directory at the destination path makes the atomic replacement fail.
    fs::create_directory(paths.next);
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    const auto status =
        service.SetConsole(Candidate("192.0.2.11", "target-a", "PS5 A"));
    Expect(!status.ok(), "SetConsole reports save failure");
    Expect(!service.profile_committed(), "failed save does not commit");
    Expect(!service.Profile().has_console(), "failed save does not publish host");
    Expect(!service.ConnectReady(), "failed save is not connect-ready");
}

void TestT04PairingFailure(const fs::path& root) {
    std::cout << "T04 pairing failure\n";
    const Paths paths = PathsFor(root, "t04");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.12", "target-a", "PS5 A"))
               .ok(),
           "selection succeeds before pairing");
    const auto status = service.Pair(1234);
    Expect(!status.ok(), "invalid/failed pairing is rejected");
    Expect(service.profile_committed(), "selection remains committed");
    Expect(!service.Profile().credentials.present(),
           "failed pairing leaves no credentials");
    Expect(!service.ConnectReady(), "failed pairing is not connect-ready");
}

void TestPairingFailureThroughPoll(const fs::path& root) {
    std::cout << "Pairing failure through Poll\n";
    const Paths paths = PathsFor(root, "pair-fail");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.13", "target-a", "PS5 A")).ok(),
           "selection succeeds");
    auto* pairing = brp::next::StreamingServiceTestPeer::InstallFakePairing(service);
    Expect(service.Pair(12345678).ok(), "pairing starts");
    const auto started = service.Snapshot();
    Expect(started.pairing_message == "Pairing...", "pairing progress is published");
    Expect(started.pairing_kind == "progress", "pairing progress is not a result");
    const std::uint64_t started_seq = started.pairing_seq;
    pairing->CompleteFailure();
    service.Poll();
    Expect(!service.Profile().credentials.present(),
           "failed pairing does not publish credentials");
    Expect(!service.ConnectReady(), "failed pairing is not connect-ready");
    const auto failed = service.Snapshot();
    Expect(failed.pairing_message == "Registration failed",
           "failed pairing message comes through Poll");
    Expect(failed.pairing_kind == "error", "failed pairing is marked error");
    Expect(failed.pairing_seq > started_seq,
           "failed pairing advances the operation sequence");
}

void TestT05PairingSuccess(const fs::path& root) {
    std::cout << "T05 pairing success\n";
    const Paths paths = PathsFor(root, "t05");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.13", "target-a", "PS5 A"))
               .ok(),
           "selection succeeds before pairing");
    auto* pairing = brp::next::StreamingServiceTestPeer::InstallFakePairing(service);
    Expect(service.Pair(12345678).ok(), "pairing starts");
    const std::uint64_t started_seq = service.Snapshot().pairing_seq;
    pairing->CompleteSuccess(Credentials(10));
    service.Poll();
    Expect(service.profile_committed(), "profile stays committed");
    Expect(service.Profile().credentials.present(),
           "credentials are reflected in memory after Poll");
    Expect(service.ConnectReady(), "paired profile is connect-ready");
    const auto paired = service.Snapshot();
    Expect(paired.pairing_message == "Paired successfully",
           "successful pairing message is published");
    Expect(paired.pairing_kind == "success", "pairing success is marked success");
    Expect(paired.pairing_seq > started_seq,
           "pairing success advances the operation sequence");

    brp::session::Profile persisted;
    std::string detail;
    Expect(brp::session::Load(paths.next.string(), persisted, detail),
           "paired profile reloads");
    Expect(persisted.credentials.present(), "credentials persist");
    Expect(persisted.credentials.rp_key[0] == 10, "credential bytes persist");
}

void TestT06PairingPersistenceFailure(const fs::path& root) {
    std::cout << "T06 pairing persistence failure\n";
    const Paths paths = PathsFor(root, "t06");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.14", "target-a", "PS5 A"))
               .ok(),
           "selection succeeds before pairing");
    auto* pairing = brp::next::StreamingServiceTestPeer::InstallFakePairing(service);
    Expect(service.Pair(12345678).ok(), "pairing starts");
    std::error_code ec;
    fs::remove(paths.next, ec);
    fs::create_directory(paths.next, ec);
    pairing->CompleteSuccess(Credentials(20));
    service.Poll();
    Expect(service.profile_committed(), "previous selection stays committed");
    Expect(!service.Profile().credentials.present(),
           "failed pairing save does not publish credentials");
    Expect(!service.ConnectReady(), "failed pairing save is not connect-ready");
}

void TestT07RestartReload(const fs::path& root) {
    std::cout << "T07 restart reload\n";
    const Paths paths = PathsFor(root, "t07");
    {
        brp::next::StreamingService service(paths.next, paths.legacy);
        service.Load();
        Expect(service
                   .SetConsole(Candidate("192.0.2.15", "target-a", "PS5 A"))
                   .ok(),
               "selection succeeds");
        auto* pairing =
            brp::next::StreamingServiceTestPeer::InstallFakePairing(service);
        Expect(service.Pair(12345678).ok(), "pairing starts");
        pairing->CompleteSuccess(Credentials(30));
        service.Poll();
        Expect(service.Profile().credentials.present(), "pairing succeeds");
    }
    brp::next::StreamingService reloaded(paths.next, paths.legacy);
    reloaded.Load();
    Expect(reloaded.profile_committed(), "restart loads committed profile");
    Expect(reloaded.ConnectReady(), "restart profile is connect-ready");
    Expect(reloaded.Profile().host == "192.0.2.15", "restart keeps host");
    Expect(reloaded.Profile().target_id == "target-a", "restart keeps target");
    Expect(reloaded.Profile().credentials.present(), "restart keeps credentials");
}

void TestT08PsnCompletion(const fs::path& root) {
    std::cout << "T08 PSN completion\n";
    const Paths paths = PathsFor(root, "t08");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.16", "target-a", "PS5 A"))
               .ok(),
           "selection succeeds");
    brp::next::StreamingServiceTestPeer::SetPsnComplete(
        service, [](const std::string&, brp::session::PsnAccount& account,
                    std::string&) {
            account.account_id = "account-id";
            account.numeric_id = "123456789";
            return true;
        });
    std::string detail;
    const auto status = service.CompletePsnLogin("redirect", detail);
    Expect(status.ok(), "PSN fields commit");
    Expect(service.Profile().psn_account_id == "account-id", "account id active");
    Expect(service.Profile().psn_numeric_id == "123456789", "numeric id active");

    brp::session::Profile persisted;
    std::string reload_detail;
    Expect(brp::session::Load(paths.next.string(), persisted, reload_detail),
           "PSN profile reloads");
    Expect(persisted.psn_account_id == "account-id", "account id persists");
    Expect(persisted.psn_numeric_id == "123456789", "numeric id persists");
}

void TestT09PsnPersistenceFailure(const fs::path& root) {
    std::cout << "T09 PSN persistence failure\n";
    const Paths paths = PathsFor(root, "t09");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.17", "target-a", "PS5 A"))
               .ok(),
           "selection succeeds");
    brp::next::StreamingServiceTestPeer::SetPsnComplete(
        service, [](const std::string&, brp::session::PsnAccount& account,
                    std::string&) {
            account.account_id = "account-id";
            account.numeric_id = "123456789";
            return true;
        });
    std::error_code ec;
    fs::remove(paths.next, ec);
    fs::create_directory(paths.next, ec);
    std::string detail;
    const auto status = service.CompletePsnLogin("redirect", detail);
    Expect(!status.ok(), "PSN save failure is reported");
    Expect(service.Profile().psn_account_id.empty(),
           "failed PSN save leaves old account id");
    Expect(service.Profile().psn_numeric_id.empty(),
           "failed PSN save leaves old numeric id");
}

void TestT10TargetChangeClearsCredentials(const fs::path& root) {
    std::cout << "T10 target change clears credentials\n";
    const Paths paths = PathsFor(root, "t10");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.18", "target-a", "PS5 A"))
               .ok(),
           "select console A");
    Expect(PairThroughPoll(service, Credentials(40)), "pair console A");
    Expect(service
               .SetConsole(Candidate("192.0.2.19", "target-b", "PS5 B"))
               .ok(),
           "select console B");
    Expect(service.Profile().host == "192.0.2.19", "host changes to B");
    Expect(service.Profile().target_id == "target-b", "target id changes to B");
    Expect(!service.Profile().credentials.present(),
           "A credentials are cleared");
    Expect(service.profile_committed(), "B selection is committed");
    Expect(!service.ConnectReady(), "B is not connect-ready until paired");
}

void TestT11SameTargetChangedIp(const fs::path& root) {
    std::cout << "T11 same target changed IP\n";
    const Paths paths = PathsFor(root, "t11");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.20", "target-a", "PS5 A"))
               .ok(),
           "select console A");
    Expect(PairThroughPoll(service, Credentials(50)), "pair console A");
    Expect(service
               .SetConsole(Candidate("192.0.2.21", "target-a", "PS5 A"))
               .ok(),
           "reselection at a new IP succeeds");
    Expect(service.Profile().host == "192.0.2.21", "host updates");
    Expect(service.Profile().credentials.present(),
           "credentials survive an IP-only change");
    Expect(service.ConnectReady(), "same paired target stays connect-ready");
}

void TestT12SelectionWhileConnecting(const fs::path& root) {
    std::cout << "T12 selection while connecting\n";
    const Paths paths = PathsFor(root, "t12");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.22", "target-a", "PS5 A"))
               .ok(),
           "initial selection succeeds");
    brp::next::StreamingServiceTestPeer::SetConnecting(service, true);
    const auto status =
        service.SetConsole(Candidate("192.0.2.23", "target-b", "PS5 B"));
    brp::next::StreamingServiceTestPeer::SetConnecting(service, false);
    Expect(!status.ok(), "selection while connecting is rejected");
    Expect(service.Profile().host == "192.0.2.22",
           "rejected selection leaves the committed console intact");
    Expect(brp::next::StreamingServiceTestPeer::BlocksConsoleChange(
               brp::session::StreamState::Connecting, false),
           "connecting state blocks console changes");
    Expect(brp::next::StreamingServiceTestPeer::BlocksConsoleChange(
               brp::session::StreamState::Streaming, false),
           "streaming state blocks console changes");
    Expect(!brp::next::StreamingServiceTestPeer::BlocksConsoleChange(
               brp::session::StreamState::Idle, false),
           "idle state allows console changes");
    Expect(brp::next::StreamingServiceTestPeer::BlocksConsoleChange(
               brp::session::StreamState::Idle, true),
           "connecting flag blocks console changes");
}

void TestT13PairingRace(const fs::path& root) {
    std::cout << "T13 pairing race\n";
    const Paths paths = PathsFor(root, "t13");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.24", "target-a", "PS5 A"))
               .ok(),
           "select console A");
    auto* pairing = brp::next::StreamingServiceTestPeer::InstallFakePairing(service);
    Expect(service.Pair(12345678).ok(), "pairing A starts");
    Expect(pairing->started_profile().host == "192.0.2.24",
           "pairing uses the selected host");
    Expect(service.SetConsole(Candidate("192.0.2.25", "target-b", "PS5 B")).ok(),
           "select console B while A pairing is pending");
    Expect(brp::next::StreamingServiceTestPeer::PairingTarget(service).empty(),
           "selection clears A's pending pairing target");
    // A late completion from the cancelled worker must not cross consoles.
    pairing->CompleteSuccess(Credentials(60));
    service.Poll();
    Expect(service.Profile().target_id == "target-b", "current target is still B");
    Expect(!service.Profile().credentials.present(),
           "A credentials are not applied to B");
    Expect(!service.ConnectReady(), "B remains unpaired");
}

void TestT14LegacyMigration(const fs::path& root) {
    std::cout << "T14 legacy migration\n";
    const Paths paths = PathsFor(root, "t14");
    brp::session::Profile legacy;
    legacy.name = "PS5 Legacy";
    legacy.device_type = "PS5";
    legacy.target_id = "target-legacy";
    legacy.host = "192.0.2.26";
    legacy.credentials = Credentials(70);
    std::string detail;
    Expect(brp::session::Save(legacy, paths.legacy.string(), detail),
           "legacy profile fixture saves");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.profile_committed(), "legacy profile loads committed");
    Expect(service.ConnectReady(), "legacy profile is connect-ready");
    Expect(service.Profile().host == "192.0.2.26", "legacy host loads");
    Expect(fs::exists(paths.next), "legacy profile is copied to next path");
}

void TestT15IncompleteProfile(const fs::path& root) {
    std::cout << "T15 incomplete profile\n";
    const Paths paths = PathsFor(root, "t15");
    {
        std::ofstream file(paths.next, std::ios::binary | std::ios::trunc);
    }
    {
        brp::next::StreamingService service(paths.next, paths.legacy);
        service.Load();
        Expect(!service.profile_committed(), "empty profile file is not committed");
        Expect(!service.ConnectReady(), "empty profile file is not connect-ready");
    }
    {
        std::ofstream file(paths.next, std::ios::binary | std::ios::trunc);
        file << "{ \"host\": \"192.0.2.99\"";
    }
    brp::next::StreamingService malformed(paths.next, paths.legacy);
    malformed.Load();
    Expect(!malformed.profile_committed(),
           "non-empty truncated profile is not committed");
    Expect(!malformed.ConnectReady(),
           "non-empty truncated profile is not connect-ready");
}

void TestConnectWithoutCredentials(const fs::path& root) {
    std::cout << "Connect without credentials\n";
    const Paths paths = PathsFor(root, "connect-empty");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.50", "target-a", "PS5 A")).ok(),
           "select unpaired console");
    int starts = 0;
    brp::next::StreamingServiceTestPeer::SetStartSession(
        service, [&starts](const brp::session::Profile&, int, int, int, std::string&) {
            ++starts;
            return true;
        });
    brp::next::ConsoleSettings settings;
    const auto status = service.Connect(settings);
    Expect(!status.ok(), "connect without credentials is rejected");
    Expect(status.message().find("not paired") != std::string::npos,
           "connect reports the pairing requirement");
    Expect(starts == 0, "no session is attempted without credentials");
    const auto snapshot = service.Snapshot();
    Expect(!snapshot.connecting, "state stays idle");
    Expect(!snapshot.connected, "no connection is reported");
}

void TestConnectResultAndStaleMessage(const fs::path& root) {
    std::cout << "Connect result and stale message\n";
    const Paths paths = PathsFor(root, "connect-result");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.51", "target-a", "PS5 A")).ok(),
           "select console");
    Expect(PairThroughPoll(service, Credentials(90)), "pair console");
    brp::next::StreamingServiceTestPeer::SetHostProbe(
        service, [](const std::string&, int) { return true; });
    brp::next::StreamingServiceTestPeer::SetStartSession(
        service, [](const brp::session::Profile&, int, int, int, std::string& error) {
            error = "Remote Play on Console is already in use";
            return false;
        });
    brp::next::ConsoleSettings settings;
    Expect(service.Connect(settings).ok(), "connect request is accepted");
    brp::next::StreamingServiceTestPeer::WaitConnect(service);
    auto snapshot = service.Snapshot();
    Expect(snapshot.message.find("already in use") != std::string::npos,
           "busy-console error is published");
    Expect(snapshot.message.find("releasing") != std::string::npos,
           "busy-console error includes an actionable retry hint");
    Expect(snapshot.retry_eligible, "busy console is marked retry-eligible");
    Expect(!snapshot.retry_hint.empty(), "retry hint is exposed separately");
    Expect(snapshot.message_kind == "error", "registration error is marked error");
    Expect(snapshot.message_seq > 0, "registration error has an ordering key");
    Expect(!snapshot.connecting, "failed registration leaves connecting false");
    Expect(!snapshot.connected, "failed registration is not a success");

    brp::next::StreamingServiceTestPeer::SetStartSession(
        service, [](const brp::session::Profile&, int, int, int, std::string&) {
            return true;
        });
    Expect(service.Connect(settings).ok(), "retry request is accepted");
    brp::next::StreamingServiceTestPeer::WaitConnect(service);
    snapshot = service.Snapshot();
    Expect(!snapshot.retry_eligible, "successful retry clears retry eligibility");
    Expect(snapshot.retry_hint.empty(), "successful retry clears the retry hint");
    Expect(!snapshot.connected, "fake start still waits for a real stream");

    const std::uint64_t old_operation =
        brp::next::StreamingServiceTestPeer::ConnectOperation(service);
    brp::next::StreamingServiceTestPeer::SetMessageForOperation(
        service, old_operation, "Streaming 1920x1080@60", "success");
    snapshot = service.Snapshot();
    Expect(snapshot.message_kind == "success",
           "a later successful result is marked success");
    Expect(snapshot.message == "Streaming 1920x1080@60",
           "the success text is preserved");

    service.Disconnect();
    snapshot = service.Snapshot();
    Expect(snapshot.message == "Disconnected", "disconnect result is published");
    Expect(snapshot.message_kind == "info", "disconnect result is informational");
    const std::uint64_t disconnect_seq = snapshot.message_seq;
    brp::next::StreamingServiceTestPeer::SetMessageForOperation(
        service, old_operation, "stale failure from an older connect", "error");
    snapshot = service.Snapshot();
    Expect(snapshot.message == "Disconnected",
           "stale async result cannot overwrite the disconnect result");
    Expect(snapshot.message_seq == disconnect_seq,
           "stale async result does not advance the sequence");
}

void TestSettingsApplyFeedback(const fs::path& root) {
    std::cout << "Settings apply feedback\n";
    const auto dir = root / "settings-feedback";
    fs::create_directories(dir);
    brp::next::AppPaths paths;
    paths.settings_file = dir / "settings.json";
    paths.profiles_dir = dir / "profiles";
    paths.log_file = dir / "host.log";
    paths.legacy_settings = dir / "legacy.json";
    paths.session_file = dir / "session.json";

    brp::next::AppHost host(paths);
    brp::next::StartupReport report;
    Expect(host.Initialize(report).ok(), "app host initializes");
    const auto before = host.Settings();
    Expect(host.ApplySettings(before).ok(), "baseline settings save succeeds");

    auto changed = before;
    changed.general.theme = before.general.theme == brp::next::Theme::Dark
                                ? brp::next::Theme::Light
                                : brp::next::Theme::Dark;
    Expect(host.ApplySettings(changed).ok(), "settings apply succeeds");
    const auto committed = host.Settings();

#ifdef _WIN32
    const HANDLE lock = ::CreateFileW(paths.settings_file.wstring().c_str(),
                                      GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    const bool locked = lock != INVALID_HANDLE_VALUE;
    Expect(locked, "settings file is held without sharing");
    auto rejected = committed;
    rejected.general.theme = committed.general.theme == brp::next::Theme::Dark
                                 ? brp::next::Theme::Light
                                 : brp::next::Theme::Dark;
    const auto failure = host.ApplySettings(rejected);
    if (locked) {
        ::CloseHandle(lock);
    }
    Expect(!failure.ok(), "locked settings save reports failure");
    Expect(host.Settings().general.theme == committed.general.theme,
           "failed apply keeps the previously committed settings");
    Expect(host.ApplySettings(rejected).ok(),
           "settings apply succeeds again after the lock is released");
    Expect(host.Settings().general.theme == rejected.general.theme,
           "the later apply is visible only after it commits");
#else
    (void)paths;
#endif
    host.Shutdown();
}

void TestManualHostOverride(const fs::path& root) {
    std::cout << "Manual host override\n";
    const Paths paths = PathsFor(root, "manual");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.40", "target-a", "PS5 A")).ok(),
           "select console");
    Expect(PairThroughPoll(service, Credentials(80)), "pair console");

    Expect(service.SetManualHost("192.0.2.41").ok(), "manual host commits");
    Expect(service.Profile().host == "192.0.2.40",
           "manual host does not replace the selected host");
    Expect(service.Profile().use_manual_host, "manual host is explicit");
    Expect(service.ActiveHost() == "192.0.2.41", "active host is manual");
    Expect(service.ConnectReady(), "manual host remains connect-ready");
    const brp::next::ConsoleSettings mirror = service.ConsoleMirror();
    Expect(mirror.address == "192.0.2.41", "settings mirror uses active host");
    Expect(mirror.address_override, "settings mirror carries override flag");

    Expect(service.ClearManualHost().ok(), "clear manual host");
    Expect(service.ActiveHost() == "192.0.2.40",
           "clearing manual host returns to discovered host");
    Expect(!service.Profile().use_manual_host, "manual host flag clears");

    brp::next::ConsoleSettings saved_profile;
    saved_profile.name = "Saved profile";
    saved_profile.address = "198.51.100.77";
    saved_profile.manual_address = "198.51.100.77";
    saved_profile.address_override = true;
    brp::next::ApplyConsoleMirror(saved_profile, service.ConsoleMirror());
    Expect(saved_profile.address == "192.0.2.40",
           "applying a saved profile cannot change the active host");
    Expect(!saved_profile.address_override,
           "applying a saved profile clears a stale override mirror");
    Expect(saved_profile.manual_address == "198.51.100.77",
           "saved profile address remains only a candidate");

    std::error_code ec;
    fs::remove(paths.next, ec);
    fs::create_directory(paths.next, ec);
    Expect(!service.SetManualHost("192.0.2.99").ok(),
           "failed manual-host persistence is reported");
    Expect(service.ActiveHost() == "192.0.2.40",
           "failed manual-host persistence keeps the previous host");
    Expect(!service.Profile().use_manual_host,
           "failed manual-host persistence does not publish the candidate");
}

void TestMissingTargetIdentity(const fs::path& root) {
    std::cout << "Missing target identity\n";
    const Paths paths = PathsFor(root, "identity");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.42", "target-a", "PS5 A")).ok(),
           "select console A");
    Expect(PairThroughPoll(service, Credentials(81)), "pair console A");
    Expect(service.ConnectReady(), "console A starts connect-ready");

    Expect(service.SetConsole(Candidate("192.0.2.42", "", "PS5 unknown")).ok(),
           "selection without target id still commits");
    Expect(!service.Profile().credentials.present(),
           "uncertain identity does not inherit credentials");
    Expect(service.Profile().target_id.empty(),
           "uncertain identity clears the old target id");
    Expect(!service.ConnectReady(),
           "uncertain identity is not connect-ready");
}

void TestConnectUsesAuthoritativeHost(const fs::path& root) {
    std::cout << "Connect uses authoritative host\n";
    const Paths paths = PathsFor(root, "connect");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.43", "target-a", "PS5 A")).ok(),
           "select console A");
    Expect(PairThroughPoll(service, Credentials(82)), "pair console A");
    Expect(service.SetManualHost("192.0.2.44").ok(), "set manual host");

    std::string started_host;
    brp::next::StreamingServiceTestPeer::SetHostProbe(
        service, [](const std::string&, int) { return true; });
    brp::next::StreamingServiceTestPeer::SetStartSession(
        service, [&started_host](const brp::session::Profile& profile, int, int, int,
                                 std::string& detail) {
            started_host = profile.host;
            detail = "fake start";
            return false;
        });

    brp::next::ConsoleSettings settings;
    settings.address = "198.51.100.9";
    settings.address_override = true;
    Expect(service.Connect(settings).ok(), "Connect accepts the committed profile");
    brp::next::StreamingServiceTestPeer::WaitConnect(service);
    service.Disconnect();
    Expect(started_host == "192.0.2.44",
           "Connect uses the explicit manual host, not stale settings");
    Expect(service.Profile().host == "192.0.2.43",
           "manual override does not replace committed selection");

    Expect(service.ClearManualHost().ok(), "clear manual host");
    started_host.clear();
    Expect(service.Connect(settings).ok(), "Connect accepts discovered host");
    brp::next::StreamingServiceTestPeer::WaitConnect(service);
    service.Disconnect();
    Expect(started_host == "192.0.2.43",
           "Connect uses the committed discovered host after clearing override");
}

void TestSavePreservesPreviousProfile(const fs::path& root) {
    std::cout << "Persistence replacement safety\n";
    const Paths paths = PathsFor(root, "persist");
    brp::session::Profile original;
    original.name = "PS5 Original";
    original.device_type = "PS5";
    original.target_id = "target-original";
    original.host = "192.0.2.30";
    std::string detail;
    Expect(brp::session::Save(original, paths.next.string(), detail),
           "original profile saves");

#ifdef _WIN32
    const HANDLE lock = ::CreateFileW(paths.next.wstring().c_str(), GENERIC_READ, 0,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                      nullptr);
    const bool locked = lock != INVALID_HANDLE_VALUE;
    Expect(locked, "destination is held open without sharing");
    brp::session::Profile changed = original;
    changed.host = "192.0.2.31";
    const bool replaced = brp::session::Save(changed, paths.next.string(), detail);
    if (locked) {
        ::CloseHandle(lock);
    }
    Expect(!replaced, "replace fails while the destination is locked");

    brp::session::Profile reloaded;
    Expect(brp::session::Load(paths.next.string(), reloaded, detail),
           "original profile still loads");
    Expect(reloaded.host == "192.0.2.30", "failed replacement preserves the old profile");

    bool leftover = false;
    for (const auto& entry : fs::directory_iterator(paths.next.parent_path())) {
        if (entry.path().filename().string().rfind("session.json.tmp-", 0) == 0) {
            leftover = true;
        }
    }
    Expect(!leftover, "failed replacement cleans the temporary file");
#else
    (void)root;
#endif
}

void TestManualAddressOverrideSetting() {
    std::cout << "Manual address override setting\n";
    brp::next::AppSettings settings;
    settings.console.address = "192.0.2.27";
    settings.console.manual_address = "192.0.2.27";
    settings.console.address_override = true;
    const brp::next::FlatMap flat = brp::next::SettingsToFlat(settings);
    brp::next::AppSettings restored;
    brp::next::SettingsFromFlat(flat, restored);
    Expect(restored.console.address == "192.0.2.27",
           "active address persists");
    Expect(restored.console.manual_address == "192.0.2.27",
           "manual address candidate persists");
    Expect(restored.console.address_override,
           "manual override marker persists");

    // A pre-migration settings file has no manual_address or override key.
    // Its address must survive loading as a candidate, not be dropped.
    brp::next::FlatMap legacy;
    brp::next::FlatJson::PutString(legacy, "console.address", "192.0.2.28");
    brp::next::AppSettings old;
    brp::next::SettingsFromFlat(legacy, old);
    Expect(old.console.address == "192.0.2.28",
           "legacy console address survives loading");
    Expect(old.console.manual_address.empty(),
           "legacy address is not silently promoted to an override");
    Expect(!old.console.address_override,
           "legacy settings do not set a manual override");

    brp::next::ConsoleSettings migrated;
    migrated.address = "192.0.2.29";
    brp::next::MigrateConsoleSettings(migrated, "192.0.2.30", "", false);
    Expect(migrated.address == "192.0.2.30",
           "migration activates the committed host");
    Expect(migrated.manual_address == "192.0.2.29",
           "migration preserves the old address as a candidate");
    Expect(!migrated.address_override,
           "migration does not auto-enable the old address");

    brp::next::ConsoleSettings manual;
    manual.address = "192.0.2.31";
    brp::next::MigrateConsoleSettings(manual, "192.0.2.30", "192.0.2.32", true);
    Expect(manual.address == "192.0.2.32",
           "migration honors the committed manual host");
    Expect(manual.address_override,
           "migration mirrors the committed manual flag");
}

void TestTransportRecoveryCounters() {
    std::cout << "Transport recovery counters\n";
    brp::session::Streaming streaming;
    streaming.OnChiakiLog("FEC failed");
    streaming.OnChiakiLog("FEC failed, waiting for IDR frame");
    streaming.OnChiakiLog("still waiting for IDR frame, requested it again");
    const auto stats = streaming.ConsumeStats();
    Expect(stats.fec_failures == 2, "FEC failures are counted separately");
    Expect(stats.chiaki_idr_recoveries == 2,
           "chiaki IDR recovery is separate from Veyla IDR requests");
    Expect(stats.idr_requests == 0,
           "chiaki recovery does not become a Veyla IDR request");
}

double SteadyNowMs() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void TestTelemetrySessionEpoch() {
    std::cout << "Telemetry session epoch\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    Expect(Peer::SessionId(streaming) == 0, "a fresh engine has no session");
    Peer::BeginSession(streaming);
    const std::uint64_t first_session = Peer::SessionId(streaming);
    Expect(first_session == 1, "first session gets epoch 1");
    const std::uint64_t first_id = Peer::NextSourceId(streaming);
    const std::uint64_t second_id = Peer::NextSourceId(streaming);
    Expect(second_id == first_id + 1, "source ids increase within a session");
    Peer::QueueFrame(streaming, false, false, first_id, first_session);
    Expect(streaming.SourceDispositions().queued == 1,
           "dispositions accumulate within a session");

    Peer::BeginSession(streaming);
    const std::uint64_t second_session = Peer::SessionId(streaming);
    Expect(second_session == first_session + 1, "reconnect advances the epoch");
    Expect(streaming.SourceDispositions().queued == 0,
           "session dispositions reset at session start");
    const std::uint64_t third_id = Peer::NextSourceId(streaming);
    Expect(third_id > second_id,
           "source id is not reset by a new session, so (session, source) stays unique");
    Expect(first_session != second_session || first_id != third_id,
           "identity pairs cannot collide across sessions");
    const auto stats = streaming.ConsumeStats();
    Expect(stats.session_id == second_session,
           "stats carry the current session epoch");
}

void TestTelemetryDispositions() {
    std::cout << "Source-frame dispositions\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    Peer::BeginSession(streaming);
    const std::uint64_t sid = Peer::SessionId(streaming);
    const double now = SteadyNowMs();
    Peer::QueueFrame(streaming, false, false, 1, sid, now - 5.0);
    Peer::QueueFrame(streaming, true, false, 2, sid, now - 5.0);
    Peer::QueueFrame(streaming, false, true, 3, sid, now - 5.0);
    Peer::QueueFrame(streaming, false, false, 4, sid, now - 5.0);

    brp::media::DecodedFrame out;
    Expect(streaming.TakeFrameOrdered(out, 1), "ordered take succeeds");
    Expect(out.id == 1, "oldest unique frame is submitted");
    const auto d = streaming.SourceDispositions();
    Expect(d.queued == 4, "every source frame is counted as queued");
    Expect(d.submitted == 1, "one source frame is submitted");
    Expect(d.duplicate_trimmed == 1, "exact duplicate is trimmed distinctly");
    Expect(d.near_duplicate_trimmed == 1,
           "near-duplicate is trimmed distinctly");
    Expect(d.fresh_unique_dropped == 0 && d.stale_unique_dropped == 0,
           "trimming repeats does not count unique drops");
    Expect(d.discarded == 0, "no frame is discarded in a normal take");
    Expect(streaming.queue_depth() == 1, "the remaining unique frame stays queued");
    Expect(d.queued == d.submitted + d.duplicate_trimmed +
                           d.near_duplicate_trimmed + d.fresh_unique_dropped +
                           d.stale_unique_dropped + d.discarded +
                           static_cast<std::uint64_t>(streaming.queue_depth()),
           "queued equals submitted + trims + drops + discarded + live queue");

    const auto stats = streaming.ConsumeStats();
    Expect(stats.duplicate_drops == 2, "both repeats are duplicate drops");
    Expect(stats.duplicate_exact_drops == 1 && stats.near_duplicate_drops == 1,
           "duplicate sub-counts split exact and near");
}

void TestTelemetryFreshStaleDrops() {
    std::cout << "Fresh and stale unique drops\n";
    using Peer = brp::session::StreamingTestPeer;
    {
        brp::session::Streaming streaming;
        Peer::BeginSession(streaming);
        Peer::SetMeasuredFps(streaming, 60);
        Peer::SetOrderedEmergency(streaming, 1);
        const std::uint64_t sid = Peer::SessionId(streaming);
        const double now = SteadyNowMs();
        for (std::uint64_t id = 1; id <= 3; ++id) {
            Peer::QueueFrame(streaming, false, false, id, sid, now - 5.0);
        }
        brp::media::DecodedFrame out;
        Expect(streaming.TakeFrameOrdered(out, 1), "fresh backlog take succeeds");
        const auto d = streaming.SourceDispositions();
        Expect(d.fresh_unique_dropped == 1,
               "a young unique frame is counted fresh");
        Expect(d.stale_unique_dropped == 0,
               "a fresh backlog does not count a stale drop");
        const auto stats = streaming.ConsumeStats();
        Expect(stats.fresh_unique_drops == 1 && stats.stale_unique_drops == 0,
               "fresh drop is also visible in interval stats");
    }
    {
        brp::session::Streaming streaming;
        Peer::BeginSession(streaming);
        Peer::SetMeasuredFps(streaming, 60);
        Peer::SetOrderedEmergency(streaming, 1);
        const std::uint64_t sid = Peer::SessionId(streaming);
        const double now = SteadyNowMs();
        for (std::uint64_t id = 1; id <= 3; ++id) {
            Peer::QueueFrame(streaming, false, false, id, sid, now - 500.0);
        }
        brp::media::DecodedFrame out;
        Expect(streaming.TakeFrameOrdered(out, 1), "stale backlog take succeeds");
        const auto d = streaming.SourceDispositions();
        Expect(d.stale_unique_dropped == 1,
               "an old unique frame is counted stale");
        Expect(d.fresh_unique_dropped == 0,
               "a stale backlog does not count a fresh drop");
        const auto stats = streaming.ConsumeStats();
        Expect(stats.stale_unique_drops == 1 && stats.fresh_unique_drops == 0,
               "stale drop is also visible in interval stats");
    }
}

void TestTelemetryQueuePressureSequence() {
    std::cout << "Queue-pressure sequence\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    Peer::BeginSession(streaming);
    Peer::SetStartedNow(streaming);
    Peer::SetBufferTarget(streaming, 3);
    const std::uint64_t sid = Peer::SessionId(streaming);
    const double now = SteadyNowMs();
    for (std::uint64_t id = 1; id <= 3; ++id) {
        Peer::QueueFrame(streaming, false, false, id, sid, now);
    }
    brp::media::DecodedFrame out;
    brp::session::QueuePressureSample sample;
    Expect(!streaming.TakeFrame(out, 3, false, &sample),
           "an unprimed take below the wanted depth returns false");
    Expect(Peer::PressureSeq(streaming) == 0,
           "sampled-without-event does not consume a pressure sequence");
    Expect(sample.seq == 0, "no sample is emitted without an event");

    Peer::QueueFrame(streaming, false, false, 4, sid, now);
    Expect(streaming.TakeFrame(out, 3, false, &sample),
           "the primed take succeeds");
    Expect(Peer::PressureSeq(streaming) == 1,
           "an emitted pressure event advances the sequence once");
    Expect(sample.seq == 1, "the emitted sample carries the sequence");
    Expect(sample.depth == 4, "sample records the entry depth");
    Expect(sample.remaining_depth == 3, "sample records the remaining depth");
    const auto stats = streaming.ConsumeStats();
    Expect(stats.queue3_events == 1, "one pressure event is counted");
    Expect(stats.queue3_trims == 0, "a clean take has no pressure trims");
}

void TestTelemetryQueueDepthLive() {
    std::cout << "Live versus take queue depth\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    Peer::BeginSession(streaming);
    const std::uint64_t sid = Peer::SessionId(streaming);
    Peer::QueueFrame(streaming, false, false, 1, sid);
    Peer::QueueFrame(streaming, false, false, 2, sid);
    auto stats = streaming.ConsumeStats();
    Expect(stats.queue_live == 2, "queue_live is the current queue depth");
    Expect(stats.queue == 0, "queue is the depth at the last take");

    brp::media::DecodedFrame out;
    Expect(streaming.TakeFrameOrdered(out, 4), "ordered take succeeds");
    Peer::QueueFrame(streaming, false, false, 3, sid);
    stats = streaming.ConsumeStats();
    Expect(stats.queue == 1, "queue keeps the depth at the last take");
    Expect(stats.queue_live == 2,
           "queue_live follows newly decoded frames independently");
}

void TestTelemetryTakeTrace() {
    std::cout << "Take trace fields\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    Peer::BeginSession(streaming);
    const std::uint64_t sid = Peer::SessionId(streaming);
    for (std::uint64_t id = 1; id <= 3; ++id) {
        Peer::QueueFrame(streaming, false, false, id, sid);
    }
    brp::media::DecodedFrame out;
    Expect(streaming.TakeFrameOrdered(out, 2), "trace take succeeds");
    brp::diag::FrameTrace trace;
    Expect(Peer::PopTakeTrace(streaming, trace), "submitted frame is traced");
    Expect(trace.stage == static_cast<std::uint8_t>(brp::diag::FrameStage::Take),
           "trace records the take stage");
    Expect(trace.disposition ==
               static_cast<std::uint8_t>(brp::diag::FrameDisposition::Submitted),
           "trace records the submitted disposition");
    Expect(trace.session_id == sid && trace.source_id == 1,
           "trace carries session and source identity");
    Expect(trace.queue_depth == 2 && trace.queue_depth_at_take == 3,
           "trace separates post-take depth from entry depth");
    Expect(trace.transport_seq == brp::diag::kTransportSeqUnavailable,
           "trace keeps transport sequence unavailable");
    Expect(trace.sample_source ==
               static_cast<std::uint8_t>(brp::diag::FrameSampleSource::GpuNv12Luma),
           "trace carries sample provenance");
    Expect(trace.duplicate_class ==
               static_cast<std::uint8_t>(brp::diag::DuplicateClass::Unique),
           "trace carries the duplicate class");
}

void TestTelemetryTeardownAccounting() {
    std::cout << "Teardown accounting\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    Peer::BeginSession(streaming);
    const std::uint64_t sid = Peer::SessionId(streaming);
    Peer::QueueFrame(streaming, false, false, 1, sid);
    Peer::QueueFrame(streaming, true, false, 2, sid);
    Peer::QueueFrame(streaming, false, true, 3, sid);
    Peer::QueueFrame(streaming, false, false, 4, sid);
    Peer::PushEncodedUnits(streaming, 2);
    streaming.Stop();
    const auto d = streaming.SourceDispositions();
    Expect(d.session_id == sid, "teardown keeps the session epoch");
    Expect(d.teardown_encoded == 2, "teardown counts cleared encoded units");
    Expect(d.teardown_decoded_unique == 2,
           "teardown counts cleared unique decoded frames");
    Expect(d.teardown_decoded_duplicate == 1,
           "teardown counts cleared exact duplicates");
    Expect(d.teardown_decoded_near == 1,
           "teardown counts cleared near-duplicates");
    Expect(d.discarded == 4, "teardown records every discarded decoded frame");
    Expect(streaming.UniqueDiscarded() == 3,
           "legacy unique-discard accounting keeps near-duplicates as unique");
    Expect(streaming.queue_depth() == 0, "teardown leaves no queued frames");
}

void TestTelemetryIdrReasons() {
    std::cout << "IDR reasons and backoff\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    int sent = 0;
    Peer::SetIdrSink(streaming, [&sent]() { ++sent; });
    Peer::SetLive(streaming, true);

    Expect(Peer::RequestIdr(streaming, 1000,
                            brp::diag::FrameReason::FeedFailure),
           "first feed-failure IDR is issued");
    Expect(sent == 1 && Peer::IdrInterval(streaming) == 500,
           "a fresh request keeps the 500 ms interval");
    Expect(!Peer::RequestIdr(streaming, 1200,
                             brp::diag::FrameReason::FeedFailure),
           "the rate gate blocks a request inside the interval");
    Expect(sent == 1, "a gated request is not sent");

    Expect(Peer::RequestIdr(streaming, 1600,
                            brp::diag::FrameReason::Watchdog),
           "watchdog IDR is issued after the interval");
    Expect(sent == 2 && Peer::IdrInterval(streaming) == 1000,
           "no decoded frame since the last request doubles the interval");
    Expect(!Peer::RequestIdr(streaming, 2400,
                             brp::diag::FrameReason::Watchdog),
           "the doubled interval is enforced");
    Expect(Peer::RequestIdr(streaming, 2700,
                            brp::diag::FrameReason::QueueOverflow),
           "queue-overflow IDR is issued after the doubled interval");
    Expect(sent == 3 && Peer::IdrInterval(streaming) == 2000,
           "the interval backs off again without progress");

    Peer::SetDecodedOutput(streaming, 2800);
    Expect(Peer::RequestIdr(streaming, 4800,
                            brp::diag::FrameReason::FeedFailure),
           "a decoded frame allows the next request");
    Expect(sent == 4 && Peer::IdrInterval(streaming) == 500,
           "decoder progress resets the interval");

    Peer::SetLive(streaming, false);
    Expect(!Peer::RequestIdr(streaming, 5400,
                             brp::diag::FrameReason::Watchdog),
           "a dead session does not send an IDR");
    Expect(sent == 4 && Peer::LastIdrRequest(streaming) == 5400,
           "the backoff clock still advances without a live session");

    Peer::SetLive(streaming, true);
    Peer::SetDecodedOutput(streaming, 5500);
    Expect(Peer::RequestIdr(streaming, 6400,
                            brp::diag::FrameReason::FeedFailure),
           "a live session recovers after the backed-off interval");
    Expect(sent == 5 && Peer::IdrInterval(streaming) == 500,
           "decoder progress clears the dead-session backoff");

    Peer::SetIdrPending(streaming, brp::diag::FrameReason::Watchdog);
    Peer::ServiceIdr(streaming, 7000);
    Expect(sent == 6 && !Peer::IdrPending(streaming),
           "the unified service path sends and clears the pending request");

    Peer::SetLive(streaming, false);
    Peer::SetIdrPending(streaming, brp::diag::FrameReason::QueueOverflow);
    Peer::ServiceIdr(streaming, 7600);
    Expect(sent == 6 && !Peer::IdrPending(streaming),
           "a dead session drops the pending request without sending");

    const auto stats = streaming.ConsumeStats();
    Expect(stats.idr_requests == 6, "every issued IDR is counted once");
    Expect(stats.idr_feed_failed == 3, "feed failures are counted by reason");
    Expect(stats.idr_watchdog == 2, "watchdog requests are counted by reason");
    Expect(stats.idr_queue_overflow == 1,
           "queue-overflow requests are counted by reason");
    Expect(stats.idr_requests == stats.idr_feed_failed + stats.idr_watchdog +
                                    stats.idr_queue_overflow,
           "reason counters partition the issued requests");
}

void TestTelemetryTraceCost() {
    std::cout << "Trace-on frame cost\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    Peer::BeginSession(streaming);
    brp::media::DecodedFrame frame;
    frame.session_id = Peer::SessionId(streaming);
    frame.id = 1;
    frame.sample_source = brp::diag::FrameSampleSource::GpuNv12Luma;
    frame.duplicate_class = brp::diag::DuplicateClass::Unique;
    constexpr int kIterations = 1000000;
    const std::uint64_t start = brp::diag::QpcNow();
    for (int i = 0; i < kIterations; ++i) {
        Peer::TraceOne(streaming, frame);
    }
    const std::uint64_t end = brp::diag::QpcNow();
    const double ns =
        brp::diag::QpcDeltaUs(start, end) * 1000.0 / kIterations;
    std::cout << "       trace-on TraceFrame: " << ns << " ns/event\n";
    Expect(ns > 0.0, "trace-on cost is measurable");
}

void TestTelemetryDrainAcrossSessions() {
    std::cout << "Telemetry drain across sessions\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    Peer::BeginSession(streaming);
    const std::uint64_t first_session = Peer::SessionId(streaming);
    brp::media::DecodedFrame frame;
    frame.session_id = first_session;
    frame.id = 1;
    Peer::TraceOne(streaming, frame);

    Peer::BeginSession(streaming);
    const std::uint64_t second_session = Peer::SessionId(streaming);
    brp::diag::FrameTrace out[4];
    std::size_t count = Peer::DrainTelemetry(
        streaming, brp::diag::TelemetryRingId::Take, out, 4);
    Expect(count == 1 && out[0].session_id == first_session,
           "previous-session trace survives session restart");
    Expect(count == 1 && out[0].source_id == 1,
           "previous-session source identity is intact");

    frame.session_id = second_session;
    frame.id = 2;
    Peer::TraceOne(streaming, frame);
    count = Peer::DrainTelemetry(streaming, brp::diag::TelemetryRingId::Take,
                                 out, 4);
    Expect(count == 1 && out[0].session_id == second_session &&
               out[0].source_id == 2,
           "new-session trace is drainable after restart");
    const auto stats =
        Peer::TelemetryStats(streaming, brp::diag::TelemetryRingId::Take);
    Expect(stats.size == 0, "drain leaves the take ring empty");
    Expect(stats.dropped == 0, "the drain test has no overflow");
}

void TestTelemetryTeardownDrain() {
    std::cout << "Telemetry teardown drain\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    Peer::BeginSession(streaming);
    const std::uint64_t sid = Peer::SessionId(streaming);
    Peer::QueueFrame(streaming, false, false, 1, sid);
    Peer::QueueFrame(streaming, true, false, 2, sid);
    Peer::QueueFrame(streaming, false, true, 3, sid);
    streaming.Stop();

    brp::diag::FrameTrace out[8];
    const std::size_t count = Peer::DrainTelemetry(
        streaming, brp::diag::TelemetryRingId::Control, out, 8);
    Expect(count == 3, "teardown records remain drainable after Stop");
    bool intact = true;
    for (std::size_t i = 0; i < count; ++i) {
        intact = intact && out[i].session_id == sid &&
                 out[i].stage ==
                     static_cast<std::uint8_t>(brp::diag::FrameStage::Discard) &&
                 out[i].disposition ==
                     static_cast<std::uint8_t>(
                         brp::diag::FrameDisposition::DiscardedAtTeardown) &&
                 out[i].reason ==
                     static_cast<std::uint8_t>(brp::diag::FrameReason::Teardown);
    }
    Expect(intact,
           "teardown records keep session, stage, disposition and reason");
}

void TestTelemetryQueueResidence() {
    std::cout << "Queue residence timestamps\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    Peer::BeginSession(streaming);
    Peer::SetStartedNow(streaming);
    const std::uint64_t sid = Peer::SessionId(streaming);
    Peer::QueueFrame(streaming, false, false, 1, sid);
    Peer::QueueFrame(streaming, false, false, 2, sid);

    const std::uint64_t freq =
        static_cast<std::uint64_t>(brp::diag::QpcFrequency());
    const std::uint64_t now = brp::diag::QpcNow();
    // Real lifecycle order: decode start <= receive <= convert <= enqueue.
    const std::uint64_t decode_start = now - freq / 200;   // ~5 ms ago
    const std::uint64_t receive_end = now - freq / 250;    // ~4 ms ago
    const std::uint64_t decode_end = now - freq / 333;     // ~3 ms ago
    const std::uint64_t enqueued = now - freq / 500;       // ~2 ms ago
    Peer::SetFrontFrameQpc(streaming, decode_start, receive_end, decode_end,
                           enqueued);

    brp::media::DecodedFrame out;
    Expect(streaming.TakeFrameOrdered(out, 4), "residence take succeeds");
    brp::diag::FrameTrace trace;
    Expect(Peer::PopTakeTrace(streaming, trace), "submitted frame is traced");
    Expect(trace.qpc_decode_start == decode_start &&
               trace.qpc_receive_end == receive_end &&
               trace.qpc_decode_end == decode_end &&
               trace.qpc_enqueued == enqueued,
           "decode, receive, conversion and queue timestamps are preserved");
    Expect(trace.qpc_decode_start <= trace.qpc_receive_end &&
               trace.qpc_receive_end <= trace.qpc_decode_end &&
               trace.qpc_decode_end <= trace.qpc_enqueued &&
               trace.qpc_enqueued <= trace.qpc,
           "timestamps follow decode -> receive -> convert -> enqueue -> take");
    const double wait_from_enqueue =
        brp::diag::QpcDeltaUs(enqueued, trace.qpc);
    const double wait_from_decode =
        brp::diag::QpcDeltaUs(decode_end, trace.qpc);
    Expect(trace.queue_wait_us >= 1500,
           "queue residence is measured from queue insertion");
    Expect(trace.queue_wait_us <= wait_from_enqueue + 100.0,
           "queue residence does not exceed the enqueue-to-take interval");
    Expect(wait_from_decode > trace.queue_wait_us + 500.0,
           "queue residence excludes decode and conversion time");

    Peer::TraceQueued(streaming, out, 1);
    brp::diag::FrameTrace queue_trace;
    Expect(Peer::DrainTelemetry(streaming, brp::diag::TelemetryRingId::Decode,
                                &queue_trace, 1) == 1,
           "queue-insertion trace is drainable from the decode ring");
    Expect(queue_trace.stage ==
               static_cast<std::uint8_t>(brp::diag::FrameStage::Queue),
           "queue trace keeps the queue stage");
    Expect(queue_trace.queue_wait_us == 0,
           "a queue-insertion event has zero queue residence");
}

void TestTelemetryFeedFailurePending() {
    std::cout << "Feed-failure IDR pending\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    int sent = 0;
    Peer::SetIdrSink(streaming, [&sent]() { ++sent; });
    Peer::SetLive(streaming, true);

    Peer::QueueIdrRequest(streaming, brp::diag::FrameReason::FeedFailure);
    Peer::ServiceIdr(streaming, 0);
    Expect(sent == 0 && Peer::IdrPending(streaming),
           "a feed-failure request rejected by backoff stays pending");
    Expect(Peer::PendingIdrReason(streaming) ==
               static_cast<int>(brp::diag::FrameReason::FeedFailure),
           "the original feed-failure reason is preserved");

    Peer::QueueIdrRequest(streaming, brp::diag::FrameReason::QueueOverflow);
    Expect(Peer::PendingIdrReason(streaming) ==
               static_cast<int>(brp::diag::FrameReason::FeedFailure),
           "a later reason cannot replace a pending feed failure");

    Peer::ServiceIdr(streaming, 600);
    Expect(sent == 1 && !Peer::IdrPending(streaming),
           "the eventual request is sent once through the common path");
    const auto stats = streaming.ConsumeStats();
    Expect(stats.idr_feed_failed == 1 && stats.idr_queue_overflow == 0,
           "the eventual request is counted under the original reason");
}

void TestTelemetryVerboseDeferred() {
    std::cout << "Deferred verbose telemetry\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    Peer::BeginSession(streaming);
    brp::media::DecodedFrame frame;
    frame.session_id = Peer::SessionId(streaming);
    frame.id = 1;
    {
        auto lock = Peer::LockFrames(streaming);
        Peer::TraceOne(streaming, frame);
        Expect(Peer::VerbosePending(streaming),
               "TraceFrame defers verbose output while frame_mutex_ is held");
    }
    Peer::FlushVerbose(streaming);
    Expect(!Peer::VerbosePending(streaming),
           "verbose flush consumes the deferred record outside the lock");
}

void TestTelemetryIdrRequestDuringService() {
    std::cout << "IDR request during service\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    int sent = 0;
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool entered = false;
    bool release = false;
    Peer::SetIdrSink(streaming, [&]() {
        std::unique_lock<std::mutex> lock(gate_mutex);
        entered = true;
        gate_cv.notify_all();
        gate_cv.wait(lock, [&]() { return release; });
        ++sent;
    });
    Peer::SetLive(streaming, true);
    Peer::QueueIdrRequest(streaming, brp::diag::FrameReason::FeedFailure);

    std::thread service([&]() { Peer::ServiceIdr(streaming, 1000); });
    {
        std::unique_lock<std::mutex> lock(gate_mutex);
        gate_cv.wait(lock, [&]() { return entered; });
    }
    Peer::QueueIdrRequest(streaming, brp::diag::FrameReason::QueueOverflow);
    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        release = true;
    }
    gate_cv.notify_all();
    service.join();

    Expect(sent == 1, "the in-flight request is sent once");
    Expect(Peer::IdrPending(streaming) &&
               Peer::PendingIdrReason(streaming) ==
                   static_cast<int>(brp::diag::FrameReason::QueueOverflow),
           "a request queued during service survives the clear path");
    Peer::ServiceIdr(streaming, 2000);
    Expect(sent == 2 && !Peer::IdrPending(streaming),
           "the queued request is sent on the next service tick");
    const auto stats = streaming.ConsumeStats();
    Expect(stats.idr_feed_failed == 1 && stats.idr_queue_overflow == 1,
           "both requests are counted under their own reasons");
}

void TestTelemetryIdrConcurrentService() {
    std::cout << "IDR concurrent service\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    int sent = 0;
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool entered = false;
    bool release = false;
    Peer::SetIdrSink(streaming, [&]() {
        std::unique_lock<std::mutex> lock(gate_mutex);
        entered = true;
        gate_cv.notify_all();
        gate_cv.wait(lock, [&]() { return release; });
        ++sent;
    });
    Peer::SetLive(streaming, true);
    Peer::QueueIdrRequest(streaming, brp::diag::FrameReason::FeedFailure);

    std::thread service([&]() { Peer::ServiceIdr(streaming, 1000); });
    {
        std::unique_lock<std::mutex> lock(gate_mutex);
        gate_cv.wait(lock, [&]() { return entered; });
    }
    Expect(Peer::IdrServicing(streaming),
           "the first service owns the in-flight state");
    Peer::ServiceIdr(streaming, 1000);
    Expect(sent == 0, "a second service cannot send while one is in flight");
    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        release = true;
    }
    gate_cv.notify_all();
    service.join();
    Expect(sent == 1 && !Peer::IdrPending(streaming),
           "the single in-flight request is completed once");
}

void TestTelemetryIdrResetDuringService() {
    std::cout << "IDR reset during service\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    int sent = 0;
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool entered = false;
    bool release = false;
    Peer::SetIdrSink(streaming, [&]() {
        std::unique_lock<std::mutex> lock(gate_mutex);
        entered = true;
        gate_cv.notify_all();
        gate_cv.wait(lock, [&]() { return release; });
        ++sent;
    });
    Peer::SetLive(streaming, true);
    Peer::QueueIdrRequest(streaming, brp::diag::FrameReason::FeedFailure);

    std::thread service([&]() { Peer::ServiceIdr(streaming, 1000); });
    {
        std::unique_lock<std::mutex> lock(gate_mutex);
        gate_cv.wait(lock, [&]() { return entered; });
    }
    Peer::ResetIdrState(streaming);
    Peer::QueueIdrRequest(streaming, brp::diag::FrameReason::QueueOverflow);
    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        release = true;
    }
    gate_cv.notify_all();
    service.join();

    Expect(sent == 1, "the request that was already in flight completes");
    Expect(Peer::IdrPending(streaming) &&
               Peer::PendingIdrReason(streaming) ==
                   static_cast<int>(brp::diag::FrameReason::QueueOverflow),
           "a reset during service does not resurrect the old pending state");
    Peer::ServiceIdr(streaming, 2000);
    Expect(sent == 2 && !Peer::IdrPending(streaming),
           "the post-reset request is still serviceable");
}

void TestTelemetryNoteLossLocking() {
    std::cout << "NoteLoss locking\n";
    brp::session::Streaming streaming;
    using Peer = brp::session::StreamingTestPeer;
    Peer::SetStartedNow(streaming);
    std::atomic<bool> entered{false};
    std::atomic<bool> done{false};
    {
        auto lock = Peer::LockFrames(streaming);
        std::thread worker([&]() {
            entered.store(true);
            Peer::NoteLoss(streaming);
            done.store(true);
        });
        for (int i = 0; i < 100 && !entered.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        Expect(entered.load(), "the loss thread reached NoteLoss");
        Expect(!done.load(), "NoteLoss waits while the frame mutex is held");
        lock.unlock();
        worker.join();
    }
    Expect(done.load(), "NoteLoss completes after the mutex is released");
    Expect(Peer::LastDrop(streaming) == Peer::LastRecovery(streaming),
           "loss and recovery timestamps update under one lock");
}

}  // namespace

void TestSessionCountersReset(const fs::path& root) {
    std::cout << "Session counter reset\n";
    const Paths paths = PathsFor(root, "session-counter-reset");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.61", "reset", "PS5 Reset")).ok(),
           "select console");
    Expect(PairThroughPoll(service, Credentials(60)), "pair console");
    brp::next::StreamingServiceTestPeer::SetHostProbe(
        service, [](const std::string&, int) { return true; });
    brp::next::StreamingServiceTestPeer::SetStartSession(
        service, [](const brp::session::Profile&, int, int, int, std::string&) {
            return true;
        });
    brp::next::StreamingServiceTestPeer::SetSessionCounters(service, 91, 7, 5, 79, 8);
    brp::next::ConsoleSettings settings;
    Expect(service.Connect(settings).ok(), "connect request is accepted");
    brp::next::StreamingServiceTestPeer::WaitConnect(service);
    const auto snapshot = service.Snapshot();
    Expect(snapshot.queue3_events == 0, "session q3 events reset on connect");
    Expect(snapshot.queue3_fresh_drops == 0, "session q3 fresh reset on connect");
    Expect(snapshot.queue3_stale_drops == 0, "session q3 stale reset on connect");
    Expect(snapshot.queue3_duplicate_drops == 0, "session q3 duplicate reset on connect");
    Expect(snapshot.queue_pressure_peak == 0, "session q3 peak reset on connect");
}

void TestTransportStallWatchdog(const fs::path& root) {
    std::cout << "Transport stall watchdog\n";
    const Paths paths = PathsFor(root, "transport-stall");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    auto& streaming =
        brp::next::StreamingServiceTestPeer::StreamingForTest(service);
    int idr_requests = 0;
    brp::session::StreamingTestPeer::SetIdrSink(
        streaming, [&idr_requests]() { ++idr_requests; });
    brp::session::StreamingTestPeer::SetLive(streaming, true);
    brp::session::StreamingTestPeer::SetState(
        streaming, brp::session::StreamState::Streaming);
    brp::session::StreamingTestPeer::SetFrameCount(streaming, 1);
    brp::session::StreamingTestPeer::SetVideoPacketAgeMs(streaming, 3000);

    auto now = std::make_shared<std::chrono::steady_clock::time_point>(
        std::chrono::steady_clock::now());
    brp::next::StreamingServiceTestPeer::SetNow(
        service, [now]() { return *now; });

    service.Poll();
    Expect(idr_requests == 1, "a stalled packet path requests one IDR");
    Expect(service.Snapshot().state == "streaming",
           "the initial stall does not fail the session");

    service.Poll();
    Expect(idr_requests == 1, "the same stall episode does not repeat the IDR");

    brp::session::StreamingTestPeer::SetVideoPacketNow(streaming);
    *now += std::chrono::milliseconds(200);
    service.Poll();
    Expect(idr_requests == 1, "packets resuming before the timeout do not re-request");
    Expect(service.Snapshot().state == "streaming", "the session recovers in place");

    brp::session::StreamingTestPeer::ResetIdrForTest(streaming);
    brp::session::StreamingTestPeer::SetVideoPacketAgeMs(streaming, 3000);
    *now += std::chrono::seconds(1);
    service.Poll();
    Expect(idr_requests == 2, "a later stall gets a fresh single IDR");

    *now += std::chrono::seconds(5);
    service.Poll();
    const auto failed = service.Snapshot();
    Expect(failed.state == "failed", "an unrecovered packet stall becomes terminal");
    Expect(failed.failure == "transport_lost", "the failure is transport_lost");
    Expect(failed.auto_retry, "transport loss is eligible for auto-reconnect");
    Expect(brp::session::StreamingTestPeer::State(streaming) ==
               brp::session::StreamState::Idle,
           "terminal transport loss stops the old session");
    Expect(service.QueueDepth() == 0, "terminal transport loss clears queued frames");

    const int before = idr_requests;
    service.Poll();
    Expect(idr_requests == before, "a failed session does not keep requesting IDRs");
}

void TestFirstFrameTimeout(const fs::path& root) {
    std::cout << "First-frame timeout\n";
    const Paths paths = PathsFor(root, "first-frame-timeout");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    auto& streaming =
        brp::next::StreamingServiceTestPeer::StreamingForTest(service);
    brp::session::StreamingTestPeer::SetLive(streaming, true);
    brp::session::StreamingTestPeer::SetState(
        streaming, brp::session::StreamState::Connecting);
    brp::session::StreamingTestPeer::SetFrameCount(streaming, 0);

    auto now = std::make_shared<std::chrono::steady_clock::time_point>(
        std::chrono::steady_clock::now());
    brp::next::StreamingServiceTestPeer::SetNow(
        service, [now]() { return *now; });

    service.Poll();
    Expect(service.Snapshot().state == "connecting",
           "Connecting arms the first-frame deadline without failing immediately");
    *now += std::chrono::seconds(9);
    service.Poll();
    Expect(service.Snapshot().state == "connecting",
           "a nine-second start wait is still allowed");
    *now += std::chrono::seconds(2);
    service.Poll();
    const auto failed = service.Snapshot();
    Expect(failed.state == "failed", "no decoded frame times out the attempt");
    Expect(failed.failure == "first_frame_timeout",
           "the first-frame timeout has a distinct failure kind");
    Expect(failed.auto_retry, "first-frame timeout can auto-retry");
    Expect(brp::session::StreamingTestPeer::State(streaming) ==
               brp::session::StreamState::Idle,
           "first-frame timeout stops the old session");
}

void TestFailedStateCannotBeRegressed() {
    std::cout << "Failed state transition protection\n";
    brp::session::Streaming streaming;
    brp::session::StreamingTestPeer::SetLive(streaming, true);
    brp::session::StreamingTestPeer::SetState(
        streaming, brp::session::StreamState::Failed);
    Expect(!brp::session::StreamingTestPeer::TryEnterStreaming(streaming),
           "a queued decode frame cannot enter Streaming from Failed");
    Expect(brp::session::StreamingTestPeer::State(streaming) ==
               brp::session::StreamState::Failed,
           "Failed remains Failed");

    brp::session::StreamingTestPeer::SetState(
        streaming, brp::session::StreamState::Connecting);
    Expect(brp::session::StreamingTestPeer::TryEnterStreaming(streaming),
           "Connecting can enter Streaming while live");
    Expect(brp::session::StreamingTestPeer::State(streaming) ==
               brp::session::StreamState::Streaming,
           "the live transition reaches Streaming");

    brp::session::StreamingTestPeer::SetState(
        streaming, brp::session::StreamState::Failed);
    Expect(!brp::session::StreamingTestPeer::TryEnterStreaming(streaming),
           "a later decode result cannot revive Failed");
}

void TestStaleCallbacksCannotReviveSession() {
    std::cout << "Session callback generation\n";
    brp::session::Streaming streaming;
    brp::session::StreamingTestPeer::SetLive(streaming, true);
    brp::session::StreamingTestPeer::SetState(
        streaming, brp::session::StreamState::Streaming);
    brp::session::StreamingTestPeer::SetVideoRun(streaming, true);
    const std::uint64_t generation =
        brp::session::StreamingTestPeer::CallbackGeneration(streaming);

    std::uint8_t packet[8] = {};
    brp::session::StreamingTestPeer::DeliverVideo(
        streaming, generation + 1, packet, sizeof(packet));
    Expect(brp::session::StreamingTestPeer::VideoQueueDepth(streaming) == 0,
           "an old-session video callback is dropped");
    brp::session::StreamingTestPeer::DeliverVideo(
        streaming, generation, packet, sizeof(packet));
    Expect(brp::session::StreamingTestPeer::VideoQueueDepth(streaming) == 1,
           "the current-session video callback is accepted");

    brp::session::StreamingTestPeer::DeliverQuit(streaming, generation + 1);
    Expect(brp::session::StreamingTestPeer::State(streaming) ==
               brp::session::StreamState::Streaming,
           "an old-session quit event cannot fail the current session");
    brp::session::StreamingTestPeer::DeliverQuit(streaming, generation);
    Expect(brp::session::StreamingTestPeer::State(streaming) ==
               brp::session::StreamState::Failed,
           "the current-session quit event is still honoured");
}

void TestFailedSessionTeardown(const fs::path& root) {
    std::cout << "Failed-session teardown\n";
    const Paths paths = PathsFor(root, "failed-teardown");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    auto& streaming =
        brp::next::StreamingServiceTestPeer::StreamingForTest(service);
    brp::next::StreamingServiceTestPeer::SetConnectOperation(service, 1);
    brp::session::StreamingTestPeer::SetLive(streaming, true);
    brp::session::StreamingTestPeer::SetFailure(
        streaming, "Session ended: deterministic teardown test");
    brp::session::StreamingTestPeer::AddFrame(streaming, false);
    service.Poll();
    const auto failed = service.Snapshot();
    Expect(failed.state == "failed", "a failed session is reported as failed");
    Expect(failed.auto_retry, "a terminal session failure remains retryable");
    Expect(brp::session::StreamingTestPeer::State(streaming) ==
               brp::session::StreamState::Idle,
           "failure teardown stops the old session without user disconnect");
    Expect(service.QueueDepth() == 0, "failure teardown clears stale decoded frames");

    service.Poll();
    Expect(service.Snapshot().state == "failed",
           "a failed snapshot remains stable while the retry is scheduled");
    Expect(brp::session::StreamingTestPeer::State(streaming) ==
               brp::session::StreamState::Idle,
           "a repeated Poll cannot resurrect the failed session");

    for (int attempt = 0; attempt < 3; ++attempt) {
        brp::next::StreamingServiceTestPeer::SetConnectOperation(
            service, static_cast<std::uint64_t>(attempt + 2));
        brp::session::StreamingTestPeer::SetFailure(
            streaming, "Session ended: retry exhaustion " +
                           std::to_string(attempt));
        service.Poll();
        Expect(brp::session::StreamingTestPeer::State(streaming) ==
                   brp::session::StreamState::Idle,
               "each exhausted retry leaves no active old session");
    }
    service.Disconnect();
}

void TestCleanReconnectAfterFailure(const fs::path& root) {
    std::cout << "Clean reconnect after failure\n";
    const Paths paths = PathsFor(root, "clean-reconnect");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.64", "reconnect",
                                        "PS5 Reconnect"))
               .ok(),
           "select console");
    Expect(PairThroughPoll(service, Credentials(64)), "pair console");
    auto& streaming =
        brp::next::StreamingServiceTestPeer::StreamingForTest(service);
    brp::next::StreamingServiceTestPeer::SetHostProbe(
        service, [](const std::string&, int) { return true; });
    brp::next::StreamingServiceTestPeer::SetStartSession(
        service,
        [&streaming](const brp::session::Profile&, int, int, int,
                     std::string&) {
            brp::session::StreamingTestPeer::BeginSession(streaming);
            brp::session::StreamingTestPeer::SetState(
                streaming, brp::session::StreamState::Connecting);
            brp::session::StreamingTestPeer::SetLive(streaming, true);
            brp::session::StreamingTestPeer::SetFrameCount(streaming, 0);
            return true;
        });

    brp::next::ConsoleSettings settings;
    Expect(service.Connect(settings).ok(),
           "the first reconnect attempt is accepted");
    brp::next::StreamingServiceTestPeer::WaitConnect(service);
    const std::uint64_t first_session = service.Snapshot().session_id;
    Expect(service.Snapshot().state == "connecting",
           "the new session starts in Connecting");

    brp::next::StreamingServiceTestPeer::SetSessionFailure(
        service, "Session ended: clean reconnect test");
    service.Poll();
    Expect(service.Snapshot().state == "failed",
           "the simulated session failure is reported");
    Expect(brp::session::StreamingTestPeer::State(streaming) ==
               brp::session::StreamState::Idle,
           "failure leaves the old session stopped");
    brp::session::StreamingTestPeer::AddFrame(streaming, false);

    Expect(service.Connect(settings).ok(),
           "reconnect is accepted after failure teardown");
    brp::next::StreamingServiceTestPeer::WaitConnect(service);
    const auto reconnected = service.Snapshot();
    Expect(reconnected.state == "connecting",
           "the retry starts from Connecting, not a stale state");
    Expect(reconnected.session_id != first_session,
           "the retry has a fresh session id");
    Expect(reconnected.failure.empty(),
           "the retry starts without a stale failure");
    Expect(!reconnected.auto_retry && !reconnected.retry_eligible,
           "the retry starts with clean retry state");
    Expect(service.QueueDepth() == 0, "the retry starts with no stale frames");

    brp::session::StreamingTestPeer::SetFrameCount(streaming, 1);
    brp::session::StreamingTestPeer::SetVideoPacketNow(streaming);
    brp::session::StreamingTestPeer::SetState(
        streaming, brp::session::StreamState::Streaming);
    service.Poll();
    Expect(service.Snapshot().state == "streaming",
           "the first frame completes the clean reconnect");
    service.Disconnect();
    Expect(service.Snapshot().state == "idle", "disconnect returns to idle");
}

void TestAsyncBusyFailure(const fs::path& root) {
    std::cout << "Async busy-console failure\n";
    const Paths paths = PathsFor(root, "async-busy");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.62", "busy", "PS5 Busy")).ok(),
           "select console");
    Expect(PairThroughPoll(service, Credentials(62)), "pair console");
    brp::next::StreamingServiceTestPeer::SetHostProbe(
        service, [](const std::string&, int) { return true; });
    brp::next::StreamingServiceTestPeer::SetStartSession(
        service, [](const brp::session::Profile&, int, int, int, std::string&) {
            return true;
        });
    brp::next::ConsoleSettings settings;
    Expect(service.Connect(settings).ok(), "connect request is accepted");
    brp::next::StreamingServiceTestPeer::WaitConnect(service);
    brp::next::StreamingServiceTestPeer::SetSessionFailure(
        service, "Session ended: Remote Play on Console is already in use");
    service.Poll();
    const auto snapshot = service.Snapshot();
    Expect(snapshot.state == "failed", "async IN_USE is reported as failed");
    Expect(snapshot.failure == "in_use", "async IN_USE has a stable failure kind");
    Expect(snapshot.retry_eligible, "async IN_USE allows a manual retry");
    Expect(!snapshot.auto_retry, "async IN_USE is not auto-retried");
    Expect(!snapshot.retry_hint.empty(), "async IN_USE exposes an actionable hint");
    service.Disconnect();
    const auto after = service.Snapshot();
    Expect(!after.retry_eligible && after.failure.empty(),
           "disconnect clears retry state");
}

void TestConnectWhileStarting(const fs::path& root) {
    std::cout << "Connect while starting is rejected\n";
    const Paths paths = PathsFor(root, "connect-starting");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.63", "starting", "PS5 Starting")).ok(),
           "select console");
    Expect(PairThroughPoll(service, Credentials(63)), "pair console");
    brp::next::StreamingServiceTestPeer::SetConnecting(service, true);
    brp::next::ConsoleSettings settings;
    const auto status = service.Connect(settings);
    Expect(!status.ok(), "second connect is rejected while worker is starting");
    Expect(status.message() == "session is already active",
           "second connect reports the active-session reason");
    brp::next::StreamingServiceTestPeer::SetConnecting(service, false);
}

void TestDiscardQueuedFrames() {
    std::cout << "Startup drain exclusion\n";
    brp::session::Streaming streaming;
    brp::session::StreamingTestPeer::SetCounters(streaming, 7, 4, 3, 2);
    brp::session::StreamingTestPeer::AddFrame(streaming, false);
    brp::session::StreamingTestPeer::AddFrame(streaming, true);
    brp::session::StreamingTestPeer::AddFrame(streaming, false);
    Expect(streaming.queue_depth() == 3, "pre-watch queue is populated");
    const std::uint64_t received = streaming.UniqueReceived();
    const std::uint64_t submitted = streaming.UniqueSubmitted();
    const std::uint64_t unique_drops = streaming.UniqueDrops();
    const int duplicates = streaming.DuplicateDrops();
    streaming.DiscardQueuedFrames();
    Expect(streaming.queue_depth() == 0, "pre-watch queue is discarded");
    Expect(streaming.UniqueDiscarded() == 2,
           "discard counts unique pre-watch frames separately");
    Expect(streaming.UniqueReceived() == received,
           "discard does not change unique-received totals");
    Expect(streaming.UniqueSubmitted() == submitted,
           "discard does not change unique-submitted totals");
    Expect(streaming.UniqueDrops() == unique_drops,
           "discard does not create unique rejects");
    Expect(streaming.DuplicateDrops() == duplicates,
           "discard does not create duplicate drops");
    streaming.DiscardQueuedFrames();
    Expect(streaming.queue_depth() == 0, "empty discard is idempotent");
}

int main() {
#ifdef _WIN32
    // Exercise the opt-in bounded trace path in this process. It is bounded
    // and silent unless verbose output is also requested.
    _putenv_s("BRP_FRAME_TRACE", "1");
    _putenv_s("BRP_FRAME_TRACE_VERBOSE", "1");
#endif
    const auto root = TempRoot();
    std::cout << "Veyla StreamingService profile transaction tests\n";
    TestT01EmptyProfile(root);
    TestT02SuccessfulSelection(root);
    TestT03FailedPersistence(root);
    TestT04PairingFailure(root);
    TestPairingFailureThroughPoll(root);
    TestT05PairingSuccess(root);
    TestT06PairingPersistenceFailure(root);
    TestT07RestartReload(root);
    TestT08PsnCompletion(root);
    TestT09PsnPersistenceFailure(root);
    TestT10TargetChangeClearsCredentials(root);
    TestT11SameTargetChangedIp(root);
    TestT12SelectionWhileConnecting(root);
    TestT13PairingRace(root);
    TestT14LegacyMigration(root);
    TestT15IncompleteProfile(root);
    TestManualHostOverride(root);
    TestMissingTargetIdentity(root);
    TestConnectUsesAuthoritativeHost(root);
    TestConnectWithoutCredentials(root);
    TestConnectResultAndStaleMessage(root);
    TestSettingsApplyFeedback(root);
    TestSavePreservesPreviousProfile(root);
    TestManualAddressOverrideSetting();
    TestTransportRecoveryCounters();
    TestTransportStallWatchdog(root);
    TestFirstFrameTimeout(root);
    TestFailedStateCannotBeRegressed();
    TestStaleCallbacksCannotReviveSession();
    TestFailedSessionTeardown(root);
    TestCleanReconnectAfterFailure(root);
    TestSessionCountersReset(root);
    TestAsyncBusyFailure(root);
    TestConnectWhileStarting(root);
    TestDiscardQueuedFrames();
    TestTelemetrySessionEpoch();
    TestTelemetryDispositions();
    TestTelemetryFreshStaleDrops();
    TestTelemetryQueuePressureSequence();
    TestTelemetryQueueDepthLive();
    TestTelemetryTakeTrace();
    TestTelemetryTeardownAccounting();
    TestTelemetryIdrReasons();
    TestTelemetryTraceCost();
    TestTelemetryDrainAcrossSessions();
    TestTelemetryTeardownDrain();
    TestTelemetryQueueResidence();
    TestTelemetryFeedFailurePending();
    TestTelemetryVerboseDeferred();
    TestTelemetryIdrRequestDuringService();
    TestTelemetryIdrConcurrentService();
    TestTelemetryIdrResetDuringService();
    TestTelemetryNoteLossLocking();

    std::error_code ec;
    fs::remove_all(root, ec);
    std::cout << (g_failures == 0 ? std::string("ALL PASS")
                                  : "FAILURES: " + std::to_string(g_failures))
              << "\n";
    return g_failures == 0 ? 0 : 1;
}
