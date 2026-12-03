#pragma once

#include "core/interfaces.h"
#include "core/models.h"
#include "media/decoder.h"
#include "session/pairing.h"
#include "session/profile.h"
#include "session/psn_auth.h"
#include "session/streaming.h"

namespace brp::audio {
class Engine;
}

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace brp::next {

// Real PS5 session boundary for the new application. It wraps the proven
// chiaki-ng code; no protocol logic is reimplemented here.
class StreamingService final : public IStreamingService {
public:
    StreamingService(std::filesystem::path next_profile,
                     std::filesystem::path legacy_profile);
    ~StreamingService();

    StreamingService(const StreamingService&) = delete;
    StreamingService& operator=(const StreamingService&) = delete;

    Status Load();
    // True only when the active profile is backed by a successful load or a
    // successful transactional save. Pairing is checked separately.
    bool profile_committed() const;
    bool ConnectReady() const;

    void SetStreamSettings(const StreamingSettings& settings);
    Status Connect(const ConsoleSettings& console) override;
    void Disconnect() override;
    StreamSnapshot Snapshot() const override;
    // Periodic stalls with a clean link produce one actionable hint for the
    // shell; the shell shows it once as a toast.
    bool TakeLinkAdvice(std::string& text);
    Status Pair(std::uint32_t pin) override;
    Status StartDiscovery() override;
    std::vector<ConsoleCandidate> Discovered() const override;
    bool HasCredentials() const override;
    void Poll() override;

    Status SetConsole(const ConsoleCandidate& candidate);
    // Explicit manual host override. This changes only the connection host;
    // the selected console identity and credentials stay authoritative.
    Status SetManualHost(std::string host);
    Status ClearManualHost();
    std::string ActiveHost() const;
    // Read-only mirror for UI settings. It is derived from the committed
    // profile and never feeds back into console selection.
    ConsoleSettings ConsoleMirror() const;
    Status SaveProfile();
    Status OpenPsnLogin(std::string& detail);
    Status CompletePsnLogin(const std::string& redirect, std::string& detail);
    session::Profile Profile() const;
    std::string ProfilePath() const { return next_path_.string(); }

    // Media and input surface used by the Watch view.
    void SetAudio(brp::audio::Engine* engine);
    // Optional shared D3D11 device for zero-copy presentation, and whether the
    // AI path needs CPU RGBA this frame.
    void SetExternalDevice(void* device, void* context) {
        streaming_.SetExternalDevice(device, context);
    }
    void SetBufferFloor(int floor) { streaming_.SetBufferFloor(floor); }
    media::CpuFramePoolStats CpuPoolStats() const { return streaming_.CpuPoolStats(); }
    std::uint64_t UniqueDrops() const { return streaming_.UniqueDrops(); }
    std::uint64_t UniqueReceived() const { return streaming_.UniqueReceived(); }
    std::uint64_t UniqueSubmitted() const { return streaming_.UniqueSubmitted(); }
    double UniqueIntervalMs() const { return streaming_.UniqueIntervalMs(); }
    int DuplicateDrops() const { return streaming_.DuplicateDrops(); }
    void SetCpuPixels(bool cpu) { streaming_.SetCpuPixels(cpu); }
    bool SharedDecodeDevice() const { return streaming_.shared_device(); }
    void SetMotionEnabled(bool enabled);
    bool TakeFrame(media::DecodedFrame& out, int buffer, bool paced,
                   session::QueuePressureSample* pressure = nullptr);
    bool TakeNewestFrame(media::DecodedFrame& out);
    bool TakeFrameOrdered(media::DecodedFrame& out, int max_queue,
                          session::QueuePressureSample* pressure = nullptr);
    void DiscardQueuedFrames() { streaming_.DiscardQueuedFrames(); }
    // Caller-drained diagnostics: no production consumer, trace export, or UI
    // wiring exists. The caller owns the output buffer and is the sole logical
    // consumer. Poll often enough to keep the 256-record rings from overflowing;
    // concurrent calls are serialized by the ring, but one owner is still
    // recommended for stable export. No allocation is performed by the drain.
    std::size_t DrainFrameTelemetry(brp::diag::TelemetryRingId ring,
                                    brp::diag::FrameTrace* out,
                                    std::size_t max) {
        return streaming_.DrainTelemetry(ring, out, max);
    }
    brp::diag::TelemetryRingStats FrameTelemetryStats(
        brp::diag::TelemetryRingId ring) const {
        return streaming_.TelemetryStats(ring);
    }
    std::uint64_t UniqueDiscarded() const { return streaming_.UniqueDiscarded(); }
    bool WaitForFrame(int timeout_ms);
    int QueueDepth();
    int BufferTarget() const;
    void SendController(const brp::PadState& state);
    brp::PadConsoleFeedback Feedback() const;
    bool TakeHaptics(std::uint16_t& left, std::uint16_t& right);
    bool Connected() const;
    // Console + encode + network + decode loop measured from a controller change
    // to the first decoded frame (0 until a change has been seen).
    double InputResponseMs() const { return streaming_.input_response_ms(); }
    double InputResponseAvgMs() const { return streaming_.input_response_avg_ms(); }

private:
    friend struct StreamingServiceTestPeer;

    void JoinConnect();
    void JoinDiscovery();
    void UpdateStats();

    // All profile writes go through this transaction. The caller must hold
    // mutex_. The active profile is replaced only after persistence succeeds.
    Status CommitProfileLocked(session::Profile next);
    Status CommitPairingResultLocked(const session::Credentials& credentials,
                                     const std::string& pairing_target_id);
    Status CommitPsnLocked(std::string account_id, std::string numeric_id);
    bool CanConnectLocked() const;
    std::string ConsoleIdentityLocked() const;
    std::string ActiveHostLocked() const;
    static bool SessionBlocksConsoleChange(session::StreamState state,
                                           bool connecting);
    bool SessionBlocksConsoleChangeLocked() const;
    // All user-facing progress/result writes go through these helpers while
    // mutex_ is held. The sequence is the ordering key the shell uses; the
    // connect generation is checked before an asynchronous worker may publish
    // its result, so an old attempt can never overwrite a newer operation.
    void SetMessageLocked(std::string text, const char* kind);
    void SetFailureLocked(std::string text, std::string failure, bool auto_retry);
    void SetPairingMessageLocked(std::string text, const char* kind);
    bool ConnectCurrentLocked(std::uint64_t operation) const;
    std::uint64_t BeginConnectLocked();
    void CancelConnectLocked();
    std::chrono::steady_clock::time_point Now() const;
    // A failed session is stopped before a console/profile mutation so the old
    // transport, decoder and console reservation cannot survive the change.
    void StopFailedSession();

    mutable std::mutex mutex_;
    session::Profile profile_;
    session::Streaming streaming_;
    StreamingSettings stream_options_{};
    std::unique_ptr<session::IPairing> pairing_;
    // Seams used by deterministic tests; production installs the real
    // chiaki/network implementations in the constructor.
    std::function<bool(const std::string&, int)> host_probe_;
    std::function<bool(const session::Profile&, int, int, int, std::string&)>
        start_session_;
    std::function<bool(const std::string&, session::PsnAccount&, std::string&)>
        psn_complete_;
    // Deterministic time source for the two recovery deadlines. Production
    // leaves it empty and uses steady_clock.
    std::function<std::chrono::steady_clock::time_point()> now_fn_;
    std::thread connect_thread_;
    std::thread discovery_thread_;
    std::atomic<bool> connecting_{false};
    std::atomic<bool> discovering_{false};
    std::vector<ConsoleCandidate> discovered_;
    std::uint64_t operation_seq_ = 0;
    std::uint64_t connect_op_ = 0;
    std::uint64_t message_seq_ = 0;
    std::string message_;
    std::string message_kind_ = "progress";
    std::chrono::steady_clock::time_point message_at_{};
    std::uint64_t pairing_op_ = 0;
    std::uint64_t pairing_seq_ = 0;
    std::string pairing_message_;
    std::string pairing_kind_ = "progress";
    std::chrono::steady_clock::time_point pairing_at_{};
    bool retry_eligible_ = false;
    bool auto_retry_ = false;
    std::string failure_;
    std::string last_session_failure_;
    std::string retry_hint_;
    session::Streaming::StreamStats stats_{};
    std::chrono::steady_clock::time_point last_stats_{};
    // Session totals: the disconnect summary is the quickest way to see what a
    // whole run looked like without reading every second.
    double session_seconds_ = 0.0;
    long long session_frames_ = 0;
    long long session_lost_ = 0;
    long long session_drops_ = 0;
    long long session_encoded_drops_ = 0;
    long long session_idr_ = 0;
    int session_encoded_peak_ = 0;
    long long session_stale_drops_ = 0;
    long long session_fresh_drops_ = 0;
    long long session_q3_events_ = 0;
    long long session_q3_fresh_ = 0;
    long long session_q3_stale_ = 0;
    long long session_q3_duplicate_ = 0;
    int session_q3_peak_ = 0;
    int session_dq_peak_ = 0;
    double session_kbps_sum_ = 0.0;
    int session_fps_min_ = 0;
    int session_fps_max_ = 0;
    int session_fps_samples_ = 0;
    std::atomic<int> session_stalls_{0};
    int stall_count_ = 0;
    std::chrono::steady_clock::time_point first_stall_{};
    // Recovery deadlines. first_frame_started_at_ is armed when Poll first
    // observes Connecting; transport_stall_started_at_ is armed when the
    // packet-age watchdog sees a complete video-packet stall.
    std::chrono::steady_clock::time_point first_frame_started_at_{};
    std::chrono::steady_clock::time_point transport_stall_started_at_{};
    std::chrono::steady_clock::time_point transport_stall_requested_at_{};
    bool transport_stall_active_ = false;
    bool transport_stall_idr_sent_ = false;
    std::string advice_;
    // Drop/stutter warnings are throttled so a bad second does not fill the log.
    std::chrono::steady_clock::time_point last_warn_{};
    std::filesystem::path next_path_;
    std::filesystem::path legacy_path_;
    // The profile identity that was current when Pair() started. A delayed
    // result for a different identity must never be committed.
    std::string pairing_target_id_;
    bool profile_committed_ = false;
};

}  // namespace brp::next
