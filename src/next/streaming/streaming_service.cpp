#include "streaming/streaming_service.h"

#include "diagnostics/log.h"
#include "session/discovery.h"
#include "session/psn_auth.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cstdio>
#include <limits>
#include <system_error>
#include <thread>

namespace brp::next {
namespace {
// A 2 s gap at 30/60 fps is a complete video-path stall, not a normal frame
// gap. The first keyframe request is sent at this point; if the video path is
// still dead after the recovery window, the session is failed and the normal
// auto-reconnect state machine takes over.
constexpr auto kTransportStallProbe = std::chrono::milliseconds(2000);
constexpr auto kTransportStallFailure = std::chrono::milliseconds(5000);
constexpr auto kFirstFrameTimeout = std::chrono::seconds(10);
constexpr std::uint64_t kNoVideoPacket = std::numeric_limits<std::uint64_t>::max();

bool IsConsoleBusyError(const std::string& error) {
    return error.find("already in use") != std::string::npos ||
           error.find("is in use") != std::string::npos;
}

const char* StateName(session::StreamState state) {
    switch (state) {
        case session::StreamState::Idle: return "idle";
        case session::StreamState::Connecting: return "connecting";
        case session::StreamState::Streaming: return "streaming";
        case session::StreamState::Failed: return "failed";
    }
    return "idle";
}

bool HostReachable(const std::string& host, int port) {
    WSADATA data{};
    if (::WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        return false;
    }
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* results = nullptr;
    const std::string service = std::to_string(port);
    bool reachable = false;
    if (::getaddrinfo(host.c_str(), service.c_str(), &hints, &results) == 0) {
        for (addrinfo* entry = results; entry && !reachable; entry = entry->ai_next) {
            SOCKET socket = ::socket(entry->ai_family, entry->ai_socktype,
                                     entry->ai_protocol);
            if (socket == INVALID_SOCKET) {
                continue;
            }
            u_long nonblocking = 1;
            ::ioctlsocket(socket, FIONBIO, &nonblocking);
            const int result =
                ::connect(socket, entry->ai_addr, static_cast<int>(entry->ai_addrlen));
            if (result == 0) {
                reachable = true;
            } else if (::WSAGetLastError() == WSAEWOULDBLOCK) {
                fd_set writable;
                FD_ZERO(&writable);
                FD_SET(socket, &writable);
                timeval timeout{};
                timeout.tv_usec = 400000;
                if (::select(0, nullptr, &writable, nullptr, &timeout) > 0) {
                    int error = 0;
                    int size = sizeof(error);
                    if (::getsockopt(socket, SOL_SOCKET, SO_ERROR,
                                     reinterpret_cast<char*>(&error), &size) == 0 &&
                        error == 0) {
                        reachable = true;
                    }
                }
            }
            ::closesocket(socket);
        }
        ::freeaddrinfo(results);
    }
    ::WSACleanup();
    return reachable;
}

std::string ConsoleIdentity(const session::Profile& profile) {
    return profile.target_id.empty() ? profile.host : profile.target_id;
}

bool SameConsoleIdentity(const session::Profile& profile,
                         const ConsoleCandidate& candidate) {
    // Target-bound credentials may be reused only when both sides expose the
    // same stable console ID. Address equality alone is not sufficient: a
    // different console can appear at the same address, and manual/legacy
    // entries may have no ID at all. Explicit manual-host changes use a
    // separate API that preserves the selected identity.
    return !candidate.target_id.empty() && !profile.target_id.empty() &&
           candidate.target_id == profile.target_id;
}

}  // namespace

StreamingService::StreamingService(std::filesystem::path next_profile,
                                   std::filesystem::path legacy_profile)
    : next_path_(std::move(next_profile)), legacy_path_(std::move(legacy_profile)) {
    pairing_ = std::make_unique<session::Pairing>();
    host_probe_ = [](const std::string& host, int port) {
        return HostReachable(host, port);
    };
    psn_complete_ = [](const std::string& redirect, session::PsnAccount& out,
                       std::string& detail) {
        return session::PsnCompleteLogin(redirect, out, detail);
    };
    start_session_ = [this](const session::Profile& profile, int width, int height,
                            int bitrate, std::string& error) {
        return streaming_.Start(profile, width, height, bitrate, error);
    };
}

StreamingService::~StreamingService() {
    Disconnect();
    JoinDiscovery();
}

void StreamingService::SetMessageLocked(std::string text, const char* kind) {
    const std::string next_kind = kind == nullptr ? "progress" : kind;
    if (message_ == text && message_kind_ == next_kind) {
        return;
    }
    message_ = std::move(text);
    message_kind_ = next_kind;
    ++message_seq_;
    message_at_ = std::chrono::steady_clock::now();
}

void StreamingService::SetFailureLocked(std::string text, std::string failure,
                                        bool auto_retry) {
    retry_eligible_ = true;
    auto_retry_ = auto_retry;
    failure_ = std::move(failure);
    if (failure_ == "in_use") {
        retry_hint_ =
            "The console may still be releasing the previous Remote Play "
            "session. Retry when it becomes available.";
        text += " " + retry_hint_;
    } else {
        retry_hint_.clear();
    }
    SetMessageLocked(std::move(text), "error");
}

void StreamingService::SetPairingMessageLocked(std::string text, const char* kind) {
    const std::string next_kind = kind == nullptr ? "progress" : kind;
    if (pairing_message_ == text && pairing_kind_ == next_kind) {
        return;
    }
    pairing_message_ = std::move(text);
    pairing_kind_ = next_kind;
    ++pairing_seq_;
    pairing_at_ = std::chrono::steady_clock::now();
}

bool StreamingService::ConnectCurrentLocked(std::uint64_t operation) const {
    return operation != 0 && connect_op_ == operation;
}

std::uint64_t StreamingService::BeginConnectLocked() {
    const std::uint64_t operation = ++operation_seq_;
    connect_op_ = operation;
    last_session_failure_.clear();
    return operation;
}

void StreamingService::CancelConnectLocked() {
    // Invalidate the worker before joining it. Any progress or terminal result
    // it publishes after this point is ignored.
    ++operation_seq_;
    connect_op_ = 0;
}

std::chrono::steady_clock::time_point StreamingService::Now() const {
    return now_fn_ ? now_fn_() : std::chrono::steady_clock::now();
}

void StreamingService::StopFailedSession() {
    if (streaming_.state() != session::StreamState::Failed) {
        return;
    }
    JoinConnect();
    streaming_.Stop();
}

Status StreamingService::Load() {
    std::string detail;
    std::error_code ec;
    profile_committed_ = false;
    if (std::filesystem::exists(next_path_, ec)) {
        if (session::Load(next_path_.string(), profile_, detail)) {
            profile_committed_ = true;
            return Status::Ok();
        }
        LogWarning("[next] session load failed: " + detail);
    }
    if (std::filesystem::exists(legacy_path_, ec)) {
        if (session::Load(legacy_path_.string(), profile_, detail)) {
            // The legacy profile is valid even if the copy cannot be written.
            // Keeping it usable preserves the existing migration behavior.
            profile_committed_ = true;
            // Own a copy so pairing and updates never touch the old app.
            const Status saved = SaveProfile();
            if (!saved.ok()) {
                LogWarning("[next] could not copy legacy session: " + saved.message());
            }
            return Status::Ok();
        }
        LogWarning("[next] legacy session load failed: " + detail);
    }
    profile_ = session::Profile{};
    return Status::Ok();
}

void StreamingService::SetStreamSettings(const StreamingSettings& settings) {
    stream_options_ = settings;
}

static int DecoderFromName(const std::string& name) {
    if (name == "d3d11va") return 1;
    if (name == "d3d12va") return 2;
    if (name == "vulkan") return 3;
    if (name == "dxva2") return 4;
    if (name == "cuda") return 5;
    if (name == "software") return 6;
    return 0;
}
Status StreamingService::Connect(const ConsoleSettings& console) {
    // A second request while the first session is still being established is
    // exactly what makes the console answer "Remote is already in use".
    if (streaming_.state() == session::StreamState::Streaming ||
        streaming_.state() == session::StreamState::Connecting ||
        connecting_.load()) {
        return Status::Error("session is already active");
    }

    session::Profile profile;
    std::string effective_host;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!profile_committed_ || !profile_.has_console()) {
            return Status::Error("no console saved; discover or pair one first");
        }
        if (profile_.needs_pairing()) {
            return Status::Error("console is not paired; enter the PIN first");
        }
        retry_eligible_ = false;
        auto_retry_ = false;
        failure_.clear();
        retry_hint_.clear();
        first_frame_started_at_ = {};
        transport_stall_started_at_ = {};
        transport_stall_requested_at_ = {};
        transport_stall_active_ = false;
        transport_stall_idr_sent_ = false;
        profile = profile_;
        effective_host = ActiveHostLocked();
    }

    if (effective_host.empty()) {
        return Status::Error("console address is empty");
    }

    // ConsoleSettings.address is a UI mirror only; the committed profile owns
    // the selected console and the explicit manual-host choice.
    session::Profile session_profile = profile;
    session_profile.host = effective_host;
    session_profile.fps = console.fps == 30 ? 30 : 60;
    session_profile.width = 1920;
    session_profile.height = 1080;
    session_profile.bitrate_kbps =
        std::clamp(stream_options_.bitrate_kbps, 1000, 200000);
    session_profile.decoder = DecoderFromName(stream_options_.decoder);
    session_profile.frame_buffer = std::clamp(stream_options_.frame_buffer, 0, 3);
    {
        char line[256] = {};
        std::snprintf(line, sizeof(line),
                      "stream: connect %s %dx%d@%d, %d kbps, window %u KB, "
                      "decoder %s, buffer %d",
                      effective_host.c_str(), session_profile.width,
                      session_profile.height, session_profile.fps,
                      session_profile.bitrate_kbps,
                      session::ReceiveWindowBytes(session_profile.bitrate_kbps) / 1024,
                      stream_options_.decoder.c_str(), session_profile.frame_buffer);
        LogInfo(line);
    }
    JoinConnect();
    streaming_.Stop();
    std::uint64_t operation = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // The previous session is fully stopped before a new one is allowed to
        // arm either watchdog.
        first_frame_started_at_ = {};
        transport_stall_started_at_ = {};
        transport_stall_requested_at_ = {};
        transport_stall_active_ = false;
        transport_stall_idr_sent_ = false;
        // The connection options are part of the active profile. Publish them
        // only if persistence succeeds; the selected console host and any
        // explicit manual-host choice remain separate and authoritative.
        session::Profile persist = profile;
        persist.fps = session_profile.fps;
        persist.width = session_profile.width;
        persist.height = session_profile.height;
        persist.bitrate_kbps = session_profile.bitrate_kbps;
        persist.decoder = session_profile.decoder;
        persist.frame_buffer = session_profile.frame_buffer;
        const Status saved = CommitProfileLocked(persist);
        if (!saved.ok()) {
            LogWarning("[next] could not persist connection profile: " +
                       saved.message());
        }
        operation = BeginConnectLocked();
        SetMessageLocked("Connecting to " + effective_host, "progress");
        stats_ = {};
        last_stats_ = std::chrono::steady_clock::now();
        session_seconds_ = 0.0;
        session_frames_ = 0;
        session_lost_ = 0;
        session_drops_ = 0;
        session_encoded_drops_ = 0;
        session_idr_ = 0;
        session_encoded_peak_ = 0;
        session_stale_drops_ = 0;
        session_fresh_drops_ = 0;
        session_q3_events_ = 0;
        session_q3_fresh_ = 0;
        session_q3_stale_ = 0;
        session_q3_duplicate_ = 0;
        session_q3_peak_ = 0;
        session_dq_peak_ = 0;
        session_kbps_sum_ = 0.0;
        session_fps_min_ = 0;
        session_fps_max_ = 0;
        session_fps_samples_ = 0;
        session_stalls_.store(0);
        stall_count_ = 0;
        advice_.clear();
    }
    connecting_.store(true);
    connect_thread_ = std::thread([this, session_profile, operation]() {
        bool reachable = host_probe_(session_profile.host, 9295);
        if (!reachable) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!ConnectCurrentLocked(operation)) {
                    return;
                }
                SetMessageLocked("Waking console at " + session_profile.host + "...",
                                 "progress");
            }
            const bool ps5 = session_profile.device_type != "PS4";
            for (int attempt = 0; attempt < 8 && !reachable; ++attempt) {
                session::WakeConsole(session_profile.host,
                                     session_profile.credentials.rp_regist_key.data(),
                                     session_profile.credentials.rp_regist_key.size(), ps5);
                std::this_thread::sleep_for(std::chrono::milliseconds(2000));
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (!ConnectCurrentLocked(operation)) {
                        return;
                    }
                }
                reachable = host_probe_(session_profile.host, 9295);
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!ConnectCurrentLocked(operation)) {
                return;
            }
            if (!reachable) {
                connecting_.store(false);
                SetMessageLocked(
                    "Console is not reachable. Wake it or check the address.",
                    "error");
                auto_retry_ = true;
                failure_ = "unreachable";
                retry_eligible_ = true;
                retry_hint_.clear();
                LogWarning("stream: " + session_profile.host +
                           " is not reachable after the wake attempts");
                return;
            }
            SetMessageLocked("Starting session...", "progress");
        }
        std::string error;
        const bool ok = start_session_(
            session_profile, session_profile.width, session_profile.height,
            session_profile.bitrate_kbps, error);
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ConnectCurrentLocked(operation)) {
            return;
        }
        connecting_.store(false);
        if (!ok) {
            std::string text = error.empty() ? "session start failed" : error;
            const bool busy = IsConsoleBusyError(text);
            SetFailureLocked(std::move(text), busy ? "in_use" : "start_failed",
                             !busy);
            LogError("stream: start failed: " + message_);
        } else {
            retry_eligible_ = false;
            auto_retry_ = false;
            failure_.clear();
            retry_hint_.clear();
            SetMessageLocked("Waiting for the first frame", "progress");
            LogInfo("stream: session started, waiting for the first frame");
        }
    });
    return Status::Ok();
}

void StreamingService::Disconnect() {
    const bool was_active =
        streaming_.state() != session::StreamState::Idle || connecting_.load();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        CancelConnectLocked();
    }
    JoinConnect();
    streaming_.Stop();
    std::string summary;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (was_active && session_seconds_ > 0.5 && session_frames_ > 0) {
            char line[768] = {};
            const double avg_fps =
                static_cast<double>(session_frames_) / session_seconds_;
            const double lost_pct =
                100.0 * static_cast<double>(session_lost_) /
                static_cast<double>(session_frames_);
            const double avg_mbps =
                session_kbps_sum_ / std::max(1.0, session_seconds_) / 1000.0;
            std::snprintf(
                line, sizeof(line),
                "stream: summary %.0fs, %lld frames, %.1f fps avg (min %d, max %d), "
                "%lld lost (%.2f%%), %lld drops (%lld stale, %lld fresh, dqpeak %d), "
                "%lld encdrops (peak %d), %lld idr, %d stalls, %.1f Mbps avg, "
                "q3sess %lld (%lld fresh, %lld stale, %lld dup, peak %d)",
                session_seconds_, session_frames_, avg_fps, session_fps_min_,
                session_fps_max_, session_lost_, lost_pct, session_drops_,
                session_stale_drops_, session_fresh_drops_, session_dq_peak_,
                session_encoded_drops_, session_encoded_peak_, session_idr_,
                session_stalls_.load(), avg_mbps, session_q3_events_,
                session_q3_fresh_, session_q3_stale_, session_q3_duplicate_,
                session_q3_peak_);
            summary = line;
        }
        SetMessageLocked("Disconnected", "info");
        retry_eligible_ = false;
        auto_retry_ = false;
        failure_.clear();
        retry_hint_.clear();
        first_frame_started_at_ = {};
        transport_stall_started_at_ = {};
        transport_stall_requested_at_ = {};
        transport_stall_active_ = false;
        transport_stall_idr_sent_ = false;
        stats_ = {};
    }
    if (!summary.empty()) {
        LogInfo(summary);
    }
    if (was_active) {
        LogInfo("stream: disconnected");
    }
}

void StreamingService::JoinConnect() {
    if (connect_thread_.joinable()) {
        connect_thread_.join();
    }
    connecting_.store(false);
}

void StreamingService::JoinDiscovery() {
    if (discovery_thread_.joinable()) {
        discovery_thread_.join();
    }
}

bool StreamingService::TakeLinkAdvice(std::string& text) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (advice_.empty()) {
        return false;
    }
    text = advice_;
    advice_.clear();
    return true;
}

StreamSnapshot StreamingService::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    StreamSnapshot snapshot;
    const session::StreamState state = streaming_.state();
    snapshot.session_id = streaming_.session_id();
    snapshot.state = (!failure_.empty() && state == session::StreamState::Idle)
                         ? "failed"
                         : (connecting_.load() ? "connecting" : StateName(state));
    snapshot.connected = state == session::StreamState::Streaming;
    snapshot.streaming = snapshot.connected;
    snapshot.connecting = connecting_.load() ||
                          state == session::StreamState::Connecting;
    snapshot.retry_eligible = retry_eligible_;
    snapshot.auto_retry = auto_retry_;
    snapshot.failure = failure_;
    snapshot.retry_hint = retry_hint_;
    snapshot.pairing = pairing_->state() == session::PairState::Running;
    snapshot.discovering = discovering_.load();
    snapshot.has_credentials = profile_.credentials.present();
    snapshot.console_name = profile_.name;
    snapshot.console_address = ActiveHostLocked();
    snapshot.target_id = profile_.target_id;
    snapshot.codec = "hevc";
    switch (profile_.decoder) {
        case 1: snapshot.decoder = "D3D11VA"; break;
        case 2: snapshot.decoder = "D3D12VA"; break;
        case 3: snapshot.decoder = "Vulkan"; break;
        case 4: snapshot.decoder = "DXVA2"; break;
        case 5: snapshot.decoder = "CUDA"; break;
        case 6: snapshot.decoder = "Software"; break;
        default: snapshot.decoder = "Auto"; break;
    }
    snapshot.source_width = profile_.width;
    snapshot.source_height = profile_.height;
    snapshot.bitrate_kbps = static_cast<double>(profile_.bitrate_kbps);
    // fps() is frames over total uptime, so after a stop it decays instead of
    // reporting zero; an idle session has no source rate. While streaming use
    // the last measured interval: a total-uptime average lags the console and
    // made the pull clock ~2 fps slower than the actual 60 fps producer.
    snapshot.source_fps =
        snapshot.connected
            ? (stats_.elapsed > 0.5
                   ? static_cast<double>(stats_.frames) / stats_.elapsed
                   : streaming_.fps())
            : 0.0;
    snapshot.source_unique_fps =
        snapshot.connected && stats_.elapsed > 0.0
            ? static_cast<double>(stats_.unique_frames) / stats_.elapsed
            : snapshot.source_fps;
    snapshot.decode_ms = stats_.decode_ms_avg;
    snapshot.decode_ms_max = stats_.decode_ms_max;
    snapshot.decoder_drops = stats_.buffer_drops;
    snapshot.encoded_drops = stats_.encoded_drops;
    snapshot.idr_requests = stats_.idr_requests;
    snapshot.queue3_events = static_cast<int>(std::min<long long>(
        session_q3_events_, 0x7fffffffLL));
    snapshot.queue3_fresh_drops = static_cast<int>(std::min<long long>(
        session_q3_fresh_, 0x7fffffffLL));
    snapshot.queue3_stale_drops = static_cast<int>(std::min<long long>(
        session_q3_stale_, 0x7fffffffLL));
    snapshot.queue3_duplicate_drops = static_cast<int>(std::min<long long>(
        session_q3_duplicate_, 0x7fffffffLL));
    snapshot.queue_pressure_peak = session_q3_peak_;
    snapshot.fec_failures = stats_.fec_failures;
    snapshot.chiaki_idr_recoveries = stats_.chiaki_idr_recoveries;
    snapshot.recovered_frames = stats_.recovered_frames;
    snapshot.jitter_ms = stats_.arrival_ms;
    if (stats_.frames > 0) {
        snapshot.loss_percent =
            100.0 * static_cast<double>(stats_.lost) / static_cast<double>(stats_.frames);
    }
    snapshot.message = message_;
    snapshot.message_seq = message_seq_;
    snapshot.message_kind = message_kind_;
    snapshot.pairing_message = pairing_message_;
    snapshot.pairing_seq = pairing_seq_;
    snapshot.pairing_kind = pairing_kind_;
    const auto now = std::chrono::steady_clock::now();
    if (message_seq_ != 0) {
        snapshot.message_age_ms =
            std::chrono::duration<double, std::milli>(now - message_at_).count();
    }
    if (pairing_seq_ != 0) {
        snapshot.pairing_age_ms =
            std::chrono::duration<double, std::milli>(now - pairing_at_).count();
    }
    return snapshot;
}

Status StreamingService::Pair(std::uint32_t pin) {
    if (pin < 10000000u || pin > 99999999u) {
        return Status::Error("the PIN must be 8 digits");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!profile_committed_ || !profile_.has_console() ||
        ActiveHostLocked().empty()) {
        SetPairingMessageLocked("set the console address first", "error");
        return Status::Error("set the console address first");
    }
    if (pairing_->state() == session::PairState::Running) {
        SetPairingMessageLocked("pairing is already running", "error");
        return Status::Error("pairing is already running");
    }
    session::Profile pairing_profile = profile_;
    pairing_profile.host = ActiveHostLocked();
    if (!pairing_->Start(pairing_profile, pin)) {
        pairing_target_id_.clear();
        pairing_op_ = 0;
        const std::string detail = pairing_->message().empty()
                                       ? "could not start pairing"
                                       : pairing_->message();
        SetPairingMessageLocked(detail, "error");
        return Status::Error(detail);
    }
    pairing_op_ = ++operation_seq_;
    pairing_target_id_ = ConsoleIdentityLocked();
    SetPairingMessageLocked("Pairing...", "progress");
    return Status::Ok();
}

Status StreamingService::StartDiscovery() {
    if (discovering_.load()) {
        return Status::Error("discovery is already running");
    }
    JoinDiscovery();
    discovering_.store(true);
    discovery_thread_ = std::thread([this]() {
        const auto found = session::DiscoverLocal(1500);
        std::vector<ConsoleCandidate> candidates;
        candidates.reserve(found.size());
        for (const auto& console : found) {
            ConsoleCandidate candidate;
            candidate.address = console.address;
            candidate.name = console.name;
            candidate.target_id = console.target_id;
            candidate.device_type = console.device_type;
            candidate.status = console.status;
            candidates.push_back(std::move(candidate));
        }
        std::lock_guard<std::mutex> lock(mutex_);
        discovered_ = std::move(candidates);
        discovering_.store(false);
    });
    return Status::Ok();
}

std::vector<ConsoleCandidate> StreamingService::Discovered() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return discovered_;
}

bool StreamingService::HasCredentials() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return profile_.credentials.present();
}

void StreamingService::Poll() {
    pairing_->Poll();
    const session::PairState pair_state = pairing_->state();
    if (pair_state == session::PairState::Success) {
        session::Credentials credentials;
        if (pairing_->TakeCredentials(credentials)) {
            std::lock_guard<std::mutex> lock(mutex_);
            const bool current = pairing_op_ != 0;
            if (current) {
                const Status committed =
                    CommitPairingResultLocked(credentials, pairing_target_id_);
                SetPairingMessageLocked(
                    committed.ok() ? "Paired successfully" : committed.message(),
                    committed.ok() ? "success" : "error");
            }
            pairing_target_id_.clear();
            pairing_op_ = 0;
        }
    } else if (pair_state == session::PairState::Failed) {
        std::lock_guard<std::mutex> lock(mutex_);
        // A failure from a pairing worker that belonged to a console we have
        // already moved away from is not a failure of the current selection.
        if (pairing_op_ != 0 && !pairing_target_id_.empty()) {
            const std::string detail = pairing_->message().empty()
                                           ? "Pairing failed"
                                           : pairing_->message();
            SetPairingMessageLocked(detail, "error");
        }
        pairing_target_id_.clear();
        pairing_op_ = 0;
    } else if (pair_state == session::PairState::Running) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pairing_op_ != 0) {
            SetPairingMessageLocked("Pairing...", "progress");
        }
    }

    // Surface errors raised inside the session worker and run the two
    // independent recovery deadlines. Poll is the single writer to the UI
    // message, so an old session cannot race a newer connect.
    bool stop_session = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const session::StreamState state = streaming_.state();
        if (state == session::StreamState::Failed) {
            const std::string session_message = streaming_.message();
            if (!session_message.empty() && connect_op_ != 0 &&
                session_message != last_session_failure_) {
                last_session_failure_ = session_message;
                const bool busy = IsConsoleBusyError(session_message);
                SetFailureLocked(session_message,
                                 busy ? "in_use" : "session_ended", !busy);
                if (busy) {
                    LogWarning("stream: console busy during session start");
                }
            }
            stop_session = true;
        } else if (state == session::StreamState::Connecting) {
            // First-frame deadline is armed on the first Poll observation of
            // Connecting, not from an uninitialised decoder timestamp.
            if (first_frame_started_at_ ==
                std::chrono::steady_clock::time_point{}) {
                first_frame_started_at_ = Now();
            }
            if (streaming_.frame_count() == 0 &&
                Now() - first_frame_started_at_ >= kFirstFrameTimeout) {
                SetFailureLocked(
                    "No video frame received. Reconnecting to the console.",
                    "first_frame_timeout", true);
                stop_session = true;
            }
        } else if (state == session::StreamState::Streaming) {
            first_frame_started_at_ = {};
            const std::uint64_t age = streaming_.LastVideoPacketAgeMs();
            const auto now = Now();
            if (age != kNoVideoPacket &&
                age >= static_cast<std::uint64_t>(
                           kTransportStallProbe.count())) {
                if (!transport_stall_active_) {
                    transport_stall_active_ = true;
                    transport_stall_started_at_ = now;
                    transport_stall_idr_sent_ = false;
                    SetMessageLocked(
                        "Video transport stalled; requesting keyframe...",
                        "progress");
                }
                if (!transport_stall_idr_sent_ &&
                    streaming_.RequestRecoveryIdr(
                        brp::diag::FrameReason::Watchdog)) {
                    transport_stall_idr_sent_ = true;
                    transport_stall_requested_at_ = now;
                }
                const auto recovery_started =
                    transport_stall_idr_sent_
                        ? transport_stall_requested_at_
                        : transport_stall_started_at_;
                if (now - recovery_started >= kTransportStallFailure) {
                    SetFailureLocked(
                        "Video transport lost. Reconnecting to the console.",
                        "transport_lost", true);
                    stop_session = true;
                }
            } else {
                if (transport_stall_active_) {
                    SetMessageLocked("Video transport recovered", "success");
                }
                transport_stall_started_at_ = {};
                transport_stall_requested_at_ = {};
                transport_stall_active_ = false;
                transport_stall_idr_sent_ = false;
            }
        } else {
            first_frame_started_at_ = {};
            transport_stall_started_at_ = {};
            transport_stall_requested_at_ = {};
            transport_stall_active_ = false;
            transport_stall_idr_sent_ = false;
        }

        if (stop_session) {
            // Invalidate the connect operation before joining it. A late
            // progress/result from this attempt must not overwrite the failure.
            CancelConnectLocked();
            first_frame_started_at_ = {};
            transport_stall_started_at_ = {};
            transport_stall_requested_at_ = {};
            transport_stall_active_ = false;
            transport_stall_idr_sent_ = false;
        }
    }

    if (stop_session) {
        // Stop outside mutex_. Stop() joins the decode thread and chiaki
        // transport; Poll runs on the shell thread, not on a chiaki callback.
        if (connecting_.load()) {
            JoinConnect();
        }
        streaming_.Stop();
    }

    // Deferred verbose tracing: TraceFrame never performs I/O under
    // frame_mutex_. This call is outside every frame/queue critical section.
    streaming_.FlushVerboseTelemetry();

    const auto now = std::chrono::steady_clock::now();
    if (streaming_.state() == session::StreamState::Streaming &&
        now - last_stats_ > std::chrono::seconds(1)) {
        const session::Streaming::StreamStats stats = streaming_.ConsumeStats();
        const double fps = stats.elapsed > 0.0 ? stats.frames / stats.elapsed : 0.0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stats_ = stats;
            last_stats_ = now;
            session_seconds_ += stats.elapsed;
            session_frames_ += stats.frames;
            session_lost_ += stats.lost;
            session_drops_ += stats.buffer_drops;
            session_encoded_drops_ += stats.encoded_drops;
            session_idr_ += stats.idr_requests;
            session_encoded_peak_ = std::max(session_encoded_peak_, stats.encoded_peak);
            session_stale_drops_ += stats.stale_unique_drops;
            session_fresh_drops_ += stats.fresh_unique_drops;
            session_q3_events_ += stats.queue3_events;
            session_q3_fresh_ += stats.queue3_fresh_drops;
            session_q3_stale_ += stats.queue3_stale_drops;
            session_q3_duplicate_ += stats.queue3_duplicate_drops;
            session_q3_peak_ = std::max(session_q3_peak_, stats.queue_pressure_peak);
            session_dq_peak_ = std::max(session_dq_peak_, stats.decoded_queue_peak);
            session_kbps_sum_ += stats.kbps;
            if (stats.frames > 0) {
                const int fps_i = static_cast<int>(fps + 0.5);
                if (session_fps_samples_ == 0 || fps_i < session_fps_min_) {
                    session_fps_min_ = fps_i;
                }
                if (fps_i > session_fps_max_) {
                    session_fps_max_ = fps_i;
                }
                ++session_fps_samples_;
            }
            if (message_ == "Waiting for the first frame" && stats.frames > 0 &&
                connect_op_ != 0) {
                char streaming_line[64] = {};
                std::snprintf(streaming_line, sizeof(streaming_line),
                              "Streaming %dx%d@%d", profile_.width,
                              profile_.height, profile_.fps);
                SetMessageLocked(streaming_line, "success");
            }
        }
        // One line per second at Debug: source cadence, decoder time and every
        // drop counter the presentation path relies on. A degraded second is
        // repeated at Warning (throttled) so it is visible on the default level
        // too.
        // Do not even format the per-second line in production.
        if (CurrentLogLevel() <= LogLevel::Debug) {
            const double lost_pct =
                stats.frames > 0
                    ? 100.0 * static_cast<double>(stats.lost) / stats.frames
                    : 0.0;
            char line[720] = {};
            std::snprintf(
                line, sizeof(line),
                "stream: %.1f fps, lost %d (%.2f%%), decode %.1f/%.1f ms, queue %d, "
                "buffer %d, drops %d stale %d fresh %d dupint %d maxage %.1f, dqpeak %d, "
                "encq %d encdrops %d idr %d fec %d chiakiidr %d recovered %d, "
                "encwait %.1f/%.1f ms, arrival %.1f ms, outliers %d, %.0f kbps, "
                "q3int %d/%d/%d/%d/%d pk %d",
                fps, stats.lost, lost_pct, stats.decode_ms_avg, stats.decode_ms_max,
                stats.queue, stats.buffer, stats.buffer_drops,
                stats.stale_unique_drops, stats.fresh_unique_drops,
                stats.duplicate_drops, stats.max_dropped_age_ms,
                stats.decoded_queue_peak,
                stats.encoded_queue, stats.encoded_drops, stats.idr_requests,
                stats.fec_failures, stats.chiaki_idr_recoveries,
                stats.recovered_frames, stats.encoded_wait_ms,
                stats.encoded_wait_max_ms, stats.arrival_ms, stats.arrival_outliers,
                stats.kbps, stats.queue3_events, stats.queue3_trims,
                stats.queue3_fresh_drops, stats.queue3_stale_drops,
                stats.queue3_duplicate_drops, stats.queue_pressure_peak);
            LogDebug(line);
        }
        if (stats.lost > 0 || stats.encoded_drops > 0) {
            streaming_.NoteLoss();
        }
        if (stats.encoded_drops > 0 &&
            now - last_warn_ > std::chrono::seconds(5)) {
            last_warn_ = now;
            LogWarning("stream: encoded queue overflow (" +
                       std::to_string(stats.encoded_drops) + " units, peak " +
                       std::to_string(stats.encoded_peak) + ", " +
                       std::to_string(stats.idr_requests) + " IDR)");
        }
        // Outliers are normal on Wi-Fi and the buffer absorbs them; warning on
        // every burst made the log look broken while the picture was fine. Warn
        // only when frames were actually lost/dropped, decode stalled, or the
        // source rate collapsed.
        // A stall with a clean link (no loss, fast decode) is the signature of
        // Wi-Fi power save / roaming / MLO or a console encoder pause. Count it
        // and, after it repeats, tell the shell what to change.
        // Skip the priming seconds at session start; they always look slow.
        const bool stall = session_seconds_ > 5.0 && stats.elapsed > 0.5 &&
                           fps < 24.0 && stats.lost == 0 &&
                           stats.decode_ms_max < 30.0;
        if (stall) {
            ++stall_count_;
            session_stalls_.fetch_add(1);
            if (stall_count_ == 1) {
                first_stall_ = now;
            }
            char stall_line[260] = {};
            std::snprintf(stall_line, sizeof(stall_line),
                          "stream: stall #%d (%.1f fps, queue %d, buffer %d, "
                          "%.0f kbps, decode %.1f ms)",
                          stall_count_, fps, stats.queue, stats.buffer, stats.kbps,
                          stats.decode_ms_max);
            LogWarning(stall_line);
            if (stall_count_ >= 2) {
                streaming_.NoteLoss();
            }
            if (stall_count_ == 3) {
                const std::string advice =
                    "Wi-Fi stalls with a clean ping: set the adapter to maximum "
                    "performance, disable Wi-Fi 7 MLO and roaming scans, and update "
                    "the Wi-Fi driver.";
                LogWarning("stream: diagnosis: " + advice);
                std::lock_guard<std::mutex> lock(mutex_);
                advice_ = advice;
            }
        } else if (stall_count_ > 0 &&
                   now - first_stall_ > std::chrono::minutes(5)) {
            stall_count_ = 0;
        }
        const bool degraded =
            stats.lost > 0 || stats.buffer_drops > 0 || stats.encoded_drops > 0 ||
            stats.decode_ms_max > 40.0 ||
            (stats.elapsed > 0.5 && fps < stream_options_.fps * 0.75);
        if (degraded && now - last_warn_ > std::chrono::seconds(5)) {
            last_warn_ = now;
            const char* cause = "ok";
            if (fps < 24.0) {
                if (stats.encoded_drops > 0 || stats.idr_requests > 0) {
                    cause = "decoder reset/IDR";
                } else if (stats.decode_ms_max > 40.0) {
                    cause = "decoder overload";
                } else if (stats.encoded_queue == 0 && stats.encoded_wait_ms < 2.0 &&
                           stats.kbps <
                               static_cast<double>(stream_options_.bitrate_kbps) * 0.2) {
                    cause = "network starvation";
                } else if (stats.fresh_unique_drops > 0) {
                    cause = "fresh presentation drops";
                } else if (stats.stale_unique_drops > 0) {
                    cause = "stale presentation drops";
                } else {
                    cause = "source/encoder stall";
                }
            } else if (stats.fresh_unique_drops > 0) {
                cause = "fresh presentation drops";
            } else if (stats.stale_unique_drops > 0) {
                cause = "stale presentation drops";
            } else if (stats.buffer_drops > 0) {
                cause = "presentation drops";
            } else if (stats.decode_ms_max > 40.0) {
                cause = "decode spike";
            }
            char warning[320] = {};
            std::snprintf(warning, sizeof(warning),
                          "stream: degraded second [%s] (%.1f fps, lost %d, drops %d "
                          "dup %d, encdrops %d idr %d, decode %.1f ms, %.0f kbps)",
                          cause, fps, stats.lost, stats.buffer_drops,
                          stats.duplicate_drops, stats.encoded_drops,
                          stats.idr_requests, stats.decode_ms_max, stats.kbps);
            LogWarning(warning);
        }
    }
}

Status StreamingService::SetConsole(const ConsoleCandidate& candidate) {
    if (candidate.address.empty()) {
        return Status::Error("console address is empty");
    }
    // A terminal failure may be observed by the UI before Poll gets another
    // turn. Do not let a console change inherit the old transport/decoder.
    StopFailedSession();
    std::lock_guard<std::mutex> lock(mutex_);
    if (SessionBlocksConsoleChangeLocked()) {
        return Status::Error("disconnect before selecting another console");
    }

    const bool identity_changed = !SameConsoleIdentity(profile_, candidate);
    const std::string previous_active_host = ActiveHostLocked();

    session::Profile next = profile_;
    next.host = candidate.address;
    if (identity_changed) {
        // Never carry target-bound credentials or stale display metadata to a
        // different console. An empty discovered target is a deliberate clear.
        next.target_id = candidate.target_id;
        next.name = candidate.name;
        next.device_type = candidate.device_type;
        next.credentials = {};
    } else {
        if (!candidate.target_id.empty()) next.target_id = candidate.target_id;
        if (!candidate.name.empty()) next.name = candidate.name;
        if (!candidate.device_type.empty()) next.device_type = candidate.device_type;
    }
    // Discovery selection is an explicit choice of the discovered endpoint.
    // A manual host override is not carried across that action.
    next.manual_host.clear();
    next.use_manual_host = false;

    const Status committed = CommitProfileLocked(std::move(next));
    if (!committed.ok()) {
        return committed;
    }

    if (identity_changed) {
        // A pairing worker for the previous console must not publish into the
        // newly selected profile. Poll() also verifies pairing_target_id_.
        pairing_->Cancel();
        pairing_target_id_.clear();
        pairing_op_ = 0;
        SetPairingMessageLocked("", "info");
    } else if (previous_active_host != ActiveHostLocked() &&
               pairing_->state() == session::PairState::Running) {
        // The registration was started against the old endpoint. Cancel it
        // rather than committing credentials for a stale address.
        pairing_->Cancel();
        pairing_target_id_.clear();
        pairing_op_ = 0;
        SetPairingMessageLocked("", "info");
    }
    CancelConnectLocked();
    SetMessageLocked("", "info");
    return committed;
}

Status StreamingService::SetManualHost(std::string host) {
    if (host.empty()) {
        return Status::Error("console address is empty");
    }
    StopFailedSession();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!profile_committed_ || !profile_.has_console()) {
        return Status::Error("set the console address first");
    }
    if (SessionBlocksConsoleChangeLocked()) {
        return Status::Error("disconnect before changing the console address");
    }

    const std::string previous_host = ActiveHostLocked();
    session::Profile next = profile_;
    next.manual_host = std::move(host);
    next.use_manual_host = true;
    const Status committed = CommitProfileLocked(std::move(next));
    if (!committed.ok()) {
        return committed;
    }
    if (previous_host != ActiveHostLocked() &&
        pairing_->state() == session::PairState::Running) {
        pairing_->Cancel();
        pairing_target_id_.clear();
        pairing_op_ = 0;
        SetPairingMessageLocked("", "info");
    }
    CancelConnectLocked();
    SetMessageLocked("", "info");
    return committed;
}

Status StreamingService::ClearManualHost() {
    StopFailedSession();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!profile_committed_ || !profile_.has_console()) {
        return Status::Error("set the console address first");
    }
    if (SessionBlocksConsoleChangeLocked()) {
        return Status::Error("disconnect before changing the console address");
    }

    const std::string previous_host = ActiveHostLocked();
    session::Profile next = profile_;
    next.manual_host.clear();
    next.use_manual_host = false;
    const Status committed = CommitProfileLocked(std::move(next));
    if (!committed.ok()) {
        return committed;
    }
    if (previous_host != ActiveHostLocked() &&
        pairing_->state() == session::PairState::Running) {
        pairing_->Cancel();
        pairing_target_id_.clear();
        pairing_op_ = 0;
        SetPairingMessageLocked("", "info");
    }
    CancelConnectLocked();
    SetMessageLocked("", "info");
    return committed;
}

Status StreamingService::SaveProfile() {
    std::lock_guard<std::mutex> lock(mutex_);
    return CommitProfileLocked(profile_);
}

std::string StreamingService::ActiveHostLocked() const {
    return profile_.use_manual_host && !profile_.manual_host.empty()
               ? profile_.manual_host
               : profile_.host;
}

bool StreamingService::SessionBlocksConsoleChange(session::StreamState state,
                                                  bool connecting) {
    return state == session::StreamState::Connecting ||
           state == session::StreamState::Streaming || connecting;
}

bool StreamingService::SessionBlocksConsoleChangeLocked() const {
    return SessionBlocksConsoleChange(streaming_.state(), connecting_.load());
}

std::string StreamingService::ActiveHost() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ActiveHostLocked();
}

ConsoleSettings StreamingService::ConsoleMirror() const {
    std::lock_guard<std::mutex> lock(mutex_);
    ConsoleSettings mirror;
    mirror.name = profile_.name;
    mirror.address = ActiveHostLocked();
    mirror.address_override = profile_.use_manual_host;
    return mirror;
}

Status StreamingService::CommitProfileLocked(session::Profile next) {
    std::error_code ec;
    if (next_path_.has_parent_path()) {
        std::filesystem::create_directories(next_path_.parent_path(), ec);
        if (ec) {
            return Status::Error("cannot create session directory: " + ec.message());
        }
    }
    std::string detail;
    if (!session::Save(next, next_path_.string(), detail)) {
        return Status::Error("cannot save session: " + detail);
    }
    // The candidate becomes authoritative only after the complete file has
    // replaced the previous profile.
    profile_ = std::move(next);
    profile_committed_ = true;
    return Status::Ok();
}

Status StreamingService::CommitPairingResultLocked(
    const session::Credentials& credentials, const std::string& pairing_target_id) {
    if (!profile_committed_ || !profile_.has_console()) {
        return Status::Error("select a console first");
    }
    if (pairing_target_id.empty() ||
        ConsoleIdentityLocked() != pairing_target_id) {
        return Status::Error("console changed; pair again");
    }
    session::Profile next = profile_;
    next.credentials = credentials;
    return CommitProfileLocked(std::move(next));
}

Status StreamingService::CommitPsnLocked(std::string account_id,
                                         std::string numeric_id) {
    session::Profile next = profile_;
    next.psn_account_id = std::move(account_id);
    next.psn_numeric_id = std::move(numeric_id);
    return CommitProfileLocked(std::move(next));
}

bool StreamingService::CanConnectLocked() const {
    return profile_committed_ && profile_.has_console() &&
           !ActiveHostLocked().empty() && !profile_.needs_pairing();
}

std::string StreamingService::ConsoleIdentityLocked() const {
    return ConsoleIdentity(profile_);
}

Status StreamingService::OpenPsnLogin(std::string& detail) {
    if (!session::OpenPsnLoginPage(detail)) {
        return Status::Error(detail);
    }
    return Status::Ok();
}

Status StreamingService::CompletePsnLogin(const std::string& redirect, std::string& detail) {
    session::PsnAccount account;
    if (!psn_complete_(redirect, account, detail)) {
        return Status::Error(detail);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const Status saved =
        CommitPsnLocked(account.account_id, account.numeric_id);
    if (!saved.ok()) {
        detail = saved.message();
        return saved;
    }
    return Status::Ok();
}

void StreamingService::SetAudio(brp::audio::Engine* engine) {
    streaming_.SetAudio(engine);
}

void StreamingService::SetMotionEnabled(bool enabled) {
    streaming_.SetMotionEnabled(enabled);
}

bool StreamingService::TakeFrame(media::DecodedFrame& out, int buffer, bool paced,
                                 session::QueuePressureSample* pressure) {
    return streaming_.TakeFrame(out, buffer, paced, pressure);
}

bool StreamingService::TakeNewestFrame(media::DecodedFrame& out) {
    return streaming_.TakeNewestFrame(out);
}

bool StreamingService::TakeFrameOrdered(media::DecodedFrame& out, int max_queue,
                                        session::QueuePressureSample* pressure) {
    return streaming_.TakeFrameOrdered(out, max_queue, pressure);
}

bool StreamingService::WaitForFrame(int timeout_ms) {
    return streaming_.WaitForFrame(timeout_ms);
}

int StreamingService::QueueDepth() {
    return streaming_.queue_depth();
}

int StreamingService::BufferTarget() const {
    return streaming_.buffer_target();
}

void StreamingService::SendController(const brp::PadState& state) {
    streaming_.SendController(state);
}

brp::PadConsoleFeedback StreamingService::Feedback() const {
    return streaming_.feedback();
}

bool StreamingService::TakeHaptics(std::uint16_t& left, std::uint16_t& right) {
    return streaming_.TakeHaptics(left, right);
}

bool StreamingService::Connected() const {
    return streaming_.state() == session::StreamState::Streaming;
}

bool StreamingService::profile_committed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return profile_committed_;
}

bool StreamingService::ConnectReady() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return CanConnectLocked();
}

session::Profile StreamingService::Profile() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return profile_;
}

}  // namespace brp::next
